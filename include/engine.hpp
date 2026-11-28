#pragma once
// The threaded pipeline that ties everything together.
//
//   feed thread  --ticks-->  [SPSC] --.
//                                      +--> analysis thread --signals--> [SPSC] --> exec thread --> broker
//   news thread  --news-->   [SPSC] --'
//
// Analysis owns the TickStore and strategy; execution owns the risk gate and
// broker. Queues are lock-free SPSC, so the hot handoffs never block.
#include "types.hpp"
#include "tick_store.hpp"
#include "strategy.hpp"
#include "risk.hpp"
#include "broker.hpp"
#include "spsc_queue.hpp"
#include "fees.hpp"
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <string>
#include <functional>
#include <chrono>

namespace se {

class Engine {
public:
    Engine(TickStore& ticks, EventDrivenStrategy& strat, RiskManager& risk,
           IBroker& broker, FeeEngine fees)
        : ticks_(ticks), strat_(strat), risk_(risk), broker_(broker), fees_(fees) {}

    // Optional line-logger (defaults to nothing; main wires it to stdout).
    void set_logger(std::function<void(const std::string&)> fn) { log_ = std::move(fn); }

    void register_instrument(const Instrument& in) {
        sym2tok_[in.symbol] = in.token;
        tok2sym_[in.token]  = in.symbol;
    }

    void start() {
        running_.store(true);
        analysis_ = std::thread([this] { analysis_loop(); });
        exec_     = std::thread([this] { exec_loop(); });
    }

    void stop() {
        running_.store(false);
        if (analysis_.joinable()) analysis_.join();
        if (exec_.joinable())     exec_.join();
    }

    // Producers (feed / news threads call these).
    void submit_tick(const Tick& t) { while (!tick_q_.push(t)) std::this_thread::yield(); }
    void submit_news(const NewsEvent& n) { while (!news_q_.push(n)) std::this_thread::yield(); }

    long signals() const { return signals_.load(); }
    long orders()  const { return orders_.load(); }

    struct PositionView { std::string symbol; int32_t token = 0; double entry = 0.0; int qty = 0; };
    std::vector<PositionView> open_positions() {
        std::lock_guard<std::mutex> lk(pos_mu_);
        std::vector<PositionView> out;
        out.reserve(pos_.size());
        for (const auto& [tok, p] : pos_)
            out.push_back(PositionView{ p.symbol, tok, p.entry, p.qty });
        return out;
    }

private:
    struct OpenPos { std::string symbol; double entry = 0.0; int qty = 0; };

    void log(const std::string& s) { if (log_) log_(s); }

    void analysis_loop() {
        while (running_.load()) {
            bool idle = true;

            if (auto t = tick_q_.pop()) {
                idle = false;
                ticks_.on_tick(*t);
                // Exit check for an open position on this token.
                std::string sym; double entry = 0; int qty = 0; bool have = false;
                {
                    std::lock_guard<std::mutex> lk(pos_mu_);
                    auto it = pos_.find(t->token);
                    if (it != pos_.end()) { sym = it->second.symbol; entry = it->second.entry; qty = it->second.qty; have = true; }
                }
                if (have) {
                    if (auto sig = strat_.on_exit_check(sym, t->token, entry, qty, t->ltp)) {
                        signals_.fetch_add(1);
                        while (!sig_q_.push(*sig)) std::this_thread::yield();
                    }
                }
            }

            if (auto n = news_q_.pop()) {
                idle = false;
                auto it = sym2tok_.find(n->symbol);
                if (it != sym2tok_.end()) {
                    if (auto sig = strat_.on_news(*n, ticks_, it->second)) {
                        signals_.fetch_add(1);
                        log("SIGNAL  BUY  " + sig->symbol + " @~" + fmt(sig->ref_price) +
                            "  conviction=" + fmt(sig->conviction) + "  [" + sig->reason + "]");
                        while (!sig_q_.push(*sig)) std::this_thread::yield();
                    } else {
                        log("news    " + n->symbol + " sentiment=" + fmt(n->sentiment) +
                            " -> no trade (a gate failed)");
                    }
                }
            }

            if (idle) std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    void exec_loop() {
        while (running_.load()) {
            auto sig = sig_q_.pop();
            if (!sig) { std::this_thread::sleep_for(std::chrono::microseconds(50)); continue; }

            OrderRequest req;
            req.symbol = sig->symbol; req.token = sig->token; req.side = sig->side;
            req.product = strat_.config().product; req.exch = strat_.config().exch;
            req.limit_price = sig->ref_price;

            int open_count = 0;
            {
                std::lock_guard<std::mutex> lk(pos_mu_);
                open_count = static_cast<int>(pos_.size());
            }

            if (sig->side == Side::Buy) {
                req.qty = strat_.config().default_qty;
            } else {
                std::lock_guard<std::mutex> lk(pos_mu_);
                auto it = pos_.find(sig->token);
                req.qty = (it != pos_.end()) ? it->second.qty : 0;
            }
            if (req.qty <= 0) continue;

            const auto rd = risk_.check(req, open_count);
            if (!rd.approved) {
                log("RISK    blocked " + std::string(to_str(req.side)) + " " + req.symbol +
                    " -> " + rd.reason);
                continue;
            }

            const auto res = broker_.place(req);
            if (!res.accepted) {
                log("BROKER  rejected " + std::string(to_str(req.side)) + " " + req.symbol +
                    " -> " + res.message);
                continue;
            }
            orders_.fetch_add(1);

            std::lock_guard<std::mutex> lk(pos_mu_);
            if (req.side == Side::Buy) {
                pos_[req.token] = OpenPos{ req.symbol, res.fill_price, req.qty };
                log("ORDER   [" + std::string(broker_.name()) + "] BUY  " + req.symbol + " x" +
                    std::to_string(req.qty) + " @ " + fmt(res.fill_price) +
                    "  (target exit " + fmt(strat_.target_exit_price(res.fill_price, req.qty)) + ")");
            } else {
                auto it = pos_.find(req.token);
                double entry = (it != pos_.end()) ? it->second.entry : res.fill_price;
                const auto rt = fees_.round_trip(entry, res.fill_price, req.qty,
                                                 req.product, req.exch);
                risk_.on_realized_pnl(rt.net_pnl);
                log("ORDER   [" + std::string(broker_.name()) + "] SELL " + req.symbol + " x" +
                    std::to_string(req.qty) + " @ " + fmt(res.fill_price) +
                    "  net P&L=" + fmt(rt.net_pnl) + " (" + fmt(rt.net_pct * 100.0) + "%)  [" +
                    sig->reason + "]");
                pos_.erase(req.token);
            }
        }
    }

    static std::string fmt(double v) {
        char b[32];
        std::snprintf(b, sizeof(b), "%.2f", v);
        return b;
    }

    TickStore&           ticks_;
    EventDrivenStrategy& strat_;
    RiskManager&         risk_;
    IBroker&             broker_;
    FeeEngine            fees_;

    SpscQueue<Tick>      tick_q_{1u << 16};
    SpscQueue<NewsEvent> news_q_{1u << 12};
    SpscQueue<Signal>    sig_q_{1u << 12};

    std::unordered_map<std::string, int32_t> sym2tok_;
    std::unordered_map<int32_t, std::string> tok2sym_;

    std::mutex                              pos_mu_;
    std::unordered_map<int32_t, OpenPos>    pos_;

    std::atomic<bool> running_{false};
    std::atomic<long> signals_{0};
    std::atomic<long> orders_{0};
    std::thread analysis_, exec_;
    std::function<void(const std::string&)> log_;
};

} // namespace se

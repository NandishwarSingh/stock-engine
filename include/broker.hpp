#pragma once
// Broker abstraction. PaperBroker is the default and simulates fills through the
// real fee engine so paper P&L matches live economics. LiveBroker is a hard-gated
// stub: it refuses to place anything unless explicitly armed, and even then the
// IndStocks REST wiring is left unimplemented until you consciously add it.
#include "types.hpp"
#include "fees.hpp"
#include <unordered_map>
#include <string>
#include <atomic>
#include <mutex>

namespace se {

struct Position {
    int    qty        = 0;
    double avg_price  = 0.0;
    Product product   = Product::Delivery;
    Exchange exch     = Exchange::NSE;
};

class IBroker {
public:
    virtual ~IBroker() = default;
    virtual OrderResult place(const OrderRequest& req) = 0;
    virtual const char* name() const = 0;
};

// Simulated broker: fills at the limit price, books charges via FeeEngine,
// tracks cash and positions. Use this until paper results are convincing.
class PaperBroker : public IBroker {
public:
    PaperBroker(double starting_cash, FeeEngine fees)
        : cash_(starting_cash), fees_(fees) {}

    OrderResult place(const OrderRequest& req) override {
        std::lock_guard<std::mutex> lk(mu_);
        OrderResult r;
        const double px = req.limit_price;
        const auto charges = fees_.leg(req.side, req.product, req.exch, px, req.qty).total;
        const double turnover = px * req.qty;

        if (req.side == Side::Buy) {
            const double cost = turnover + charges;
            if (cost > cash_) { r.message = "insufficient paper cash"; return r; }
            cash_ -= cost;
            auto& p = pos_[req.token];
            const double new_qty = p.qty + req.qty;
            p.avg_price = (p.avg_price * p.qty + turnover) / (new_qty > 0 ? new_qty : 1);
            p.qty = static_cast<int>(new_qty);
            p.product = req.product; p.exch = req.exch;
        } else {
            auto& p = pos_[req.token];
            if (p.qty < req.qty) { r.message = "no/insufficient position to sell"; return r; }
            cash_ += turnover - charges;
            p.qty -= req.qty;
        }
        r.accepted = true;
        r.fill_price = px;
        r.order_id = "PAPER-" + std::to_string(++seq_);
        r.message = "filled (paper)";
        return r;
    }

    const char* name() const override { return "PAPER"; }
    double cash() const { std::lock_guard<std::mutex> lk(mu_); return cash_; }

private:
    mutable std::mutex mu_;
    double cash_;
    FeeEngine fees_;
    std::unordered_map<int32_t, Position> pos_;
    long seq_ = 0;
};

// Real-money broker. Deliberately inert: refuses unless armed AND wired.
class LiveBroker : public IBroker {
public:
    explicit LiveBroker(std::string token) : token_(std::move(token)) {}

    void arm(bool on) { armed_.store(on); }

    OrderResult place(const OrderRequest& req) override {
        (void)req;  // live path intentionally unimplemented (safety stop)
        OrderResult r;
        if (!armed_.load()) {
            r.message = "LIVE broker not armed — refusing to place real order";
            return r;
        }
        // Intentionally NOT implemented. Wiring POST https://api.indstocks.com/order
        // here spends real money; do it only after paper validation and with
        // per-order confirmation + the RiskManager in front of it.
        r.message = "LIVE order path not implemented (safety stop)";
        return r;
    }

    const char* name() const override { return "LIVE"; }

private:
    std::string       token_;
    std::atomic<bool> armed_{false};
};

} // namespace se

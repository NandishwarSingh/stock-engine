#pragma once
// Decision logic. Entry requires THREE things to agree: a positive news catalyst,
// supportive fundamentals, and a price that has not already run away. Exit is
// fee-aware: only sell once the FeeEngine says net-of-all-charges >= target.
#include "types.hpp"
#include "fees.hpp"
#include "fundamentals.hpp"
#include "tick_store.hpp"
#include <optional>
#include <unordered_map>

namespace se {

struct StrategyConfig {
    double min_sentiment       = 0.35;  // news must be clearly positive
    double min_confidence      = 0.55;  // and the scorer must be fairly sure
    double min_fundamental     = 0.50;  // composite fundamental score floor
    double max_entry_zscore    = 2.0;   // don't chase a price already spiked
    double target_net_pct      = 0.01;  // the 1% net goal
    double stop_loss_pct       = 0.01;  // symmetric hard stop (net)
    Product product            = Product::Delivery;
    Exchange exch              = Exchange::NSE;
    int    default_qty         = 10;
};

class EventDrivenStrategy {
public:
    EventDrivenStrategy(StrategyConfig cfg, FeeEngine fees)
        : cfg_(cfg), fees_(fees) {}

    void set_fundamentals(const std::string& sym, const Fundamentals& f) { fun_[sym] = f; }

    // Called when a scored news item arrives. Returns a BUY signal iff all gates pass.
    std::optional<Signal> on_news(const NewsEvent& n, const TickStore& ticks, int32_t token) {
        if (n.sentiment < cfg_.min_sentiment || n.confidence < cfg_.min_confidence)
            return std::nullopt;

        auto fit = fun_.find(n.symbol);
        if (fit == fun_.end()) return std::nullopt;
        const auto fs = score_fundamentals(fit->second);
        if (!fs.ok || fs.composite < cfg_.min_fundamental) return std::nullopt;

        auto snap = ticks.snapshot(token);
        if (!snap) return std::nullopt;                       // no price yet
        if (snap->samples >= 8 && snap->zscore_recent > cfg_.max_entry_zscore)
            return std::nullopt;                              // already spiked, skip

        Signal s;
        s.symbol = n.symbol; s.token = token; s.side = Side::Buy;
        s.conviction = 0.5 * n.sentiment * n.confidence + 0.5 * fs.composite;
        s.ref_price  = snap->last.ltp;
        s.reason = "news+fundamentals+not-overbought";
        s.ts_ns  = now_ns();
        return s;
    }

    // Given an open long, decide whether to exit at the current price.
    // Returns SELL when net P&L clears the target OR breaches the stop.
    std::optional<Signal> on_exit_check(const std::string& sym, int32_t token,
                                        double entry_price, int qty, double last_price) {
        const auto rt = fees_.round_trip(entry_price, last_price, qty, cfg_.product, cfg_.exch);
        const double invested = entry_price * qty;
        const bool take_profit = rt.net_pnl >= cfg_.target_net_pct * invested;
        const bool stop_out    = rt.net_pnl <= -cfg_.stop_loss_pct * invested;
        if (!take_profit && !stop_out) return std::nullopt;

        Signal s;
        s.symbol = sym; s.token = token; s.side = Side::Sell;
        s.conviction = 1.0; s.ref_price = last_price;
        s.reason = take_profit ? "target-net-reached" : "stop-loss";
        s.ts_ns = now_ns();
        return s;
    }

    // Exit price that would realize the target net return (for order pricing / display).
    double target_exit_price(double entry_price, int qty) const {
        return fees_.sell_price_for_pct(entry_price, qty, cfg_.product, cfg_.exch,
                                        cfg_.target_net_pct);
    }

    const StrategyConfig& config() const { return cfg_; }

private:
    StrategyConfig cfg_;
    FeeEngine      fees_;
    std::unordered_map<std::string, Fundamentals> fun_;
};

} // namespace se

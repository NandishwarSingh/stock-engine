#pragma once
// Risk gate — every order passes through here before a broker sees it.
// One bad unchecked trade can erase many good ones, so this is not optional.
#include "types.hpp"
#include <atomic>
#include <string>

namespace se {

struct RiskLimits {
    double  max_notional_per_trade = 10000.0;  // Rs
    double  max_daily_loss         = 2000.0;    // Rs, absolute
    int     max_open_positions     = 5;
    bool    ddpi_active            = false;     // from /user/profile is_ddpi_active
};

struct RiskDecision { bool approved = false; std::string reason; };

class RiskManager {
public:
    explicit RiskManager(RiskLimits lim) : lim_(lim) {}

    void set_ddpi(bool active) { lim_.ddpi_active = active; }
    void on_realized_pnl(double pnl) { day_pnl_.store(day_pnl_.load() + pnl); }
    void trip_kill_switch() { killed_.store(true); }
    bool killed() const { return killed_.load(); }
    double day_pnl() const { return day_pnl_.load(); }

    RiskDecision check(const OrderRequest& req, int open_positions) const {
        if (killed_.load())
            return {false, "kill switch engaged"};

        const double notional = req.limit_price * req.qty;
        if (notional > lim_.max_notional_per_trade)
            return {false, "trade notional exceeds per-trade cap"};

        if (day_pnl_.load() <= -lim_.max_daily_loss)
            return {false, "daily loss limit hit — trading halted for the day"};

        if (req.side == Side::Buy && open_positions >= lim_.max_open_positions)
            return {false, "max open positions reached"};

        // A delivery SELL debits the demat account; without DDPI that needs the
        // interactive CDSL TPIN/OTP flow, which an automated path cannot complete.
        if (req.side == Side::Sell && req.product == Product::Delivery && !lim_.ddpi_active)
            return {false, "delivery sell blocked: DDPI inactive (activate Instant Sell)"};

        return {true, "ok"};
    }

private:
    RiskLimits         lim_;
    std::atomic<double> day_pnl_{0.0};
    std::atomic<bool>   killed_{false};
};

} // namespace se

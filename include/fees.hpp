#pragma once
// Full Indian equity cost model (IndStocks / CDSL) + fee-aware breakeven solver.
//
// This is the profitability core: a "1% profit" target is meaningless until you
// subtract the whole charge stack, so every trade decision routes through here.
//
// Rate sources (FY2025, verify against your contract notes before going live):
//   Brokerage      : IndStocks flat Rs.5 per executed order
//   STT            : delivery 0.10% both sides; intraday 0.025% sell side only
//   Exchange txn   : NSE 0.00297%, BSE 0.00375% of turnover per leg
//   SEBI           : Rs.10 per crore  = 0.0001% of turnover per leg
//   Stamp duty     : delivery 0.015% / intraday 0.003% of BUY turnover only
//   GST            : 18% on (brokerage + exchange txn + SEBI + DP)
//   DP charge      : ~Rs.18.5 per ISIN on DELIVERY SELL only (Rs.3.5 CDSL + Rs.15 IND)
#include "types.hpp"
#include <algorithm>

namespace se {

struct FeeConfig {
    double flat_brokerage_per_order = 5.0;      // Rs per executed order

    double stt_delivery       = 0.0010;         // both legs
    double stt_intraday_sell  = 0.00025;        // sell leg only

    double exch_txn_nse       = 0.0000297;
    double exch_txn_bse       = 0.0000375;

    double sebi_rate          = 0.0000010;      // Rs.10 / crore
    double gst_rate           = 0.18;

    double stamp_delivery     = 0.00015;        // buy leg only
    double stamp_intraday     = 0.00003;        // buy leg only

    double dp_charge_per_isin = 18.5;           // delivery sell only, before GST
};

struct ChargeBreakdown {
    double brokerage    = 0.0;
    double stt          = 0.0;
    double exchange_txn = 0.0;
    double sebi         = 0.0;
    double stamp        = 0.0;
    double dp           = 0.0;
    double gst          = 0.0;
    double total        = 0.0;
};

struct RoundTrip {
    ChargeBreakdown buy;
    ChargeBreakdown sell;
    double gross_pnl    = 0.0;   // (sell - buy) * qty
    double total_charges = 0.0;
    double net_pnl      = 0.0;
    double net_pct      = 0.0;   // net_pnl / buy_turnover
};

class FeeEngine {
public:
    explicit FeeEngine(FeeConfig cfg = {}) : cfg_(cfg) {}

    double exch_rate(Exchange e) const {
        return e == Exchange::NSE ? cfg_.exch_txn_nse : cfg_.exch_txn_bse;
    }

    // Charges for a single leg (one side of the trade).
    ChargeBreakdown leg(Side side, Product product, Exchange exch,
                        double price, int qty, int num_isins = 1) const {
        const double turnover = price * static_cast<double>(qty);
        ChargeBreakdown c;
        c.brokerage = cfg_.flat_brokerage_per_order;

        if (product == Product::Delivery) {
            c.stt = turnover * cfg_.stt_delivery;                 // both sides
        } else if (side == Side::Sell) {
            c.stt = turnover * cfg_.stt_intraday_sell;            // intraday sell only
        }

        c.exchange_txn = turnover * exch_rate(exch);
        c.sebi         = turnover * cfg_.sebi_rate;

        if (side == Side::Buy) {
            c.stamp = turnover * (product == Product::Delivery ? cfg_.stamp_delivery
                                                               : cfg_.stamp_intraday);
        }
        if (product == Product::Delivery && side == Side::Sell) {
            c.dp = cfg_.dp_charge_per_isin * static_cast<double>(num_isins);
        }

        // GST applies to brokerage + exchange txn + SEBI + DP (not STT/stamp).
        c.gst = cfg_.gst_rate * (c.brokerage + c.exchange_txn + c.sebi + c.dp);

        c.total = c.brokerage + c.stt + c.exchange_txn + c.sebi + c.stamp + c.dp + c.gst;
        return c;
    }

    RoundTrip round_trip(double buy_price, double sell_price, int qty,
                         Product product, Exchange exch, int num_isins = 1) const {
        RoundTrip rt;
        rt.buy  = leg(Side::Buy,  product, exch, buy_price,  qty, num_isins);
        rt.sell = leg(Side::Sell, product, exch, sell_price, qty, num_isins);
        rt.total_charges = rt.buy.total + rt.sell.total;
        rt.gross_pnl = (sell_price - buy_price) * static_cast<double>(qty);
        rt.net_pnl   = rt.gross_pnl - rt.total_charges;
        const double buy_turnover = buy_price * static_cast<double>(qty);
        rt.net_pct = buy_turnover > 0 ? rt.net_pnl / buy_turnover : 0.0;
        return rt;
    }

    // Net P&L for a given exit price (used by the solver and by exit logic).
    double net_pnl_at(double buy_price, double sell_price, int qty,
                      Product product, Exchange exch, int num_isins = 1) const {
        return round_trip(buy_price, sell_price, qty, product, exch, num_isins).net_pnl;
    }

    // Lowest sell price at which net P&L >= target_net. Charges scale with the
    // exit price, so we solve numerically (bisection) rather than in closed form.
    double sell_price_for_net(double buy_price, int qty, Product product,
                              Exchange exch, double target_net, int num_isins = 1) const {
        double lo = buy_price;          // net here is negative (all charges, no gain)
        double hi = buy_price * 3.0;    // generous upper bound
        // Expand hi until it clears the target (defensive; 3x is ample in practice).
        while (net_pnl_at(buy_price, hi, qty, product, exch, num_isins) < target_net)
            hi *= 2.0;
        for (int i = 0; i < 100; ++i) {
            const double mid = 0.5 * (lo + hi);
            if (net_pnl_at(buy_price, mid, qty, product, exch, num_isins) < target_net)
                lo = mid;
            else
                hi = mid;
        }
        return 0.5 * (lo + hi);
    }

    // Convenience: exit price for a target NET return on invested capital.
    double sell_price_for_pct(double buy_price, int qty, Product product,
                              Exchange exch, double target_pct, int num_isins = 1) const {
        const double target_net = target_pct * buy_price * static_cast<double>(qty);
        return sell_price_for_net(buy_price, qty, product, exch, target_net, num_isins);
    }

    const FeeConfig& config() const { return cfg_; }

private:
    FeeConfig cfg_;
};

} // namespace se

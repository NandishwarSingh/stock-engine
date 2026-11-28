#pragma once
// Core value types shared across the engine.
#include <cstdint>
#include <string>
#include <chrono>

namespace se {

enum class Side { Buy, Sell };
enum class Product { Delivery, Intraday };   // CNC vs MIS
enum class Exchange { NSE, BSE };

inline const char* to_str(Side s)     { return s == Side::Buy ? "BUY" : "SELL"; }
inline const char* to_str(Product p)  { return p == Product::Delivery ? "DELIVERY" : "INTRADAY"; }
inline const char* to_str(Exchange e) { return e == Exchange::NSE ? "NSE" : "BSE"; }

// Nanosecond monotonic timestamp — the only clock the hot path should read.
inline int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Instrument {
    std::string symbol;      // e.g. "RELIANCE"
    int32_t     token = 0;   // IndStocks scrip token, e.g. NSE_3045 -> 3045
    Exchange    exch  = Exchange::NSE;
};

// One market data update off the wire.
struct Tick {
    int32_t token   = 0;
    double  ltp     = 0.0;   // last traded price
    double  bid     = 0.0;
    double  ask     = 0.0;
    int64_t ts_ns   = 0;     // ingestion timestamp
};

// Point-in-time fundamentals for a symbol (refreshed slowly, off the hot path).
struct Fundamentals {
    double pe             = 0.0;   // price / earnings
    double pb             = 0.0;   // price / book
    double roe            = 0.0;   // return on equity, as fraction (0.18 = 18%)
    double debt_to_equity = 0.0;
    double eps_growth_yoy = 0.0;   // fraction
    double sector_pe      = 0.0;   // for relative valuation
    bool   valid          = false;
};

// A news item after it has been scored (sentiment in [-1, 1]).
struct NewsEvent {
    std::string symbol;
    std::string headline;
    double      sentiment = 0.0;   // -1 very negative .. +1 very positive
    double      confidence = 0.0;  // model confidence [0, 1]
    int64_t     ts_ns     = 0;
};

// A trading intention produced by a strategy.
struct Signal {
    std::string symbol;
    int32_t     token      = 0;
    Side        side       = Side::Buy;
    double      conviction = 0.0;  // [0, 1]
    double      ref_price  = 0.0;  // price the decision was made at
    std::string reason;
    int64_t     ts_ns      = 0;
};

struct OrderRequest {
    std::string symbol;
    int32_t     token       = 0;
    Side        side        = Side::Buy;
    Product     product     = Product::Delivery;
    Exchange    exch        = Exchange::NSE;
    int32_t     qty         = 0;
    double      limit_price = 0.0;
};

struct OrderResult {
    bool        accepted = false;
    std::string order_id;
    std::string message;
    double      fill_price = 0.0;
};

} // namespace se

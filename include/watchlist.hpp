#pragma once
// The tracked NSE large-caps. Tokens verified against
// /market/instruments?source=equity on 2026-07-17.
#include <cstdint>

namespace se {

struct WatchRow { const char* sym; int32_t token; const char* kw1; const char* kw2; };

inline const WatchRow WATCH[] = {
    { "RELIANCE", 2885,  "reliance",  "ril" },
    { "TCS",      11536, "tcs",       "tata consultancy" },
    { "HDFCBANK", 1333,  "hdfc bank", "hdfcbank" },
    { "INFY",     1594,  "infosys",   "infy" },
    { "SBIN",     3045,  "sbi",       "state bank" },
};

} // namespace se

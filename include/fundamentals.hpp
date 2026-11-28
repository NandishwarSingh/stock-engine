#pragma once
// The "PE ratio analysis" engine: turn a fundamentals snapshot into a single
// quality score in [0,1] the strategy can gate on. Weights are illustrative —
// tune them to your thesis and, ideally, to sector-relative baselines.
#include "types.hpp"
#include <algorithm>

namespace se {

struct FundamentalScore {
    double value     = 0.0;   // valuation component (cheap vs sector = higher)
    double quality   = 0.0;   // ROE / leverage
    double growth     = 0.0;  // earnings growth
    double composite = 0.0;   // weighted blend [0,1]
    bool   ok        = false; // false if inputs were missing/degenerate
};

inline double clamp01(double x) { return std::max(0.0, std::min(1.0, x)); }

inline FundamentalScore score_fundamentals(const Fundamentals& f) {
    FundamentalScore s;
    if (!f.valid || f.pe <= 0.0) return s;   // no earnings / no data -> unscored

    // Valuation: PE below the sector PE scores well; well above scores poorly.
    const double ref_pe = f.sector_pe > 0.0 ? f.sector_pe : f.pe;
    const double rel    = f.pe / ref_pe;                 // <1 cheaper than sector
    s.value = clamp01(1.5 - rel);                        // rel 0.5 ->1.0, 1.5 ->0.0

    // Quality: reward ROE, penalize leverage.
    s.quality = clamp01(f.roe / 0.25) * clamp01(1.0 - f.debt_to_equity / 2.0);

    // Growth: YoY EPS growth, saturating at ~30%.
    s.growth = clamp01(f.eps_growth_yoy / 0.30);

    s.composite = clamp01(0.40 * s.value + 0.35 * s.quality + 0.25 * s.growth);
    s.ok = true;
    return s;
}

} // namespace se

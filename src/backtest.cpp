// Backtest: replay 1 year of REAL IndStocks daily candles through the fee-aware
// exit logic with the FULL charge stack (brokerage, STT, exchange, SEBI, GST,
// stamp, DP).
//
// Honesty note: historic *news* is not replayable (we have no timestamped
// sentiment archive), so entries use a numeric event proxy for "positive
// catalyst": daily close-to-close return >= +1.5% on volume >= 1.5x its 20-day
// average. Buy next day's OPEN (you can't trade a close you've already seen).
// Exits are exactly the live engine's logic: fee-aware +1% net target, -1% net
// stop, 10-session time stop — evaluated on daily closes (conservative: no
// intraday touch fills).
//
//   ./backtest [--product delivery|intraday] [--notional N] [--target pct]
//              [--stop pct] [--hold N]
//              [--news data/news_scores.csv --use kw|llm]
//
// With --news, entries come from real dated headlines scored by the chosen
// scorer (same gates as the live engine: sentiment >= 0.35, confidence >=
// 0.55), bought at the first open AFTER the headline date. In llm mode the
// actual OpenRouter cost of the triggering headline is added to that trade's
// charges, and the TOTAL scoring spend (every headline scored, traded or not —
// that is the real cost of running the approach) is deducted from strategy net.
// Reads data/<SYM>.csv written by the fetch step.
#include "fees.hpp"
#include <fstream>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <vector>
#include <string>
#include <map>
#include <cmath>
#include <algorithm>

using namespace se;

static constexpr double INR_PER_USD = 90.0;   // mid-2026 approximation

struct Bar { std::string date; double o, h, l, c, v; };

struct NewsSig { double s = 0, c = 0, cost_usd = 0; std::string title; };

static std::vector<Bar> load_csv(const std::string& path) {
    std::vector<Bar> out;
    std::ifstream f(path);
    if (!f) return out;
    std::string line;
    std::getline(f, line);   // header
    while (std::getline(f, line)) {
        std::stringstream ss(line);
        std::string date, ts, o, h, l, c, v;
        std::getline(ss, date, ','); std::getline(ss, ts, ',');
        std::getline(ss, o, ',');    std::getline(ss, h, ',');
        std::getline(ss, l, ',');    std::getline(ss, c, ',');
        std::getline(ss, v, ',');
        out.push_back(Bar{ date, std::stod(o), std::stod(h), std::stod(l),
                           std::stod(c), std::stod(v) });
    }
    return out;
}

struct TradeRec {
    std::string sym, entry_date, exit_date, exit_reason, trigger;
    int    qty = 0, hold_days = 0;
    double entry = 0, exit = 0, gross = 0, charges = 0, net = 0, net_pct = 0;
};

// date,symbol,kw_s,kw_c,llm_s,llm_c,llm_cost_usd,latency_ms,title
// Returns per-symbol: news date -> best passing signal for the chosen scorer.
// total_scoring_cost accumulates the cost of EVERY scored headline.
static std::map<std::string, std::map<std::string, NewsSig>>
load_news(const std::string& path, bool use_llm, double min_s, double min_c,
          double& total_scoring_cost_usd, long& n_headlines, long& n_passing) {
    std::map<std::string, std::map<std::string, NewsSig>> out;
    std::ifstream f(path);
    if (!f) { std::cerr << "cannot open " << path << "\n"; return out; }
    std::string line; std::getline(f, line);
    while (std::getline(f, line)) {
        std::vector<std::string> p; size_t pos = 0;
        for (int k = 0; k < 8; ++k) {
            const size_t q = line.find(',', pos);
            if (q == std::string::npos) { p.clear(); break; }
            p.push_back(line.substr(pos, q - pos));
            pos = q + 1;
        }
        if (p.size() != 8) continue;
        const std::string title = line.substr(pos);
        ++n_headlines;
        const double cost = std::atof(p[6].c_str());
        total_scoring_cost_usd += cost;
        const double s = std::atof(p[use_llm ? 4 : 2].c_str());
        const double c = std::atof(p[use_llm ? 5 : 3].c_str());
        if (s < min_s || c < min_c) continue;
        ++n_passing;
        auto& slot = out[p[1]][p[0]];
        if (s > slot.s) slot = NewsSig{ s, c, cost, title };
    }
    return out;
}

int main(int argc, char** argv) {
    Product product   = Product::Delivery;
    double  notional  = 10000.0;
    double  target    = 0.01;
    double  stop      = 0.01;
    int     max_hold  = 10;
    std::string news_path;                     // empty = momentum proxy mode
    bool    use_llm   = false;
    double  min_s = 0.35, min_c = 0.55;        // entry gates (engine defaults)
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--product"  && i + 1 < argc)
            product = std::string(argv[++i]) == "intraday" ? Product::Intraday
                                                           : Product::Delivery;
        else if (a == "--notional" && i + 1 < argc) notional = std::stod(argv[++i]);
        else if (a == "--target"   && i + 1 < argc) target   = std::stod(argv[++i]);
        else if (a == "--stop"     && i + 1 < argc) stop     = std::stod(argv[++i]);
        else if (a == "--hold"     && i + 1 < argc) max_hold = std::stoi(argv[++i]);
        else if (a == "--news"     && i + 1 < argc) news_path = argv[++i];
        else if (a == "--use"      && i + 1 < argc) use_llm = std::string(argv[++i]) == "llm";
        else if (a == "--min-s"    && i + 1 < argc) min_s = std::stod(argv[++i]);
        else if (a == "--min-c"    && i + 1 < argc) min_c = std::stod(argv[++i]);
    }
    // Intraday cannot hold overnight: entries fill at next open, and the same
    // close-based evaluation would be a lie. Keep this backtest delivery-only.
    if (product == Product::Intraday) {
        std::cerr << "intraday backtesting needs intraday bars; this dataset is "
                     "daily. Running DELIVERY instead.\n";
        product = Product::Delivery;
    }

    FeeEngine fees;
    const char* SYMS[] = { "RELIANCE", "TCS", "HDFCBANK", "INFY", "SBIN" };
    std::vector<TradeRec> all;
    double total_charges_paid = 0;

    const bool news_mode = !news_path.empty();
    double trigger_cost_inr_total = 0;
    double scoring_cost_usd = 0; long n_headlines = 0, n_passing = 0;
    std::map<std::string, std::map<std::string, NewsSig>> news;
    if (news_mode)
        news = load_news(news_path, use_llm, min_s, min_c,
                         scoring_cost_usd, n_headlines, n_passing);

    std::cout << "=====================================================================\n"
              << " BACKTEST  real IndStocks daily data (Jul 2025 - Jul 2026), PAPER\n";
    if (news_mode)
        std::cout << " entry: REAL headlines scored by "
                  << (use_llm ? "LLM (deepseek-v4-flash)" : "KEYWORD scorer")
                  << " [s>=" << min_s << ", c>=" << min_c << "] -> buy first OPEN after news day\n"
                  << " news : " << n_headlines << " scored headlines, "
                  << n_passing << " pass the gate\n";
    else
        std::cout << " entry: prev-day ret>=+1.5% & vol>=1.5x20d avg -> buy next OPEN\n";
    std::cout << " exit : net>=+" << target * 100 << "% target | net<=-" << stop * 100
              << "% stop | " << max_hold << "-session time stop   product: "
              << to_str(product) << ", notional Rs " << (long)notional << "/trade\n"
              << "=====================================================================\n";

    for (const char* sym : SYMS) {
        const auto bars = load_csv(std::string("data/") + sym + ".csv");
        if (bars.size() < 30) { std::cerr << sym << ": no data\n"; continue; }

        // --- build entry points --------------------------------------------
        struct EntryPt { size_t idx; NewsSig sig; };
        std::vector<EntryPt> entries;
        if (news_mode) {
            auto it = news.find(sym);
            if (it != news.end())
                for (const auto& [d, sig] : it->second) {
                    size_t lo = 0;                    // first bar AFTER news day
                    while (lo < bars.size() && bars[lo].date <= d) ++lo;
                    if (lo > 0 && lo < bars.size()) entries.push_back({ lo, sig });
                }
            std::sort(entries.begin(), entries.end(),
                      [](const EntryPt& a, const EntryPt& b) { return a.idx < b.idx; });
        } else {
            for (size_t i = 21; i + 1 < bars.size(); ++i) {
                const double ret = bars[i].c / bars[i - 1].c - 1.0;
                double vol20 = 0;
                for (size_t k = i - 20; k < i; ++k) vol20 += bars[k].v;
                vol20 /= 20.0;
                if (ret >= 0.015 && bars[i].v >= 1.5 * vol20)
                    entries.push_back({ i + 1, {} });
            }
        }

        int wins = 0; double sym_net = 0;
        size_t next_free = 0;                 // first bar index we may enter at
        for (const auto& ep : entries) {
            const size_t ei = ep.idx;
            if (ei < next_free || ei >= bars.size()) continue;   // overlapping

            const double entry = bars[ei].o;
            const int qty = std::max(1, (int)(notional / entry));
            TradeRec tr;
            tr.sym = sym; tr.entry_date = bars[ei].date;
            tr.entry = entry; tr.qty = qty;
            tr.trigger = ep.sig.title.substr(0, 48);

            size_t j = ei;
            const size_t last = std::min(bars.size() - 1, ei + (size_t)max_hold);
            for (;; ++j) {
                const bool at_end = (j >= last);
                const auto rt = fees.round_trip(entry, bars[j].c, qty, product,
                                                Exchange::NSE);
                const double invested = entry * qty;
                if (rt.net_pnl >= target * invested) { tr.exit_reason = "target"; }
                else if (rt.net_pnl <= -stop * invested) { tr.exit_reason = "stop"; }
                else if (at_end) { tr.exit_reason = "time"; }
                else continue;

                tr.exit = bars[j].c; tr.exit_date = bars[j].date;
                tr.hold_days = (int)(j - ei) + 1;
                tr.gross = rt.gross_pnl; tr.charges = rt.total_charges;
                tr.net = rt.net_pnl; tr.net_pct = rt.net_pct;
                break;
            }
            if (news_mode && use_llm) {
                // the triggering headline's actual OpenRouter cost, in the charges
                const double trig_inr = ep.sig.cost_usd * INR_PER_USD;
                tr.charges += trig_inr;
                tr.net     -= trig_inr;
                trigger_cost_inr_total += trig_inr;
            }
            if (tr.net > 0) ++wins;
            sym_net += tr.net;
            total_charges_paid += tr.charges;
            all.push_back(tr);
            next_free = j + 1;                // no overlapping positions per symbol
        }

        const int n = (int)std::count_if(all.begin(), all.end(),
                          [&](const TradeRec& t) { return t.sym == sym; });
        std::cout << "\n " << std::left << std::setw(9) << sym << " trades " << n
                  << ", wins " << wins << ", net Rs " << std::fixed
                  << std::setprecision(2) << sym_net << "\n";
        for (const auto& t : all)
            if (t.sym == sym)
                std::cout << "   " << t.entry_date << " -> " << t.exit_date << "  "
                          << std::setw(3) << t.qty << " @ " << std::setw(8) << t.entry
                          << " -> " << std::setw(8) << t.exit << "  net "
                          << std::setw(8) << t.net << " (" << std::setw(5)
                          << t.net_pct * 100 << "%)  " << t.hold_days << "d  ["
                          << t.exit_reason << "]"
                          << (t.trigger.empty() ? "" : "  \"" + t.trigger + "…\"")
                          << "\n";
    }

    // --- summary ---
    int wins = 0; double net = 0, gross = 0;
    double best = -1e18, worst = 1e18;
    int by_reason[3] = {0,0,0};   // target, stop, time
    for (const auto& t : all) {
        if (t.net > 0) ++wins;
        net += t.net; gross += t.gross;
        best = std::max(best, t.net); worst = std::min(worst, t.net);
        if (t.exit_reason == "target") ++by_reason[0];
        else if (t.exit_reason == "stop") ++by_reason[1];
        else ++by_reason[2];
    }
    // equity curve / max drawdown over sequential trades
    double eq = 0, peak = 0, mdd = 0;
    for (const auto& t : all) {
        eq += t.net; peak = std::max(peak, eq); mdd = std::max(mdd, peak - eq);
    }

    const double capital_per_trade = notional;
    std::cout << "\n=====================================================================\n"
              << " TOTAL: " << all.size() << " trades | wins " << wins << " ("
              << (all.empty() ? 0.0 : 100.0 * wins / all.size()) << "%) | "
              << "exits: " << by_reason[0] << " target / " << by_reason[1]
              << " stop / " << by_reason[2] << " time\n"
              << " gross P&L        : Rs " << std::fixed << std::setprecision(2) << gross << "\n"
              << " charges paid     : Rs " << total_charges_paid
              << "  (the fee drag)\n"
              << " NET P&L          : Rs " << net << "  on Rs "
              << (long)capital_per_trade << " deployed per trade\n"
              << " avg net per trade: Rs " << (all.empty() ? 0 : net / all.size())
              << " | best " << best << " | worst " << worst << "\n"
              << " max drawdown     : Rs " << mdd << " (sequential equity)\n";
    if (news_mode && use_llm) {
        const double scoring_inr = scoring_cost_usd * INR_PER_USD;
        // trade nets already carry their trigger-headline cost; deduct the rest
        const double remaining = scoring_inr - trigger_cost_inr_total;
        std::cout << " LLM scoring bill : $" << std::setprecision(4) << scoring_cost_usd
                  << " = Rs " << std::setprecision(2) << scoring_inr << " for "
                  << n_headlines << " headlines (traded or not)\n"
                  << " NET after ALL LLM costs: Rs " << (net - remaining)
                  << "   <-- the honest bottom line\n";
    }
    std::cout << "=====================================================================\n"
              << " Charges are the full IND stack. Fills are next-day-open entries and\n"
              << " close-based exits only — no intraday touch fills, no slippage model.\n"
              << " Entry is a numeric catalyst PROXY, not replayed news. Treat results\n"
              << " as a fee/logic validation, not a promise of future returns.\n";
    return 0;
}

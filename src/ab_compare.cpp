// A/B: keyword scorer vs LLM (OpenRouter) on live RSS headlines.
//
// Pulls the same feeds the engine trades on, keeps headlines matching the
// watchlist, scores each with BOTH scorers, and reports where they diverge —
// that divergence is exactly the value (or not) of paying for the LLM.
//
//   OPENROUTER_API_KEY=... ./ab_compare [--model id] [--limit N] [--threads N]
//                                        [--all]   (score unmatched headlines too)
#include "news.hpp"
#include "watchlist.hpp"
#include <iostream>
#include <iomanip>
#include <vector>
#include <thread>
#include <atomic>
#include <numeric>
#include <algorithm>
#include <cstdlib>

using namespace se;

struct Item {
    std::string symbol, headline;
    Score       kw;
    ScoreDetail llm;
};

static std::string trunc(const std::string& s, size_t n) {
    return s.size() <= n ? s : s.substr(0, n - 1) + "…";
}

int main(int argc, char** argv) {
    std::string model = "deepseek/deepseek-v4-flash";
    size_t limit = 40; int nthreads = 4; bool match_all = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--model"   && i + 1 < argc) model    = argv[++i];
        else if (a == "--limit"   && i + 1 < argc) limit    = (size_t)std::atoi(argv[++i]);
        else if (a == "--threads" && i + 1 < argc) nthreads = std::atoi(argv[++i]);
        else if (a == "--all") match_all = true;
    }
    const char* key = std::getenv("OPENROUTER_API_KEY");
    if (!key || !*key) { std::cerr << "OPENROUTER_API_KEY not set\n"; return 1; }

    // --- collect headlines -------------------------------------------------
    const std::vector<std::string> feeds = {
        "https://economictimes.indiatimes.com/markets/rssfeeds/1977021501.cms",
        "https://www.moneycontrol.com/rss/buzzingstocks.xml",
        "https://www.moneycontrol.com/rss/marketreports.xml",
    };
    SymbolMatcher matcher;
    for (const auto& w : WATCH) {
        std::vector<std::string> kws{ w.kw1 };
        if (w.kw2 && *w.kw2) kws.push_back(w.kw2);
        matcher.add(w.sym, std::move(kws));
    }

    HttpClient http;
    std::vector<Item> items;
    std::unordered_set<size_t> seen;
    for (const auto& url : feeds) {
        const auto r = http.get(url, {}, 20);
        if (!r.ok()) { std::cerr << "feed HTTP " << r.status << ": " << url << "\n"; continue; }
        for (const auto& n : parse_rss(r.body, url)) {
            if (!seen.insert(std::hash<std::string>{}(n.title)).second) continue;
            auto syms = matcher.match(n.title);
            if (syms.empty()) {
                if (!match_all) continue;
                syms = { "-" };
            }
            for (const auto& s : syms)
                items.push_back(Item{ s, n.title, {}, {} });
        }
    }
    if (items.size() > limit) items.resize(limit);
    if (items.empty()) { std::cerr << "no matching headlines right now\n"; return 0; }

    std::cout << "A/B scoring " << items.size() << " headlines  |  keyword  vs  "
              << model << "  (" << nthreads << " threads)\n\n";

    // --- score -------------------------------------------------------------
    KeywordScorer kw;
    for (auto& it : items) it.kw = kw.score(it.headline);   // instant

    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < nthreads; ++t)
        pool.emplace_back([&] {
            OpenRouterScorer llm(key, model);               // one client per thread
            for (size_t i; (i = next.fetch_add(1)) < items.size();)
                items[i].llm = llm.score_detail(items[i].headline);
        });
    for (auto& t : pool) t.join();

    // --- table -------------------------------------------------------------
    std::cout << std::left << std::setw(9) << "symbol"
              << std::right << std::setw(7) << "kw_s"
              << std::setw(7) << "llm_s" << std::setw(6) << "llm_c"
              << std::setw(7) << "ms" << std::setw(6) << "cache"
              << "  headline\n" << std::string(100, '-') << "\n";
    for (const auto& it : items) {
        std::cout << std::left << std::setw(9) << it.symbol << std::right
                  << std::fixed << std::setprecision(2)
                  << std::setw(7) << it.kw.sentiment
                  << std::setw(7) << it.llm.score.sentiment
                  << std::setw(6) << it.llm.score.confidence
                  << std::setw(7) << (int)it.llm.latency_ms
                  << std::setw(6) << it.llm.cached_tokens
                  << "  " << trunc(it.headline, 58);
        if (!it.llm.error.empty()) std::cout << "  [ERR: " << it.llm.error << "]";
        std::cout << "\n";
    }

    // --- summary -----------------------------------------------------------
    int ok = 0, sign_flips = 0, llm_catches = 0, kw_noise = 0, agree = 0;
    double cost = 0; std::vector<double> lat;
    long cached_total = 0, prompt_total = 0;
    // Would-trade comparison against the engine's actual entry gates.
    const double MIN_S = 0.35, MIN_C = 0.55;
    int kw_trades = 0, llm_trades = 0, both_trades = 0;
    for (const auto& it : items) {
        if (!it.llm.error.empty()) continue;
        ++ok;
        cost += it.llm.cost_usd; lat.push_back(it.llm.latency_ms);
        cached_total += it.llm.cached_tokens; prompt_total += it.llm.prompt_tokens;
        const double k = it.kw.sentiment, l = it.llm.score.sentiment;
        if (k * l < -0.01) ++sign_flips;
        else if (std::abs(k - l) < 0.4) ++agree;
        if (std::abs(k) < 0.01 && std::abs(l) >= 0.4) ++llm_catches;
        if (std::abs(k) >= 0.5 && std::abs(l) < 0.2) ++kw_noise;
        const bool kt = k >= MIN_S && it.kw.confidence >= MIN_C;
        const bool lt = l >= MIN_S && it.llm.score.confidence >= MIN_C;
        kw_trades += kt; llm_trades += lt; both_trades += (kt && lt);
    }
    std::sort(lat.begin(), lat.end());
    const double med = lat.empty() ? 0 : lat[lat.size() / 2];
    const double avg = lat.empty() ? 0
        : std::accumulate(lat.begin(), lat.end(), 0.0) / lat.size();

    std::cout << "\n================= SUMMARY =================\n"
              << " scored ok          : " << ok << "/" << items.size() << "\n"
              << " rough agreement    : " << agree << "   (|kw-llm| < 0.4, same sign)\n"
              << " sign flips         : " << sign_flips << "   (kw and LLM disagree on direction)\n"
              << " LLM catches        : " << llm_catches << "   (kw said 0, LLM saw a real signal)\n"
              << " keyword noise      : " << kw_noise << "   (kw fired, LLM says nothing there)\n"
              << " BUY-gate passes    : kw " << kw_trades << " vs llm " << llm_trades
              << " (overlap " << both_trades << ")  [s>=" << MIN_S << ", c>=" << MIN_C << "]\n"
              << " latency ms         : median " << (int)med << ", avg " << (int)avg
              << ", worst " << (int)(lat.empty() ? 0 : lat.back()) << "\n"
              << " cache hits         : " << cached_total << "/" << prompt_total
              << " prompt tokens cached\n"
              << " total LLM cost     : $" << std::setprecision(6) << cost
              << "  (~Rs " << std::setprecision(2) << cost * 90 << ")\n"
              << "===========================================\n";
    return 0;
}

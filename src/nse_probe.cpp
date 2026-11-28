// Probe the NSE real-time announcements feed: pull the latest filings, show
// their age (exchange -> now latency), and score watchlist hits with both
// scorers. Proves the source works and how fresh it is.
//
//   ./nse_probe [--all]      (--all = every symbol, not just the watchlist)
//   OPENROUTER_API_KEY=...   (optional; without it, keyword scorer)
#include "http_client.hpp"
#include "news.hpp"
#include "nse_feed.hpp"
#include "watchlist.hpp"
#include <nlohmann/json.hpp>
#include <iostream>
#include <iomanip>
#include <unordered_set>
#include <string>

using namespace se;

int main(int argc, char** argv) {
    bool all = false;
    for (int i = 1; i < argc; ++i) if (std::string(argv[i]) == "--all") all = true;

    std::unordered_set<std::string> watch;
    for (const auto& w : WATCH) watch.insert(w.sym);

    HttpClient http;
    http.use_cookie_jar("/tmp/se_nse_cookies.txt");
    const std::vector<std::string> H = {
        "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
        "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0 Safari/537.36",
        "Accept: application/json, text/plain, */*",
        "Referer: https://www.nseindia.com/companies-listing/"
        "corporate-filings-announcements",
    };

    std::cout << "warming NSE session cookie...\n";
    http.get("https://www.nseindia.com/", H, 15);

    const auto r = http.get(
        "https://www.nseindia.com/api/corporate-announcements?index=equities", H, 15);
    if (!r.ok()) { std::cerr << "NSE API HTTP " << r.status << "\n"; return 1; }

    nlohmann::json j;
    try { j = nlohmann::json::parse(r.body); }
    catch (const std::exception& e) { std::cerr << "parse: " << e.what() << "\n"; return 1; }

    auto scorer = make_scorer();
    std::cout << "scorer: " << scorer->name() << "   (" << j.size()
              << " latest filings across NSE)\n"
              << std::string(104, '-') << "\n"
              << std::left << std::setw(11) << "symbol" << std::setw(10) << "age"
              << std::setw(30) << "category" << std::right << std::setw(7) << "s"
              << std::setw(6) << "c" << "  text\n" << std::string(104, '-') << "\n";

    int shown = 0, watch_hits = 0;
    for (const auto& a : j) {
        const std::string sym = a.value("symbol", "");
        const bool inw = watch.count(sym) > 0;
        if (!all && !inw) continue;
        const std::string desc = a.value("desc", "");
        const std::string age  = a.value("difference", "");
        std::string text = a.value("attchmntText", "");
        if (text.empty()) text = desc;
        const bool noise = is_noise_category(desc);

        Score sc;
        if (!noise) sc = scorer->score(desc + " — " + text);

        std::cout << std::left << std::setw(11) << sym << std::setw(10) << age
                  << std::setw(30) << desc.substr(0, 28) << std::right
                  << std::fixed << std::setprecision(2);
        if (noise) std::cout << std::setw(7) << "-" << std::setw(6) << "-" << "  (noise, skipped)";
        else       std::cout << std::setw(7) << sc.sentiment << std::setw(6) << sc.confidence
                             << "  " << text.substr(0, 40);
        std::cout << "\n";
        ++shown; if (inw) ++watch_hits;
    }
    if (!shown) std::cout << "(no " << (all ? "" : "watchlist ") << "filings in the latest batch)\n";
    std::cout << std::string(104, '-') << "\n"
              << "shown " << shown << (all ? "" : "  (watchlist hits " + std::to_string(watch_hits) + ")")
              << "\nNote: 'age' is exchange-disclosure-time to now. Sub-minute = you are"
                 " seeing it as fast as anyone without a paid feed.\n";
    return 0;
}

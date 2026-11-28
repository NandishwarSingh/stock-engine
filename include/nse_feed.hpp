#pragma once
// Real-time corporate-announcements feed from NSE.
//
// Why this and not news RSS: NSE corporate filings are the PRIMARY source — the
// legally-mandated disclosure companies must make to the exchange. Media
// headlines are downstream rewrites, minutes to hours later. Fields include an
// exchange timestamp to the second (`an_dt`), a category (`desc`) and the filing
// text (`attchmntText`). The backtest proved next-day news is worthless on
// large caps; the whole point of this feed is to act on the filing within
// seconds, intraday.
//
// NSE gate: the API demands a session cookie minted by the homepage, plus a
// browser UA and Referer. We warm the cookie jar on start and re-warm whenever
// the API rejects us.
#include "types.hpp"
#include "http_client.hpp"
#include "news.hpp"
#include <nlohmann/json.hpp>
#include <thread>
#include <atomic>
#include <functional>
#include <unordered_set>
#include <unordered_map>
#include <string>
#include <vector>

namespace se {

// Categories that are usually just paperwork — skip to save scoring calls and
// avoid noise trades. Everything else is treated as potentially material.
inline bool is_noise_category(const std::string& desc) {
    static const std::vector<std::string> noise = {
        "Copy of Newspaper Publication", "Newspaper Publication",
        "Trading Window", "Advertisement", "74(5)", "Compliance Certificate",
        "Record Date", "Book Closure", "Loss of Share Certificate",
    };
    for (const auto& n : noise)
        if (desc.find(n) != std::string::npos) return true;
    return false;
}

class NseAnnouncementFeed {
public:
    using NewsSink = std::function<void(const NewsEvent&)>;

    NseAnnouncementFeed(std::unordered_set<std::string> watch,
                        std::unique_ptr<IScorer> scorer,
                        NewsSink sink, FeedLog log, int poll_ms = 3000)
        : watch_(std::move(watch)), scorer_(std::move(scorer)),
          sink_(std::move(sink)), log_(std::move(log)), poll_ms_(poll_ms) {
        http_.use_cookie_jar("/tmp/se_nse_cookies.txt");
    }

    void start() {
        running_.store(true);
        th_ = std::thread([this] { loop(); });
        log_(std::string("nse-announcements: started, scorer=") + scorer_->name() +
             ", watching " + std::to_string(watch_.size()) + " symbols, poll " +
             std::to_string(poll_ms_) + "ms");
    }

    void signal_stop() { running_.store(false); }   // non-blocking; drain in parallel
    void stop() {
        running_.store(false);
        if (th_.joinable()) th_.join();
    }

    // Exposed so a probe/CLI can pull one batch without the thread.
    int poll_once(bool emit) { return fetch_and_process(emit); }
    bool warmup() {
        const auto r = http_.get("https://www.nseindia.com/", browser_headers(), 10);
        return r.status != 0;
    }

private:
    std::vector<std::string> browser_headers() const {
        return {
            "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
            "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0 Safari/537.36",
            "Accept: application/json, text/plain, */*",
            "Accept-Language: en-US,en;q=0.9",
            "Referer: https://www.nseindia.com/companies-listing/"
            "corporate-filings-announcements",
        };
    }

    void loop() {
        warmup();
        while (running_.load()) {
            const int got = fetch_and_process(true);
            if (got < 0) { warmup(); }          // rejected -> refresh cookies
            for (int i = 0; i < poll_ms_ / 50 && running_.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    // Returns count of new material announcements, or -1 on API rejection.
    int fetch_and_process(bool emit) {
        const auto r = http_.get(
            "https://www.nseindia.com/api/corporate-announcements?index=equities",
            browser_headers(), 10);
        if (!r.ok()) return -1;
        nlohmann::json j;
        try { j = nlohmann::json::parse(r.body); }
        catch (const std::exception&) { return -1; }
        if (!j.is_array()) return -1;

        int fresh = 0;
        for (const auto& a : j) {
            if (!running_.load() && !first_pass_) break;    // bail fast on stop
            try {
            const std::string sym = jstr(a, "symbol");
            if (!watch_.count(sym)) continue;
            // seq_id may arrive as a number or a string depending on the entry.
            const long seq = jnum(a, "seq_id");
            if (seq && !seen_.insert(seq).second) continue;   // already processed
            if (!first_pass_ && seq == 0) continue;

            const std::string desc = jstr(a, "desc");
            if (is_noise_category(desc)) continue;

            std::string text = jstr(a, "attchmntText");
            if (text.empty()) text = desc;
            const std::string headline = desc.empty() ? text : (desc + " — " + text);
            const std::string an_dt = jstr(a, "an_dt");
            const std::string age   = jstr(a, "difference");

            ++fresh;
            // On the very first pass we seed `seen_` without trading — those
            // filings are already stale. Only act on genuinely new ones.
            if (!first_pass_ && emit) {
                const auto sc = scorer_->score(headline);
                NewsEvent ev;
                ev.symbol = sym; ev.headline = headline;
                ev.sentiment = sc.sentiment; ev.confidence = sc.confidence;
                ev.ts_ns = now_ns();
                log_("nse " + sym + " [" + age + " old] {" + desc + "} s=" +
                     std::to_string(sc.sentiment).substr(0, 5) + " c=" +
                     std::to_string(sc.confidence).substr(0, 4));
                sink_(ev);
            } else if (first_pass_) {
                log_("nse seed " + sym + " {" + desc + "} @ " + an_dt +
                     " (age " + age + ", not traded)");
            }
            } catch (const std::exception&) { continue; }  // skip a malformed entry
        }
        first_pass_ = false;
        return fresh;
    }

    // Defensive JSON readers: NSE mixes types across entries (e.g. seq_id as
    // number or string), so never assume — coerce, and default on anything odd.
    static std::string jstr(const nlohmann::json& o, const char* k) {
        auto it = o.find(k);
        if (it == o.end() || it->is_null()) return {};
        if (it->is_string()) return it->get<std::string>();
        return it->dump();
    }
    static long jnum(const nlohmann::json& o, const char* k) {
        auto it = o.find(k);
        if (it == o.end() || it->is_null()) return 0;
        if (it->is_number_integer()) return it->get<long>();
        if (it->is_number()) return (long)it->get<double>();
        if (it->is_string()) { try { return std::stol(it->get<std::string>()); }
                               catch (...) { return 0; } }
        return 0;
    }

    std::unordered_set<std::string>  watch_;
    std::unique_ptr<IScorer>         scorer_;
    NewsSink                         sink_;
    FeedLog                          log_;
    int                              poll_ms_;
    HttpClient                       http_;
    std::unordered_set<long>         seen_;
    bool                             first_pass_ = true;
    std::thread                      th_;
    std::atomic<bool>                running_{false};
};

} // namespace se

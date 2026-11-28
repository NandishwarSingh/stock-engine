#pragma once
// News lane: RSS polling -> symbol matching -> sentiment scoring -> Engine.
//
// Scoring backends:
//   OpenRouterScorer — LLM scoring via the OpenRouter API (needs
//                      OPENROUTER_API_KEY). Latency: seconds. That is fine:
//                      this lane decides WHAT to trade, it never races WHEN.
//   KeywordScorer    — dependency-free fallback so the pipeline runs without
//                      a key. Crude by design; treat its output accordingly.
#include "types.hpp"
#include "http_client.hpp"
#include <nlohmann/json.hpp>
#include <thread>
#include <atomic>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
#include <algorithm>
#include <cstdlib>

namespace se {

#ifndef SE_FEEDLOG_DEFINED
#define SE_FEEDLOG_DEFINED
using FeedLog = std::function<void(const std::string&)>;
#endif

struct RawNews {
    std::string title;
    std::string link;
    std::string source;
};

// --- tiny RSS <item><title> extractor (good enough for headline feeds) -----
inline std::vector<RawNews> parse_rss(const std::string& xml, const std::string& src) {
    std::vector<RawNews> out;
    size_t pos = 0;
    auto grab = [&](const std::string& body, const char* tag) -> std::string {
        const std::string open = "<" + std::string(tag), close = "</" + std::string(tag) + ">";
        const size_t a = body.find(open);
        if (a == std::string::npos) return {};
        const size_t gt = body.find('>', a);
        const size_t b  = body.find(close, gt);
        if (gt == std::string::npos || b == std::string::npos) return {};
        std::string v = body.substr(gt + 1, b - gt - 1);
        // strip CDATA wrapper
        const size_t c1 = v.find("<![CDATA[");
        if (c1 != std::string::npos) {
            const size_t c2 = v.rfind("]]>");
            v = v.substr(c1 + 9, c2 == std::string::npos ? std::string::npos : c2 - c1 - 9);
        }
        return v;
    };
    while ((pos = xml.find("<item", pos)) != std::string::npos) {
        const size_t end = xml.find("</item>", pos);
        if (end == std::string::npos) break;
        const std::string body = xml.substr(pos, end - pos);
        RawNews n{ grab(body, "title"), grab(body, "link"), src };
        if (!n.title.empty()) out.push_back(std::move(n));
        pos = end + 7;
    }
    return out;
}

// --- symbol matching --------------------------------------------------------
class SymbolMatcher {
public:
    void add(const std::string& symbol, std::vector<std::string> keywords) {
        for (auto& k : keywords) lower(k);
        map_[symbol] = std::move(keywords);
    }
    std::vector<std::string> match(std::string headline) const {
        lower(headline);
        std::vector<std::string> hits;
        for (const auto& [sym, kws] : map_)
            for (const auto& k : kws)
                if (headline.find(k) != std::string::npos) { hits.push_back(sym); break; }
        return hits;
    }
private:
    static void lower(std::string& s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return std::tolower(c); });
    }
    std::unordered_map<std::string, std::vector<std::string>> map_;
};

// --- scorers ----------------------------------------------------------------
struct Score { double sentiment = 0.0; double confidence = 0.0; };

class IScorer {
public:
    virtual ~IScorer() = default;
    virtual Score score(const std::string& headline) = 0;
    virtual const char* name() const = 0;
};

class KeywordScorer : public IScorer {
public:
    Score score(const std::string& headline) override {
        static const std::vector<std::string> pos = {
            "surge", "soar", "jump", "rally", "record", "beats", "beat estimates",
            "profit rises", "profit jumps", "upgrade", "raises guidance", "wins",
            "bags order", "buyback", "bonus", "all-time high", "strong results",
        };
        static const std::vector<std::string> neg = {
            "fall", "plunge", "slump", "drop", "probe", "fraud", "downgrade",
            "cuts guidance", "misses", "loss widens", "penalty", "resigns",
            "fire", "recall", "default", "lawsuit",
        };
        std::string h = headline;
        std::transform(h.begin(), h.end(), h.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        int p = 0, n = 0;
        for (const auto& w : pos) if (h.find(w) != std::string::npos) ++p;
        for (const auto& w : neg) if (h.find(w) != std::string::npos) ++n;
        Score s;
        if (p + n == 0) return s;                          // neutral, zero confidence
        s.sentiment  = double(p - n) / double(p + n);
        s.confidence = 0.55;                               // crude heuristic: modest
        return s;
    }
    const char* name() const override { return "keyword"; }
};

// Static scoring rubric. Deliberately verbose (~200 tokens) and byte-identical
// across every call: DeepSeek/OpenRouter prefix caching works on identical
// 64-token blocks, so a stable, longer system prompt is both better-calibrated
// and cheaper per call once cached.
inline const char* SCORER_SYSTEM_PROMPT =
    "You are a trading signal scorer for Indian equities (NSE/BSE). Input: one "
    "news headline mentioning a listed company. Output: ONLY a JSON object "
    "{\"sentiment\": s, \"confidence\": c} with s in [-1,1] and c in [0,1]. "
    "s is the likely direction and magnitude of the stock's price reaction over "
    "the next hours to days. Strong positive (0.6 to 1.0): earnings beat, large "
    "order win, guidance raise, buyback, favorable regulatory ruling. Mild "
    "positive (0.2 to 0.6): promoter stake increase, analyst upgrade, "
    "partnership. Neutral (-0.2 to 0.2): listicles, market roundups, mixed "
    "results, events already priced in. Mild negative (-0.6 to -0.2): "
    "downgrade, margin pressure, minor penalty. Strong negative (-1.0 to "
    "-0.6): earnings miss, fraud or probe, guidance cut, CEO exit, major "
    "contract loss. c is how unambiguous the headline is for THAT company: "
    "multi-stock listicles and roundups get c at most 0.3; clear single-company "
    "events get c at least 0.7. Output the JSON object only - no prose, no "
    "code fences, no reasoning.";

struct ScoreDetail {
    Score       score;
    double      latency_ms        = 0.0;
    long        prompt_tokens     = 0;
    long        cached_tokens     = 0;
    long        completion_tokens = 0;
    double      cost_usd          = 0.0;
    std::string error;            // empty on success
};

class OpenRouterScorer : public IScorer {
public:
    OpenRouterScorer(std::string api_key, std::string model)
        : key_(std::move(api_key)), model_(std::move(model)) {}

    Score score(const std::string& headline) override {
        return score_detail(headline).score;
    }

    ScoreDetail score_detail(const std::string& headline) {
        auto d = score_once(headline);
        if (!d.error.empty()) {                     // one retry on provider flake
            auto d2 = score_once(headline);
            if (d2.error.empty()) { d2.latency_ms += d.latency_ms; return d2; }
        }
        return d;
    }

private:
    ScoreDetail score_once(const std::string& headline) {
        nlohmann::json req;
        req["model"] = model_;
        // Generous ceiling: some providers ignore the reasoning switch and
        // spend tokens thinking before the JSON; don't let that truncate it.
        req["max_tokens"] = 400;
        // Classification, not deliberation: reasoning burns tokens and seconds.
        req["reasoning"] = { { "enabled", false } };
        req["usage"] = { { "include", true } };
        req["messages"] = nlohmann::json::array({
            { { "role", "system" }, { "content", SCORER_SYSTEM_PROMPT } },
            { { "role", "user" },   { "content", headline } } });

        ScoreDetail d;
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = http_.post("https://openrouter.ai/api/v1/chat/completions",
                                  req.dump(),
                                  { "Authorization: Bearer " + key_,
                                    "Content-Type: application/json" },
                                  /*timeout_s=*/20);   // bounded so shutdown is prompt
        d.latency_ms = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - t0).count();
        if (!r.ok()) { d.error = "HTTP " + std::to_string(r.status); return d; }
        try {
            const auto j = nlohmann::json::parse(r.body);
            if (j.contains("error")) {
                d.error = j["error"].value("message", "provider error");
                return d;
            }
            const auto& u = j.value("usage", nlohmann::json::object());
            d.prompt_tokens     = u.value("prompt_tokens", 0L);
            d.completion_tokens = u.value("completion_tokens", 0L);
            d.cost_usd          = u.value("cost", 0.0);
            if (u.contains("prompt_tokens_details"))
                d.cached_tokens = u["prompt_tokens_details"].value("cached_tokens", 0L);

            const auto& content_j = j.at("choices").at(0).at("message").at("content");
            if (content_j.is_null()) { d.error = "empty content"; return d; }
            const std::string content = content_j.get<std::string>();
            const size_t a = content.find('{'), b = content.rfind('}');
            if (a == std::string::npos || b == std::string::npos) {
                d.error = "no JSON in: " + content.substr(0, 60);
                return d;
            }
            const auto inner = nlohmann::json::parse(content.substr(a, b - a + 1));
            d.score.sentiment  = inner.value("sentiment", 0.0);
            d.score.confidence = inner.value("confidence", 0.0);
        } catch (const std::exception& e) { d.error = e.what(); }
        return d;
    }

    const char* name() const override { return "openrouter"; }

private:
    std::string key_, model_;
    HttpClient  http_;
};

// Picks OpenRouter when a key is present, keyword fallback otherwise.
inline std::unique_ptr<IScorer> make_scorer() {
    const char* key = std::getenv("OPENROUTER_API_KEY");
    const char* model = std::getenv("OPENROUTER_MODEL");
    if (key && *key)
        return std::make_unique<OpenRouterScorer>(
            key, model && *model ? model : "deepseek/deepseek-v4-flash");
    return std::make_unique<KeywordScorer>();
}

// --- the polling lane -------------------------------------------------------
class NewsLane {
public:
    using NewsSink = std::function<void(const NewsEvent&)>;

    NewsLane(std::vector<std::string> feed_urls, SymbolMatcher matcher,
             std::unique_ptr<IScorer> scorer, NewsSink sink, FeedLog log,
             int poll_s = 60)
        : urls_(std::move(feed_urls)), matcher_(std::move(matcher)),
          scorer_(std::move(scorer)), sink_(std::move(sink)),
          log_(std::move(log)), poll_s_(poll_s) {}

    void start() {
        running_.store(true);
        th_ = std::thread([this] { loop(); });
        log_(std::string("news: started, scorer=") + scorer_->name() + ", " +
             std::to_string(urls_.size()) + " feeds, poll " +
             std::to_string(poll_s_) + "s");
    }

    void signal_stop() { running_.store(false); }   // non-blocking; lets lanes drain in parallel
    void stop() {
        running_.store(false);
        if (th_.joinable()) th_.join();
    }

private:
    void loop() {
        HttpClient http;
        while (running_.load()) {
            for (const auto& url : urls_) {
                if (!running_.load()) break;
                const auto r = http.get(url, {}, 10);
                if (!r.ok()) { log_("news: HTTP " + std::to_string(r.status) + " " + url); continue; }
                for (const auto& item : parse_rss(r.body, url)) {
                    if (!running_.load()) break;                // bail fast on stop
                    const size_t h = std::hash<std::string>{}(item.title);
                    if (!seen_.insert(h).second) continue;      // duplicate
                    const auto syms = matcher_.match(item.title);
                    if (syms.empty()) continue;
                    const auto sc = scorer_->score(item.title);  // slow lane: ok to block
                    for (const auto& sym : syms) {
                        NewsEvent ev;
                        ev.symbol = sym; ev.headline = item.title;
                        ev.sentiment = sc.sentiment; ev.confidence = sc.confidence;
                        ev.ts_ns = now_ns();
                        sink_(ev);
                    }
                }
            }
            for (int i = 0; i < poll_s_ * 20 && running_.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    std::vector<std::string>   urls_;
    SymbolMatcher              matcher_;
    std::unique_ptr<IScorer>   scorer_;
    NewsSink                   sink_;
    FeedLog                    log_;
    int                        poll_s_;
    std::unordered_set<size_t> seen_;
    std::thread                th_;
    std::atomic<bool>          running_{false};
};

} // namespace se

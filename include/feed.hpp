#pragma once
// Market data ingress. Two implementations behind one interface:
//   WsFeed       — IndStocks price WebSocket (wss://ws-prices.indstocks.com),
//                  the low-latency path.
//   RestPollFeed — polls /market/quotes/ltp every N ms; fallback when the
//                  WS is unreachable (or for quick tests).
// Both push ticks into a caller-supplied sink (normally Engine::submit_tick).
#include "types.hpp"
#include "http_client.hpp"
#include "ws_client.hpp"
#include <nlohmann/json.hpp>
#include <thread>
#include <atomic>
#include <functional>
#include <unordered_map>
#include <vector>
#include <string>

namespace se {

using TickSink  = std::function<void(const Tick&)>;
using FeedLog   = std::function<void(const std::string&)>;

class IFeed {
public:
    virtual ~IFeed() = default;
    virtual bool start() = 0;
    virtual void stop()  = 0;
    virtual const char* name() const = 0;
};

// ---------------------------------------------------------------------------
class WsFeed : public IFeed {
public:
    WsFeed(std::string token, std::vector<Instrument> watch,
           TickSink sink, FeedLog log)
        : token_(std::move(token)), watch_(std::move(watch)),
          sink_(std::move(sink)), log_(std::move(log)) {}

    bool start() override {
        if (!ws_.connect("ws-prices.indstocks.com", "/api/v1/ws/prices",
                         { "Authorization: " + token_ })) {
            log_("ws: connect failed: " + ws_.last_error());
            return false;
        }
        // {"action":"subscribe","mode":"ltp","instruments":["NSE:2885",...]}
        nlohmann::json sub;
        sub["action"] = "subscribe";
        sub["mode"]   = "ltp";
        for (const auto& in : watch_)
            sub["instruments"].push_back(std::string(to_str(in.exch)) + ":" +
                                         std::to_string(in.token));
        if (!ws_.send_text(sub.dump())) {
            log_("ws: subscribe send failed");
            return false;
        }
        log_("ws: connected + subscribed to " + std::to_string(watch_.size()) +
             " instruments");
        running_.store(true);
        th_ = std::thread([this] {
            ws_.run([this](const std::string& msg) { on_msg(msg); }, running_);
            log_("ws: reader exited");
        });
        return true;
    }

    void stop() override {
        running_.store(false);
        ws_.stop();
        if (th_.joinable()) th_.join();
        ws_.close();
    }

    const char* name() const override { return "WS"; }

private:
    // {"mode":"ltp","instrument":"2885","timestamp":...,"data":{"ltp":1426}}
    void on_msg(const std::string& msg) {
        try {
            const auto j = nlohmann::json::parse(msg);
            if (!j.contains("data") || !j.contains("instrument")) return;   // heartbeat etc.
            Tick t;
            const auto& inst = j["instrument"];
            t.token = inst.is_string() ? std::stoi(inst.get<std::string>())
                                       : inst.get<int32_t>();
            t.ltp   = j["data"].value("ltp", 0.0);
            t.ts_ns = now_ns();
            if (t.token && t.ltp > 0) sink_(t);
        } catch (const std::exception&) { /* non-JSON heartbeat — ignore */ }
    }

    std::string             token_;
    std::vector<Instrument> watch_;
    TickSink                sink_;
    FeedLog                 log_;
    WsClient                ws_;
    std::thread             th_;
    std::atomic<bool>       running_{false};
};

// ---------------------------------------------------------------------------
class RestPollFeed : public IFeed {
public:
    RestPollFeed(std::string token, std::vector<Instrument> watch,
                 TickSink sink, FeedLog log, int interval_ms = 1000)
        : token_(std::move(token)), watch_(std::move(watch)),
          sink_(std::move(sink)), log_(std::move(log)), interval_ms_(interval_ms) {
        for (size_t i = 0; i < watch_.size(); ++i) {
            if (i) codes_ += ",";
            codes_ += std::string(to_str(watch_[i].exch)) + "_" +
                      std::to_string(watch_[i].token);
        }
    }

    bool start() override {
        running_.store(true);
        th_ = std::thread([this] { loop(); });
        log_("rest-poll: started (" + std::to_string(interval_ms_) + "ms interval)");
        return true;
    }

    void stop() override {
        running_.store(false);
        if (th_.joinable()) th_.join();
    }

    const char* name() const override { return "REST-POLL"; }

private:
    void loop() {
        HttpClient http;
        const std::string url =
            "https://api.indstocks.com/market/quotes/ltp?scrip-codes=" + codes_;
        while (running_.load()) {
            const auto r = http.get(url, { "Authorization: " + token_ }, 10);
            if (r.ok()) {
                try {
                    const auto j = nlohmann::json::parse(r.body);
                    // {"status":"success","data":{"NSE_3045":{"live_price":1044.3},...}}
                    for (auto& [code, v] : j.value("data",
                                                   nlohmann::json::object()).items()) {
                        const auto us = code.find('_');
                        if (us == std::string::npos) continue;
                        Tick t;
                        t.token = std::stoi(code.substr(us + 1));
                        t.ltp   = v.value("live_price", 0.0);
                        t.ts_ns = now_ns();
                        if (t.token && t.ltp > 0) sink_(t);
                    }
                } catch (const std::exception& e) {
                    log_(std::string("rest-poll: bad json: ") + e.what());
                }
            } else {
                log_("rest-poll: HTTP " + std::to_string(r.status));
            }
            for (int i = 0; i < interval_ms_ / 50 && running_.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    std::string             token_;
    std::vector<Instrument> watch_;
    TickSink                sink_;
    FeedLog                 log_;
    int                     interval_ms_;
    std::string             codes_;
    std::thread             th_;
    std::atomic<bool>       running_{false};
};

} // namespace se

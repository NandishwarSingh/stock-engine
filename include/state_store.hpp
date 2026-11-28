#pragma once
// Shared engine → GUI state. Everything the dashboard shows lives here;
// the HTTP server serializes it on demand. Updated from feed/engine threads,
// read from the server thread — one mutex, tiny critical sections.
#include "types.hpp"
#include <nlohmann/json.hpp>
#include <mutex>
#include <deque>
#include <unordered_map>
#include <string>
#include <vector>

namespace se {

class StateStore {
public:
    struct PriceRow { std::string symbol; double ltp = 0; double z = 0; int64_t ts_ns = 0; };
    struct PosRow   { std::string symbol; int qty = 0; double entry = 0;
                      double target = 0; double ltp = 0; double net_now = 0; };

    void set_static(std::string mode, std::string feed, std::string scorer) {
        std::lock_guard<std::mutex> lk(mu_);
        mode_ = std::move(mode); feed_ = std::move(feed); scorer_ = std::move(scorer);
    }

    void price(int32_t token, const std::string& sym, double ltp, double z) {
        std::lock_guard<std::mutex> lk(mu_);
        prices_[token] = PriceRow{ sym, ltp, z, now_ns() };
    }

    void positions(std::vector<PosRow> rows) {
        std::lock_guard<std::mutex> lk(mu_);
        pos_ = std::move(rows);
    }

    void tiles(double cash, double realized, long signals, long orders) {
        std::lock_guard<std::mutex> lk(mu_);
        cash_ = cash; realized_ = realized; signals_ = signals; orders_ = orders;
    }

    void event(const std::string& line) {
        std::lock_guard<std::mutex> lk(mu_);
        events_.push_front(line);
        if (events_.size() > 200) events_.pop_back();
    }

    std::string to_json() const {
        std::lock_guard<std::mutex> lk(mu_);
        nlohmann::json j;
        j["mode"] = mode_; j["feed"] = feed_; j["scorer"] = scorer_;
        j["cash"] = cash_; j["realized"] = realized_;
        j["signals"] = signals_; j["orders"] = orders_;
        j["now_ns"] = now_ns();
        for (const auto& [tok, p] : prices_)
            j["watchlist"].push_back({ { "token", tok }, { "symbol", p.symbol },
                                       { "ltp", p.ltp }, { "z", p.z },
                                       { "ts_ns", p.ts_ns } });
        for (const auto& p : pos_)
            j["positions"].push_back({ { "symbol", p.symbol }, { "qty", p.qty },
                                       { "entry", p.entry }, { "target", p.target },
                                       { "ltp", p.ltp }, { "net_now", p.net_now } });
        j["events"] = events_;
        if (!j.contains("watchlist")) j["watchlist"] = nlohmann::json::array();
        if (!j.contains("positions")) j["positions"] = nlohmann::json::array();
        return j.dump();
    }

private:
    mutable std::mutex mu_;
    std::string mode_ = "PAPER", feed_ = "-", scorer_ = "-";
    double cash_ = 0, realized_ = 0;
    long signals_ = 0, orders_ = 0;
    std::unordered_map<int32_t, PriceRow> prices_;
    std::vector<PosRow>                   pos_;
    std::deque<std::string>               events_;
};

} // namespace se

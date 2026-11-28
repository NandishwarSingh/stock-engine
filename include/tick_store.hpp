#pragma once
// Concurrent latest-tick store keyed by scrip token (your "C++ maps").
// Many readers (strategy, GUI), one writer (feed handler): shared_mutex fits.
// If a single symbol's tick rate ever dominates, shard by token % N to cut
// contention — the interface stays the same.
#include "types.hpp"
#include "stats.hpp"
#include <unordered_map>
#include <shared_mutex>
#include <mutex>
#include <optional>

namespace se {

struct SymbolState {
    Tick          last;
    RollingStats  price;      // all-history stats
    WindowedStats recent{64}; // recent-regime stats
};

class TickStore {
public:
    void on_tick(const Tick& t) {
        std::unique_lock lk(mu_);
        auto& s = map_[t.token];
        s.last = t;
        s.price.add(t.ltp);
        s.recent.add(t.ltp);
    }

    std::optional<Tick> latest(int32_t token) const {
        std::shared_lock lk(mu_);
        auto it = map_.find(token);
        if (it == map_.end()) return std::nullopt;
        return it->second.last;
    }

    // Snapshot enough state for a decision under a single lock acquisition.
    struct Snapshot { Tick last; double zscore_recent; std::size_t samples; };

    std::optional<Snapshot> snapshot(int32_t token) const {
        std::shared_lock lk(mu_);
        auto it = map_.find(token);
        if (it == map_.end()) return std::nullopt;
        const auto& s = it->second;
        return Snapshot{ s.last, s.recent.zscore(s.last.ltp), s.recent.size() };
    }

    std::size_t size() const {
        std::shared_lock lk(mu_);
        return map_.size();
    }

private:
    mutable std::shared_mutex                mu_;
    std::unordered_map<int32_t, SymbolState> map_;
};

} // namespace se

#pragma once
// Streaming numerical stats for the hot path — no allocations, O(1) per update.
#include <cstddef>
#include <cmath>
#include <deque>

namespace se {

// Welford online mean/variance. Cheap enough to run per-tick per-symbol.
class RollingStats {
public:
    void add(double x) {
        ++n_;
        const double delta = x - mean_;
        mean_ += delta / static_cast<double>(n_);
        m2_   += delta * (x - mean_);
        last_ = x;
    }
    std::size_t count()  const { return n_; }
    double      mean()   const { return mean_; }
    double      last()   const { return last_; }
    double      variance() const { return n_ > 1 ? m2_ / static_cast<double>(n_ - 1) : 0.0; }
    double      stddev() const { return std::sqrt(variance()); }

    // How many std-devs the current value sits from the mean.
    double zscore(double x) const {
        const double sd = stddev();
        return sd > 1e-12 ? (x - mean_) / sd : 0.0;
    }

private:
    std::size_t n_    = 0;
    double      mean_ = 0.0;
    double      m2_   = 0.0;
    double      last_ = 0.0;
};

// Fixed-window stats when you care about recent regime, not all history.
class WindowedStats {
public:
    explicit WindowedStats(std::size_t window = 64) : window_(window) {}

    void add(double x) {
        buf_.push_back(x);
        sum_ += x;
        if (buf_.size() > window_) {
            sum_ -= buf_.front();
            buf_.pop_front();
        }
    }
    std::size_t size() const { return buf_.size(); }
    double mean() const { return buf_.empty() ? 0.0 : sum_ / static_cast<double>(buf_.size()); }

    double stddev() const {
        if (buf_.size() < 2) return 0.0;
        const double m = mean();
        double acc = 0.0;
        for (double v : buf_) acc += (v - m) * (v - m);
        return std::sqrt(acc / static_cast<double>(buf_.size() - 1));
    }

    // Simple momentum: last value vs window mean, normalized.
    double zscore(double x) const {
        const double sd = stddev();
        return sd > 1e-12 ? (x - mean()) / sd : 0.0;
    }

private:
    std::size_t       window_;
    std::deque<double> buf_;
    double            sum_ = 0.0;
};

} // namespace se

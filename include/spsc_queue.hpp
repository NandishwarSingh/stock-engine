#pragma once
// Bounded lock-free single-producer / single-consumer ring buffer.
// This is the "low latency" plumbing: the feed thread pushes, one consumer
// pops, and neither ever takes a lock. Capacity is rounded up to a power of two
// so index wrap is a mask, not a modulo.
#include <atomic>
#include <cstddef>
#include <vector>
#include <optional>

namespace se {

template <typename T>
class SpscQueue {
public:
    explicit SpscQueue(std::size_t capacity_pow2 = 1u << 16)
        : cap_(round_up_pow2(capacity_pow2)), mask_(cap_ - 1), buf_(cap_) {}

    // Producer side. Returns false if the ring is full (consumer fell behind).
    bool push(const T& v) {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & mask_;
        if (next == tail_.load(std::memory_order_acquire))
            return false; // full
        buf_[head] = v;
        head_.store(next, std::memory_order_release);
        return true;
    }

    // Consumer side.
    std::optional<T> pop() {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire))
            return std::nullopt; // empty
        T v = buf_[tail];
        tail_.store((tail + 1) & mask_, std::memory_order_release);
        return v;
    }

    std::size_t capacity() const { return cap_; }

private:
    static std::size_t round_up_pow2(std::size_t v) {
        std::size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    const std::size_t        cap_;
    const std::size_t        mask_;
    std::vector<T>           buf_;
    std::atomic<std::size_t> head_{0}; // written by producer
    std::atomic<std::size_t> tail_{0}; // written by consumer
};

} // namespace se

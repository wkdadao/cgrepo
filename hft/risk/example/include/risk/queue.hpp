#pragma once

#include "risk/types.hpp"
#include <atomic>
#include <memory>
#include <stdexcept>
#include <utility>

namespace risk {

using MessagePtr = std::shared_ptr<const Message>;

// Exactly one producer and one consumer for the queue's entire running lifetime.
// Empty slot separation supports an effective capacity of one (useful for tests).
class Channel {
public:
    explicit Channel(std::size_t capacity)
        : slots_(capacity + 1), ring_(std::make_unique<MessagePtr[]>(slots_)) {
        if (capacity == 0) throw std::invalid_argument("queue capacity must be positive");
    }
    bool try_push(const MessagePtr& message) {
        const auto head = head_.load(std::memory_order_relaxed);
        const auto next = increment(head);
        const auto tail = tail_.load(std::memory_order_acquire);
        if (next == tail) { ++full_count; return false; }
        ring_[head] = message;
        head_.store(next, std::memory_order_release);
        ++sent_count;
        const auto used = (next + slots_ - tail) % slots_;
        if (used > high_water) high_water = used;
        return true;
    }
    bool try_pop(MessagePtr& message) {
        const auto tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return false;
        message = std::move(ring_[tail]);
        tail_.store(increment(tail), std::memory_order_release);
        return true;
    }
    // Producer-owned counters; inspect only after all executors have joined.
    std::uint64_t full_count{};
    std::uint64_t sent_count{};
    std::size_t high_water{};
private:
    std::size_t increment(std::size_t i) const { return (i + 1) % slots_; }
    const std::size_t slots_;
    std::unique_ptr<MessagePtr[]> ring_;
    alignas(64) std::atomic<std::size_t> head_{};
    alignas(64) std::atomic<std::size_t> tail_{};
};

template<class T> MessagePtr message(T value) {
    return std::make_shared<const Message>(std::move(value));
}

} // namespace risk

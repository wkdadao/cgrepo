#include "risk/runtime.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace risk {

void Node::send(Channel* channel, const MessagePtr& payload) {
    pending_.push_back({channel, payload});
}
void Node::broadcast(const MessagePtr& payload) {
    for (auto* channel : outputs_) send(channel, payload);
}
void Node::clear_delivered() {
    if (!pending()) { pending_.clear(); cursor_ = 0; }
}
bool Node::flush_one() {
    if (!pending()) return false;
    auto& target = pending_[cursor_];
    if (!target.channel->try_push(target.payload)) return false;
    // Advance only on success. Retrying a partial fan-out cannot resend successes.
    ++cursor_;
    clear_delivered();
    return true;
}

void BarrierNode::add_input(Channel* channel) {
    inputs_.push_back(channel);
    barriers_.emplace_back();
}

bool BarrierNode::async_run(std::size_t budget) {
    bool progress = false;
    while (budget-- && !done_) {
        if (pending()) {
            if (!flush_one()) return progress; // Yield, including co-located consumers.
            progress = true;
            continue;
        }
        if (publishing_cut_) {
            publishing_cut_ = false;
            computing_ = false;
            ++expected_epoch_;
            for (auto& barrier : barriers_) barrier.reset();
            if (current_.final) done_ = true;
            progress = true;
            continue;
        }
        if (computing_) {
            if (cut_step()) {
                broadcast(message(current_));
                publishing_cut_ = true;
            }
            progress = true;
            continue;
        }
        bool consumed = false;
        for (std::size_t scanned = 0; scanned < inputs_.size(); ++scanned) {
            const auto i = next_input_++ % inputs_.size();
            if (barriers_[i]) continue;
            MessagePtr payload;
            if (!inputs_[i]->try_pop(payload)) continue;
            consumed = true;
            progress = true;
            if (const auto* boundary = std::get_if<Cut>(payload.get())) {
                if (boundary->epoch != expected_epoch_)
                    throw std::logic_error(name() + ": unexpected cut epoch");
                barriers_[i] = *boundary;
                if (std::all_of(barriers_.begin(), barriers_.end(),
                                [](const auto& b) { return b.has_value(); })) {
                    current_ = *barriers_.front();
                    for (const auto& b : barriers_)
                        if (*b != current_) throw std::logic_error("incompatible cut metadata");
                    begin_cut(current_);
                    computing_ = true;
                }
            } else {
                on_message(*payload);
            }
            break;
        }
        if (!consumed) return progress;
    }
    return progress;
}

void execute(const std::vector<std::vector<Node*>>& placement, const Options& options) {
    std::atomic<bool> stop{};
    std::mutex failure_mutex;
    std::exception_ptr failure;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options.timeout_ms);
    auto worker = [&](const std::vector<Node*>& nodes) {
        try {
            std::size_t round = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                bool unfinished = false, progress = false;
                ++round;
                for (auto* node : nodes) {
                    if (node->done()) continue;
                    unfinished = true;
                    if (node->name().starts_with("B.") && round % options.slow_b_every != 0)
                        continue;
                    progress = node->async_run(options.budget) || progress;
                }
                if (!unfinished) return;
                if (std::chrono::steady_clock::now() > deadline)
                    throw std::runtime_error("executor timeout: stalled dependency or insufficient capacity");
                if (!progress) std::this_thread::yield();
            }
        } catch (...) {
            std::lock_guard lock(failure_mutex);
            if (!failure) failure = std::current_exception();
            stop.store(true, std::memory_order_relaxed);
        }
    };
    // jthread also joins already-created workers if thread creation throws.
    std::vector<std::jthread> threads;
    try {
        for (const auto& nodes : placement) threads.emplace_back(worker, std::cref(nodes));
    } catch (...) {
        stop.store(true, std::memory_order_relaxed);
        throw;
    }
    for (auto& thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);
}

} // namespace risk

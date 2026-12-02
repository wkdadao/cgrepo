#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace risk {
using Version = std::uint64_t;
template<class T> struct Frame { Version epoch, cut; bool complete; T data; };
template<class T> using Ptr = std::shared_ptr<const Frame<T>>;
// Exactly one producer and one consumer; usable capacity N-1.
template<class T, std::size_t N = 2> class Spsc {
    static_assert(N > 1);
    std::array<Ptr<T>, N> slots_{};
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};
public:
    bool room() const {
        return (tail_.load(std::memory_order_relaxed)+1)%N != head_.load(std::memory_order_acquire);
    }
    void push(Ptr<T> p) {
        if (!room()) throw std::logic_error("full channel");
        auto t=tail_.load(std::memory_order_relaxed);
        slots_[t]=std::move(p); tail_.store((t+1)%N,std::memory_order_release);
    }
    Ptr<T> peek() const {
        auto h=head_.load(std::memory_order_relaxed);
        if(h==tail_.load(std::memory_order_acquire)) return {};
        return slots_[h];
    }
    void pop() {
        auto h=head_.load(std::memory_order_relaxed);
        slots_[h].reset(); head_.store((h+1)%N,std::memory_order_release);
    }
};
enum class Status { Idle, WaitingDependency, Backpressured, Progress };
struct Task { virtual Status async_run()=0; virtual ~Task()=default; };
// Each input emits one immutable frame per epoch, including no-change epochs.
// All output edges must have capacity before state is mutated. A consumer can
// only free capacity, so the preflight remains valid for this single writer.
template<class Out,class... In> class Stage final : public Task {
    std::tuple<Spsc<In>*...> in_;
    std::vector<Spsc<Out>*> out_;
    std::function<Out(const In&...)> fn_;
    Version last_=0;
public:
    Stage(std::tuple<Spsc<In>*...> in, std::vector<Spsc<Out>*> out,
          std::function<Out(const In&...)> fn):in_(in),out_(std::move(out)),fn_(std::move(fn)) {}
    Status async_run() override {
        auto frames=std::apply([](auto*... q){return std::tuple{q->peek()...};},in_);
        if (!std::apply([](auto const&... f){return (bool(f)||...);},frames)) return Status::Idle;
        if (!std::apply([](auto const&... f){return (bool(f)&&...);},frames)) return Status::WaitingDependency;
        const auto& first=*std::get<0>(frames);
        if(first.epoch!=last_+1 || !std::apply([&](auto const&... f){return ((f->epoch==first.epoch && f->cut==first.cut)&&...);},frames))
            throw std::logic_error("epoch/cut mismatch");
        for(auto* q:out_) if(!q->room()) return Status::Backpressured;
        auto complete=std::apply([](auto const&... f){return (f->complete&&...);},frames);
        auto data=std::apply([&](auto const&... f){return fn_(f->data...);},frames);
        auto result=std::make_shared<const Frame<Out>>(Frame<Out>{first.epoch,first.cut,complete,std::move(data)});
        for(auto* q:out_) q->push(result);
        std::apply([](auto*... q){(q->pop(),...);},in_);
        last_=first.epoch;
        return Status::Progress;
    }
};
} // namespace risk

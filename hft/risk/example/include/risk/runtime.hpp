#pragma once

#include "risk/queue.hpp"
#include <optional>
#include <string>
#include <vector>

namespace risk {

struct Delivery { Channel* channel{}; MessagePtr payload; };

// One Node is one logical processor: (pipeline, parallelIndex).
// Physical placement is external; async_run never launches or owns a thread.
class Node {
public:
    explicit Node(std::string name) : name_(std::move(name)) {}
    virtual ~Node() = default;
    virtual bool async_run(std::size_t budget) = 0;
    bool done() const { return done_; } // Read only by owner, or after join.
    const std::string& name() const { return name_; }
protected:
    void send(Channel* channel, const MessagePtr& payload);
    void broadcast(const MessagePtr& payload);
    bool flush_one();
    bool pending() const { return cursor_ != pending_.size(); }
    void clear_delivered();
    std::vector<Channel*> outputs_;
    bool done_{};
private:
    std::string name_;
    std::vector<Delivery> pending_;
    std::size_t cursor_{};
};

// Alignment stops consuming only the input that reached its barrier.
// Other inputs can continue; other Nodes on this executor always get a turn.
class BarrierNode : public Node {
public:
    using Node::Node;
    void add_input(Channel* channel);
    void add_output(Channel* channel) { outputs_.push_back(channel); }
    bool async_run(std::size_t budget) final;
protected:
    virtual void on_message(const Message& payload) = 0;
    virtual void begin_cut(const Cut& cut) = 0;
    virtual bool cut_step() = 0; // One key per call; true when finished.
    const Cut& cut() const { return current_; }
    Version expected_epoch() const { return expected_epoch_; }
private:
    std::vector<Channel*> inputs_;
    std::vector<std::optional<Cut>> barriers_;
    std::size_t next_input_{};
    Version expected_epoch_{1};
    Cut current_;
    bool computing_{};
    bool publishing_cut_{};
};

// The scheduler invokes at most one Node::async_run at a time on each executor.
void execute(const std::vector<std::vector<Node*>>& placement, const Options& options);

} // namespace risk

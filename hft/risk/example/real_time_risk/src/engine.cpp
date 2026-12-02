#include "risk/engine.hpp"
#include "risk/runtime.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace risk {
namespace {

std::size_t index(Source source) { return static_cast<std::size_t>(source); }
bool expired(std::uint64_t now, std::uint64_t timestamp, std::uint64_t max_age) {
    return now >= timestamp && now - timestamp > max_age;
}
bool known_account(const Options& options, Account account) {
    return std::binary_search(options.accounts.begin(), options.accounts.end(), account);
}
void validate_options(const Options& o) {
    if (o.partitions == 0 || o.partitions > 16 || o.queue_capacity == 0 ||
        o.queue_capacity > 1'000'000 || o.budget == 0 || o.epoch_events == 0 ||
        o.reorder_capacity == 0 || o.timeout_ms == 0 || o.slow_b_every == 0 || o.executors > 32)
        throw std::invalid_argument("invalid runtime options");
    if (o.layout != "single" && o.layout != "dual" && o.layout != "split")
        throw std::invalid_argument("layout must be single, dual, or split");
    if (o.accounts.empty() || !std::is_sorted(o.accounts.begin(),o.accounts.end()) ||
        o.accounts.front() == 0 ||
        std::adjacent_find(o.accounts.begin(),o.accounts.end()) != o.accounts.end())
        throw std::invalid_argument("accounts must be sorted, unique, nonzero");
    for (const auto& [name,executor] : o.executor_overrides)
        if (name.empty() || executor >= 32) throw std::invalid_argument("invalid executor override");
}

class Feeder final : public Node {
public:
    Feeder(Source source, const std::vector<Event>& events, Channel* output)
        : Node("Source." + std::to_string(index(source))), source_(source),
          events_(events), output_(output) {}
    bool async_run(std::size_t budget) override {
        bool progress = false;
        while (budget-- && !done_) {
            if (pending()) {
                if (!flush_one()) return progress;
                progress = true;
            } else if (sent_end_) {
                done_ = true;
                progress = true;
            } else if (offset_ < events_.size()) {
                const auto& event = events_[offset_++];
                if (event.source != source_) throw std::invalid_argument("source channel identity mismatch");
                send(output_, message(event));
                progress = true;
            } else {
                send(output_, message(SourceEnd{}));
                sent_end_ = true;
                progress = true;
            }
        }
        return progress;
    }
private:
    Source source_;
    const std::vector<Event>& events_;
    Channel* output_;
    std::size_t offset_{};
    bool sent_end_{};
};

class Input final : public Node {
public:
    explicit Input(const Options& options, const Journal* replay)
        : Node("Input.0"), options_(options), replay_(replay) {
        if (replay_ && (replay_->empty() || !std::holds_alternative<Cut>(replay_->back()) ||
                         !std::get<Cut>(replay_->back()).final))
            throw std::invalid_argument("replay requires a final cut");
    }
    void add_output(Channel* output) { outputs_.push_back(output); }
    std::array<Channel*, source_count> sources{};
    std::vector<Channel*> to_a, to_b, to_c;
    Journal journal;
    Metrics metrics;

    bool async_run(std::size_t budget) override {
        bool progress = false;
        while (budget-- && !done_) {
            if (pending()) {
                if (!flush_one()) return progress;
                progress = true;
                continue;
            }
            if (publishing_) {
                publishing_ = false;
                if (final_sent_) done_ = true;
                progress = true;
                continue;
            }
            if (replay_) {
                replay_step(); progress = true; continue;
            }
            if (since_cut_ >= options_.epoch_events) {
                publish_cut(false); progress = true; continue;
            }
            bool admitted = false;
            for (std::size_t scan = 0; scan < source_count; ++scan) {
                const auto i = next_ready_++ % source_count;
                auto& state = streams_[i];
                const auto ready = state.waiting.find(state.expected);
                if (ready == state.waiting.end()) continue;
                auto event = ready->second;
                state.waiting.erase(ready);
                ++state.expected;
                admit(std::move(event));
                admitted = true; break;
            }
            if (admitted) { progress = true; continue; }
            bool received = false;
            for (std::size_t scan = 0; scan < source_count; ++scan) {
                const auto i = next_source_++ % source_count;
                if (streams_[i].ended) continue;
                MessagePtr raw;
                if (!sources[i]->try_pop(raw)) continue;
                if (std::holds_alternative<SourceEnd>(*raw)) streams_[i].ended = true;
                else receive(i,std::get<Event>(*raw));
                received = true; break;
            }
            if (received) { progress = true; continue; }
            if (std::all_of(streams_.begin(),streams_.end(),[](const auto& s) { return s.ended; })) {
                publish_cut(true); progress = true; continue;
            }
            return progress;
        }
        return progress;
    }

private:
    struct Stream {
        Version expected{1};
        bool ended{};
        std::map<Version,Event> waiting;
        std::map<Version,Event> seen; // Educational exact duplicate/conflict detection.
    };
    void conflict() { flags_ |= InputConflict; ++metrics.conflicts; }
    void receive(std::size_t source, const Event& event) {
        auto& state = streams_[source];
        // Session generation is configured as 1 for this run. Reconnect requires
        // an explicit recovery protocol; silently resetting a delta stream is unsafe.
        if (index(event.source) != source || event.source_epoch != 1 || event.source_seq == 0) {
            conflict(); return;
        }
        const auto previous = state.seen.find(event.source_seq);
        if (previous != state.seen.end()) {
            if (previous->second != event) conflict();
            else ++metrics.source_duplicates;
            return;
        }
        if (state.waiting.size() >= options_.reorder_capacity)
            throw std::runtime_error("source reorder buffer exhausted: recovery required");
        if (event.source_seq > state.expected) ++metrics.out_of_order;
        state.seen.emplace(event.source_seq,event);
        state.waiting.emplace(event.source_seq,event);
    }

    template<class T, class Key>
    bool accept_version(std::map<Key,T>& states, Key key, const T& value) {
        const auto it = states.find(key);
        if (it != states.end()) {
            if (value.version < it->second.version) { ++metrics.stale_business_versions; return false; }
            if (value.version == it->second.version) {
                if (value != it->second) conflict(); else ++metrics.business_duplicates;
                return false;
            }
        }
        states[key] = value;
        return true;
    }
    bool accept_trade(const Trade& value, Source carrier) {
        if (index(carrier) > 1 || index(value.authority) > 1 || value.id == 0 ||
            value.revision == 0 || !known_account(options_,value.account) ||
            value.instrument > 1 || value.venue > 1 || value.quantity == 0 ||
            value.quantity < -1'000'000'000LL || value.quantity > 1'000'000'000LL ||
            value.price <= 0 || value.price > 1'000 * scale) { conflict(); return false; }
        const auto it = trades_.find(value.id);
        if (it != trades_.end()) {
            const auto& old = it->second;
            if (old.authority != value.authority) { conflict(); return false; }
            if (value.revision < old.revision) { ++metrics.stale_business_versions; return false; }
            if (value.revision == old.revision) {
                if (value != old) conflict(); else ++metrics.business_duplicates;
                return false;
            }
            if (value.account != old.account || value.instrument != old.instrument || value.venue != old.venue) {
                conflict(); return false; // Routing identity changes require old+new rerouting.
            }
        } else if (value.cancelled) { conflict(); return false; }
        trades_[value.id] = value;
        return true;
    }
    void normalize_and_route(const Event& event) {
        if (const auto* trade = std::get_if<Trade>(&event.body)) {
            if (!accept_trade(*trade,event.source)) return;
            auto shared = std::make_shared<const Event>(event);
            send(to_a[position_partition(trade->account,trade->instrument,to_a.size())],
                 message(PositionInput{shared}));
            send(to_a[activity_partition(trade->account,trade->venue,to_a.size())],
                 message(ActivityInput{shared}));
        } else if (const auto* quote = std::get_if<Quote>(&event.body)) {
            if (event.source != Source::Market || quote->instrument > 1 ||
                quote->version == 0 || quote->price <= 0 || quote->price > 1'000 * scale) {
                conflict(); return;
            }
            if (!accept_version(quotes_,quote->instrument,*quote)) return;
            const auto shared = message(event);
            for (auto* target : to_b) send(target,shared);
        } else if (const auto* rate = std::get_if<Rate>(&event.body)) {
            if (event.source != Source::Rates || rate->currency == 0 || rate->currency > 2 ||
                rate->version == 0 || rate->price <= 0 || rate->price > 1'000 * scale) {
                conflict(); return;
            }
            if (!accept_version(rates_,rate->currency,*rate)) return;
            const auto shared = message(event);
            for (auto* target : to_c) send(target,shared);
        } else if (const auto* limit = std::get_if<Limit>(&event.body)) {
            if (event.source != Source::Config || !known_account(options_,limit->account) ||
                limit->version == 0 || limit->gross_usd < 0 || limit->turnover_usd < 0) {
                conflict(); return;
            }
            if (!accept_version(limits_,limit->account,*limit)) return;
            send(to_c[account_partition(limit->account,to_c.size())],message(event));
        } else if (event.source != Source::Config) conflict();
    }
    void admit(Event event) {
        event.ingress_seq = ++through_;
        time_ms_ = std::max(time_ms_,event.time_ms);
        ++since_cut_;
        journal.emplace_back(event); // Record admitted merge order, before business dedup.
        normalize_and_route(event);
    }
    std::array<SourceProgress,source_count> source_progress() const {
        std::array<SourceProgress,source_count> progress;
        for (std::size_t i=0;i<source_count;++i) progress[i] = {1,streams_[i].expected-1};
        return progress;
    }
    void publish_cut(bool final) {
        Cut cut{++epoch_,through_,time_ms_,final,flags_,source_progress()};
        for (const auto& stream : streams_)
            if (!stream.waiting.empty() && !stream.waiting.contains(stream.expected))
                cut.flags |= SourceIncomplete;
        journal.emplace_back(cut);
        broadcast(message(cut));
        publishing_ = true;
        final_sent_ = final;
        since_cut_ = 0;
    }
    void replay_step() {
        if (replay_offset_ >= replay_->size()) throw std::runtime_error("replay ended before final cut");
        const auto& entry = (*replay_)[replay_offset_++];
        if (const auto* event = std::get_if<Event>(&entry)) {
            if (index(event->source) >= source_count || event->ingress_seq != through_+1 ||
                event->source_epoch != 1 || event->source_seq != streams_[index(event->source)].expected)
                throw std::runtime_error("invalid replay event order or source progress");
            ++streams_[index(event->source)].expected;
            admit(*event);
        } else {
            const auto& cut = std::get<Cut>(entry);
            if (cut.epoch != epoch_+1 || cut.through != through_ || cut.time_ms != time_ms_ ||
                cut.sources != source_progress() || (flags_ & ~cut.flags) != 0 ||
                (cut.flags & ~(SourceIncomplete|InputConflict)) != 0 ||
                (cut.final && replay_offset_ != replay_->size()))
                throw std::runtime_error("invalid replay cut");
            ++epoch_;
            flags_ |= cut.flags & InputConflict; // Includes conflicts observed before admission.
            journal.emplace_back(cut);
            broadcast(message(cut));
            publishing_ = true;
            final_sent_ = cut.final;
            since_cut_ = 0;
        }
    }
    const Options& options_;
    const Journal* replay_{};
    std::array<Stream,source_count> streams_;
    std::map<std::uint64_t,Trade> trades_;
    std::map<Instrument,Quote> quotes_;
    std::map<std::uint32_t,Rate> rates_;
    std::map<Account,Limit> limits_;
    std::size_t next_source_{}, next_ready_{}, since_cut_{}, replay_offset_{};
    Version through_{}, epoch_{};
    std::uint64_t time_ms_{};
    std::uint32_t flags_{};
    bool publishing_{}, final_sent_{};
};

class PositionActivity final : public BarrierNode {
public:
    PositionActivity(std::size_t partition, std::size_t partitions)
        : BarrierNode("A."+std::to_string(partition)), partition_(partition), partitions_(partitions) {}
    std::vector<Channel*> to_b, to_c;
private:
    void on_message(const Message& payload) override {
        if (const auto* input = std::get_if<PositionInput>(&payload)) {
            const auto& event = *input->event;
            const auto& trade = std::get<Trade>(event.body);
            if (position_partition(trade.account,trade.instrument,partitions_) != partition_)
                throw std::logic_error("D1 state ownership violation");
            auto& state = positions_[{trade.account,trade.instrument}];
            state.key = {trade.account,trade.instrument};
            const auto old = position_trades_.find(trade.id);
            if (old != position_trades_.end() && !old->second.cancelled) {
                state.quantity = checked_sub(state.quantity,old->second.quantity);
                state.cash_usd = checked_add(state.cash_usd,checked_mul(old->second.quantity,old->second.price));
            }
            if (!trade.cancelled) {
                state.quantity = checked_add(state.quantity,trade.quantity);
                state.cash_usd = checked_sub(state.cash_usd,checked_mul(trade.quantity,trade.price));
            }
            position_trades_[trade.id] = trade;
            ++state.version; state.cause_seq = event.ingress_seq;
        } else if (const auto* input = std::get_if<ActivityInput>(&payload)) {
            const auto& event = *input->event;
            const auto& trade = std::get<Trade>(event.body);
            if (activity_partition(trade.account,trade.venue,partitions_) != partition_)
                throw std::logic_error("D3 state ownership violation");
            auto& state = activities_[{trade.account,trade.venue}];
            state.key = {trade.account,trade.venue};
            const auto old = activity_trades_.find(trade.id);
            if (old != activity_trades_.end() && !old->second.cancelled) {
                if (state.active_count == 0) throw std::logic_error("activity count underflow");
                --state.active_count;
                state.turnover_usd = checked_sub(state.turnover_usd,
                    checked_mul(magnitude(old->second.quantity),old->second.price));
            }
            if (!trade.cancelled) {
                ++state.active_count;
                state.turnover_usd = checked_add(state.turnover_usd,
                    checked_mul(magnitude(trade.quantity),trade.price));
            }
            activity_trades_[trade.id] = trade;
            ++state.version; state.cause_seq = event.ingress_seq;
        } else throw std::logic_error("unexpected A input");
    }
    void begin_cut(const Cut&) override {
        position_it_ = positions_.begin(); activity_it_ = activities_.begin();
    }
    bool cut_step() override {
        if (position_it_ != positions_.end()) {
            auto shared = std::make_shared<const PositionSnapshot>((position_it_++)->second);
            send(to_b[account_partition(shared->key.account,to_b.size())],message(ExposureInput{shared}));
            send(to_b[position_partition(shared->key.account,shared->key.instrument,to_b.size())],
                 message(ValuationInput{shared}));
            return false;
        }
        if (activity_it_ != activities_.end()) {
            const auto& state = (activity_it_++)->second;
            send(to_c[account_partition(state.key.account,to_c.size())],message(state));
            return false;
        }
        return true;
    }
    std::size_t partition_, partitions_;
    std::map<std::uint64_t,Trade> position_trades_, activity_trades_;
    std::map<PositionKey,PositionSnapshot> positions_;
    std::map<ActivityKey,ActivitySnapshot> activities_;
    decltype(positions_)::iterator position_it_;
    decltype(activities_)::iterator activity_it_;
};

class ExposureValuation final : public BarrierNode {
public:
    ExposureValuation(std::size_t partition, const Options& options)
        : BarrierNode("B."+std::to_string(partition)), partition_(partition), options_(options) {}
    std::vector<Channel*> to_c;
private:
    struct Mark {
        Quote quote;
        std::uint64_t time_ms{};
    };
    void on_message(const Message& payload) override {
        if (const auto* input = std::get_if<ExposureInput>(&payload)) {
            const auto& position = *input->position;
            if (account_partition(position.key.account,options_.partitions) != partition_)
                throw std::logic_error("D2 state ownership violation");
            const auto previous = exposure_contributions_.find(position.key);
            if (previous != exposure_contributions_.end()) {
                if (position.version < previous->second.version)
                    throw std::logic_error("position version regression");
                if (position.version == previous->second.version) {
                    if (position != previous->second) throw std::logic_error("position version conflict");
                    return;
                }
            }
            auto& exposure = exposures_[position.key.account];
            exposure.account = position.key.account;
            const auto currency = position.key.instrument+1;
            if (previous != exposure_contributions_.end()) {
                exposure.amounts[0] = checked_sub(exposure.amounts[0],previous->second.cash_usd);
                exposure.amounts[currency] = checked_sub(exposure.amounts[currency],
                                                        checked_mul(previous->second.quantity,scale));
            }
            exposure.amounts[0] = checked_add(exposure.amounts[0],position.cash_usd);
            exposure.amounts[currency] = checked_add(exposure.amounts[currency],checked_mul(position.quantity,scale));
            exposure.position_versions[position.key.instrument] = position.version;
            ++exposure.version;
            exposure_contributions_[position.key] = position;
        } else if (const auto* input = std::get_if<ValuationInput>(&payload)) {
            const auto& position = *input->position;
            if (position_partition(position.key.account,position.key.instrument,options_.partitions) != partition_)
                throw std::logic_error("D4 state ownership violation");
            const auto old = valuation_positions_.find(position.key);
            if (old != valuation_positions_.end() &&
                (position.version < old->second.version ||
                 (position.version == old->second.version && position != old->second)))
                throw std::logic_error("valuation position version conflict");
            valuation_positions_[position.key] = position;
        } else if (const auto* event = std::get_if<Event>(&payload)) {
            const auto& quote = std::get<Quote>(event->body);
            marks_[quote.instrument] = {quote,event->time_ms};
        } else throw std::logic_error("unexpected B input");
    }
    void begin_cut(const Cut&) override {
        exposure_it_ = exposures_.begin(); valuation_it_ = valuation_positions_.begin();
    }
    bool cut_step() override {
        if (exposure_it_ != exposures_.end()) {
            auto exposure = (exposure_it_++)->second;
            exposure.epoch = cut().epoch;
            send(to_c[account_partition(exposure.account,to_c.size())],message(std::move(exposure)));
            return false;
        }
        if (valuation_it_ != valuation_positions_.end()) {
            const auto& position = (valuation_it_++)->second;
            ValuationSnapshot result;
            result.key = position.key; result.epoch = cut().epoch;
            result.position_version = position.version;
            result.version = ++valuation_versions_[position.key];
            if (position.quantity == 0) result.mtm_usd = position.cash_usd;
            else {
                const auto mark = marks_.find(position.key.instrument);
                if (mark == marks_.end()) result.flags |= MissingPrice;
                else {
                    result.quote_version = mark->second.quote.version;
                    if (expired(cut().time_ms,mark->second.time_ms,options_.max_age_ms)) result.flags |= StalePrice;
                    else result.mtm_usd = checked_add(position.cash_usd,
                        checked_mul(position.quantity,mark->second.quote.price));
                }
            }
            send(to_c[account_partition(result.key.account,to_c.size())],message(std::move(result)));
            return false;
        }
        return true;
    }
    std::size_t partition_;
    const Options& options_;
    std::map<PositionKey,PositionSnapshot> exposure_contributions_, valuation_positions_;
    std::map<Account,ExposureSnapshot> exposures_;
    std::map<Instrument,Mark> marks_;
    std::map<PositionKey,Version> valuation_versions_;
    decltype(exposures_)::iterator exposure_it_;
    decltype(valuation_positions_)::iterator valuation_it_;
};

class AccountAggregate final : public BarrierNode {
public:
    AccountAggregate(std::size_t partition, const Options& options)
        : BarrierNode("C.account."+std::to_string(partition)), partition_(partition), options_(options) {
        for (const auto account : options.accounts)
            if (account_partition(account,options.partitions) == partition_) accounts_.emplace(account,State{});
    }
    std::vector<Channel*> to_groups;
    std::vector<AccountRisk> history;
private:
    struct State {
        std::optional<ExposureSnapshot> exposure;
        std::map<Instrument,ValuationSnapshot> valuations;
        std::map<Venue,ActivitySnapshot> activities;
        std::optional<Limit> limit;
    };
    struct Conversion { Rate rate; std::uint64_t time_ms{}; };
    State& state(Account account) {
        const auto found = accounts_.find(account);
        if (found == accounts_.end()) throw std::logic_error("D5 state ownership violation");
        return found->second;
    }
    void on_message(const Message& payload) override {
        if (const auto* exposure = std::get_if<ExposureSnapshot>(&payload)) {
            if (exposure->epoch != expected_epoch()) throw std::logic_error("exposure epoch mismatch");
            auto& destination = state(exposure->account).exposure;
            if (destination && (exposure->version < destination->version ||
                (exposure->version == destination->version &&
                 (exposure->amounts != destination->amounts ||
                  exposure->position_versions != destination->position_versions))))
                throw std::logic_error("exposure state version conflict");
            destination = *exposure; // Replace contribution; never sum repeated snapshots.
        } else if (const auto* valuation = std::get_if<ValuationSnapshot>(&payload)) {
            if (valuation->epoch != expected_epoch()) throw std::logic_error("valuation epoch mismatch");
            auto& valuations = state(valuation->key.account).valuations;
            const auto previous = valuations.find(valuation->key.instrument);
            if (previous != valuations.end() && valuation->version <= previous->second.version)
                throw std::logic_error("valuation state version regression");
            valuations[valuation->key.instrument] = *valuation;
        } else if (const auto* activity = std::get_if<ActivitySnapshot>(&payload)) {
            auto& activities = state(activity->key.account).activities;
            const auto previous = activities.find(activity->key.venue);
            if (previous != activities.end() &&
                (activity->version < previous->second.version ||
                 (activity->version == previous->second.version && *activity != previous->second)))
                throw std::logic_error("activity version conflict");
            activities[activity->key.venue] = *activity;
        } else if (const auto* event = std::get_if<Event>(&payload)) {
            if (const auto* rate = std::get_if<Rate>(&event->body))
                rates_[rate->currency] = {*rate,event->time_ms};
            else {
                const auto& limit = std::get<Limit>(event->body);
                state(limit.account).limit = limit;
            }
        } else throw std::logic_error("unexpected account aggregate input");
    }
    AccountRisk calculate(Account account, const State& state) const {
        AccountRisk result;
        result.cut = cut(); result.account = account; result.group = group_of(account);
        result.flags = cut().flags;
        result.rate_versions[0] = 1; // USD identity conversion.
        if (state.exposure) {
            result.exposures = state.exposure->amounts;
            result.position_versions = state.exposure->position_versions;
            result.exposure_version = state.exposure->version;
            if (state.exposure->epoch != cut().epoch) result.flags |= MissingDependency;
        }
        Amount mtm = 0;
        bool mtm_known = true;
        for (const auto& [instrument,valuation] : state.valuations) {
            const auto dependency = result.position_versions.find(instrument);
            if (dependency == result.position_versions.end() || dependency->second != valuation.position_version ||
                valuation.epoch != cut().epoch) {
                result.flags |= MissingDependency; mtm_known = false;
            }
            result.quote_versions[instrument] = valuation.quote_version;
            result.flags |= valuation.flags;
            if (valuation.mtm_usd) mtm = checked_add(mtm,*valuation.mtm_usd);
            else mtm_known = false;
        }
        if (result.position_versions.size() != state.valuations.size()) {
            result.flags |= MissingDependency; mtm_known = false;
        }
        if (mtm_known) result.mtm_usd = mtm;
        Amount gross = magnitude(result.exposures[0]);
        bool gross_known = true;
        for (std::uint32_t currency=1;currency<currency_count;++currency) {
            const auto conversion = rates_.find(currency);
            if (conversion != rates_.end()) result.rate_versions[currency] = conversion->second.rate.version;
            if (result.exposures[currency] == 0) continue;
            if (conversion == rates_.end()) { result.flags |= MissingRate; gross_known = false; }
            else if (expired(cut().time_ms,conversion->second.time_ms,options_.max_age_ms)) {
                result.flags |= StaleRate; gross_known = false;
            } else gross = checked_add(gross,convert(magnitude(result.exposures[currency]),conversion->second.rate.price));
        }
        if (gross_known) result.gross_usd = gross;
        for (const auto& [venue,activity] : state.activities) {
            result.activity_versions[venue] = activity.version;
            result.turnover_usd = checked_add(result.turnover_usd,activity.turnover_usd);
            result.active_trades += activity.active_count;
        }
        if (!state.limit) result.flags |= MissingLimit;
        else {
            result.limit_version = state.limit->version;
            if (result.gross_usd && *result.gross_usd > state.limit->gross_usd) result.flags |= GrossBreach;
            if (result.turnover_usd > state.limit->turnover_usd) result.flags |= TurnoverBreach;
        }
        return result;
    }
    void begin_cut(const Cut&) override { account_it_ = accounts_.begin(); }
    bool cut_step() override {
        if (account_it_ == accounts_.end()) return true;
        const auto& [account,value] = *account_it_++;
        auto result = calculate(account,value);
        send(to_groups[result.group % to_groups.size()],message(result));
        history.push_back(std::move(result));
        return false;
    }
    std::size_t partition_;
    const Options& options_;
    std::map<Account,State> accounts_;
    std::map<std::uint32_t,Conversion> rates_;
    decltype(accounts_)::iterator account_it_;
};

class GroupAggregate final : public BarrierNode {
public:
    GroupAggregate(std::size_t partition, const Options& options)
        : BarrierNode("C.group."+std::to_string(partition)) {
        for (const auto account : options.accounts) {
            const auto group = group_of(account);
            if (group % options.partitions == partition) groups_[group].emplace(account,AccountRisk{});
        }
    }
    std::vector<GroupRisk> history;
private:
    void on_message(const Message& payload) override {
        const auto& account = std::get<AccountRisk>(payload);
        const auto group = groups_.find(account.group);
        if (group == groups_.end() || !group->second.contains(account.account))
            throw std::logic_error("D6 state ownership violation");
        if (account.cut.epoch != expected_epoch()) throw std::logic_error("account epoch mismatch");
        group->second[account.account] = account;
    }
    void begin_cut(const Cut&) override { group_it_ = groups_.begin(); }
    bool cut_step() override {
        if (group_it_ == groups_.end()) return true;
        const auto& [group,accounts] = *group_it_++;
        GroupRisk result;
        result.cut = cut(); result.group = group; result.members = accounts.size(); result.flags = cut().flags;
        Amount gross = 0, mtm = 0;
        bool gross_known = true, mtm_known = true;
        for (const auto& [account,value] : accounts) {
            (void)account;
            if (value.cut != cut()) result.flags |= MissingDependency;
            result.flags |= value.flags;
            for (std::size_t currency=0;currency<currency_count;++currency)
                result.exposures[currency] = checked_add(result.exposures[currency],value.exposures[currency]);
            if (value.gross_usd) gross = checked_add(gross,*value.gross_usd); else gross_known = false;
            if (value.mtm_usd) mtm = checked_add(mtm,*value.mtm_usd); else mtm_known = false;
        }
        if (gross_known) result.gross_usd = gross;
        if (mtm_known) result.mtm_usd = mtm;
        history.push_back(std::move(result));
        return false;
    }
    std::map<std::uint32_t,std::map<Account,AccountRisk>> groups_;
    decltype(groups_)::iterator group_it_;
};

// Each connect() creates one producer-to-consumer edge, hence SPSC even when
// both endpoints share a physical thread. No queue ever has multiple writers.
class Graph {
public:
    Graph(const Sources* sources, const Journal* replay, const Options& options) : options_(options) {
        validate_options(options);
        input_ = own<Input>(options,replay);
        if (sources) {
            for (std::size_t i=0;i<source_count;++i) {
                auto* channel = make_channel();
                input_->sources[i] = channel;
                own<Feeder>(static_cast<Source>(i),(*sources)[i],channel);
            }
        }
        const auto count = options.partitions;
        for (std::size_t i=0;i<count;++i) {
            a_.push_back(own<PositionActivity>(i,count));
            b_.push_back(own<ExposureValuation>(i,options));
            c_.push_back(own<AccountAggregate>(i,options));
            groups_.push_back(own<GroupAggregate>(i,options));
        }
        for (std::size_t i=0;i<count;++i) {
            input_->to_a.push_back(connect(input_,a_[i]));
            input_->to_b.push_back(connect(input_,b_[i]));
            input_->to_c.push_back(connect(input_,c_[i]));
        }
        for (auto* producer : a_) for (std::size_t i=0;i<count;++i) {
            producer->to_b.push_back(connect(producer,b_[i]));
            producer->to_c.push_back(connect(producer,c_[i]));
        }
        for (auto* producer : b_) for (auto* consumer : c_)
            producer->to_c.push_back(connect(producer,consumer));
        for (auto* producer : c_) for (auto* consumer : groups_)
            producer->to_groups.push_back(connect(producer,consumer));
    }
    Report run() {
        const auto start = std::chrono::steady_clock::now();
        const std::size_t base_threads = options_.layout == "single" ? 1 : options_.layout == "dual" ? 2 : 4;
        std::size_t thread_count = base_threads;
        for (const auto& [name,executor] : options_.executor_overrides) {
            (void)name;
            thread_count = std::max(thread_count,executor+1);
        }
        if (options_.executors) thread_count = options_.executors;
        std::vector<std::vector<Node*>> placement(thread_count);
        std::set<std::string> used_overrides;
        for (const auto& node : nodes_) {
            const auto& name = node->name();
            std::size_t executor = 0;
            if (base_threads == 2) executor = (name.starts_with("B.") || name.starts_with("C.")) ? 1 : 0;
            else if (base_threads == 4) {
                if (name.starts_with("A.")) executor = 1;
                else if (name.starts_with("B.")) executor = 2;
                else if (name.starts_with("C.")) executor = 3;
            }
            std::size_t longest_match = 0;
            for (const auto& [pattern,target] : options_.executor_overrides) {
                if (pattern == name || (pattern.ends_with('.') && name.starts_with(pattern))) {
                    used_overrides.insert(pattern);
                    if (pattern.size() > longest_match) {
                        longest_match = pattern.size(); executor = target;
                    }
                }
            }
            if (executor >= thread_count) throw std::invalid_argument("executor placement outside configured range");
            placement[executor].push_back(node.get());
        }
        if (used_overrides.size() != options_.executor_overrides.size())
            throw std::invalid_argument("executor override did not match a Node");
        execute(placement,options_);
        Report report;
        report.journal = std::move(input_->journal);
        report.metrics = input_->metrics;
        for (auto* node : c_) for (auto& value : node->history) report.accounts.push_back(std::move(value));
        for (auto* node : groups_) for (auto& value : node->history) report.groups.push_back(std::move(value));
        std::sort(report.accounts.begin(),report.accounts.end(),[](const auto& l,const auto& r) {
            return std::tie(l.cut.epoch,l.account) < std::tie(r.cut.epoch,r.account);
        });
        std::sort(report.groups.begin(),report.groups.end(),[](const auto& l,const auto& r) {
            return std::tie(l.cut.epoch,l.group) < std::tie(r.cut.epoch,r.group);
        });
        for (const auto& queue : channels_) {
            report.metrics.queue_full += queue->full_count;
            report.metrics.messages_sent += queue->sent_count;
            report.metrics.queue_high_water = std::max(report.metrics.queue_high_water,queue->high_water);
        }
        report.metrics.elapsed_us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now()-start).count());
        return report;
    }
private:
    template<class T,class... Args> T* own(Args&&... args) {
        auto node = std::make_unique<T>(std::forward<Args>(args)...);
        auto* pointer = node.get(); nodes_.push_back(std::move(node)); return pointer;
    }
    Channel* make_channel() {
        channels_.push_back(std::make_unique<Channel>(options_.queue_capacity));
        return channels_.back().get();
    }
    template<class Producer> Channel* connect(Producer* producer, BarrierNode* consumer) {
        auto* queue = make_channel(); producer->add_output(queue); consumer->add_input(queue); return queue;
    }
    const Options& options_;
    std::vector<std::unique_ptr<Channel>> channels_;
    std::vector<std::unique_ptr<Node>> nodes_;
    Input* input_{};
    std::vector<PositionActivity*> a_;
    std::vector<ExposureValuation*> b_;
    std::vector<AccountAggregate*> c_;
    std::vector<GroupAggregate*> groups_;
};

} // namespace

Report run_live(const Sources& sources, const Options& options) {
    return Graph(&sources,nullptr,options).run();
}
Report run_replay(const Journal& journal, const Options& options) {
    return Graph(nullptr,&journal,options).run();
}

} // namespace risk

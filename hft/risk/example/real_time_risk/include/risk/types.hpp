#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace risk {

using Amount = std::int64_t; // micro currency units; quantity is whole base units.
using Version = std::uint64_t;
using Account = std::uint32_t;
using Instrument = std::uint32_t; // 0 = EURUSD, 1 = GBPUSD.
using Venue = std::uint32_t;
constexpr Amount scale = 1'000'000;
constexpr std::size_t source_count = 5;
constexpr std::size_t currency_count = 3; // USD, EUR, GBP.
enum class Source : std::uint32_t { TradeA, TradeB, Market, Rates, Config };

Amount checked_add(Amount a, Amount b);
Amount checked_sub(Amount a, Amount b);
Amount checked_mul(Amount a, Amount b);
Amount convert(Amount micro_currency, Amount micro_usd_per_unit);
Amount magnitude(Amount value);
std::string money(Amount value);
std::size_t account_partition(Account account, std::size_t count);
std::size_t position_partition(Account account, Instrument instrument, std::size_t count);
std::size_t activity_partition(Account account, Venue venue, std::size_t count);
std::uint32_t group_of(Account account);

struct PositionKey {
    Account account{};
    Instrument instrument{};
    auto operator<=>(const PositionKey&) const = default;
};
struct ActivityKey {
    Account account{};
    Venue venue{};
    auto operator<=>(const ActivityKey&) const = default;
};
struct Trade {
    std::uint64_t id{};
    Version revision{};
    Source authority{Source::TradeA};
    Account account{};
    Instrument instrument{};
    Venue venue{};
    Amount quantity{};
    Amount price{};
    bool cancelled{};
    bool operator==(const Trade&) const = default;
};
struct Quote {
    Instrument instrument{};
    Version version{};
    Amount price{};
    bool operator==(const Quote&) const = default;
};
struct Rate {
    std::uint32_t currency{};
    Version version{};
    Amount price{};
    bool operator==(const Rate&) const = default;
};
struct Limit {
    Account account{};
    Version version{};
    Amount gross_usd{};
    Amount turnover_usd{};
    bool operator==(const Limit&) const = default;
};
struct Tick { bool operator==(const Tick&) const = default; };
using EventBody = std::variant<Trade, Quote, Rate, Limit, Tick>;
struct Event {
    Source source{};
    Version source_epoch{1};
    Version source_seq{};
    std::uint64_t time_ms{}; // Logical input time, replayed; never wall clock.
    Version ingress_seq{};
    EventBody body;
    bool operator==(const Event&) const = default;
};
struct SourceProgress {
    Version epoch{1};
    Version seq{};
    bool operator==(const SourceProgress&) const = default;
};

enum Flag : std::uint32_t {
    SourceIncomplete = 1U << 0,
    InputConflict = 1U << 1,
    MissingPrice = 1U << 2,
    StalePrice = 1U << 3,
    MissingRate = 1U << 4,
    StaleRate = 1U << 5,
    MissingLimit = 1U << 6,
    MissingDependency = 1U << 7,
    GrossBreach = 1U << 16,
    TurnoverBreach = 1U << 17,
};
constexpr std::uint32_t quality_mask = 0xFFFFU;
std::string decision(std::uint32_t flags);
std::string flags_text(std::uint32_t flags);

struct Cut {
    Version epoch{};
    Version through{};
    std::uint64_t time_ms{};
    bool final{};
    std::uint32_t flags{};
    std::array<SourceProgress, source_count> sources{};
    bool operator==(const Cut&) const = default;
};

struct PositionSnapshot {
    PositionKey key;
    Version version{};
    Version cause_seq{};
    Amount quantity{};
    Amount cash_usd{};
    bool operator==(const PositionSnapshot&) const = default;
};
struct ActivitySnapshot {
    ActivityKey key;
    Version version{};
    Version cause_seq{};
    std::uint64_t active_count{};
    Amount turnover_usd{};
    bool operator==(const ActivitySnapshot&) const = default;
};
struct ExposureSnapshot {
    Account account{};
    Version version{};
    Version epoch{};
    std::array<Amount, currency_count> amounts{};
    std::map<Instrument, Version> position_versions;
    bool operator==(const ExposureSnapshot&) const = default;
};
struct ValuationSnapshot {
    PositionKey key;
    Version version{};
    Version epoch{};
    Version position_version{};
    Version quote_version{};
    std::optional<Amount> mtm_usd;
    std::uint32_t flags{};
    bool operator==(const ValuationSnapshot&) const = default;
};
struct AccountRisk {
    Cut cut;
    Account account{};
    std::uint32_t group{};
    std::array<Amount, currency_count> exposures{};
    std::optional<Amount> gross_usd;
    std::optional<Amount> mtm_usd;
    Amount turnover_usd{};
    std::uint64_t active_trades{};
    Version exposure_version{};
    std::map<Instrument, Version> position_versions;
    std::map<Instrument, Version> quote_versions;
    std::map<Venue, Version> activity_versions;
    std::array<Version, currency_count> rate_versions{};
    Version limit_version{};
    std::uint32_t flags{};
    bool operator==(const AccountRisk&) const = default;
};
struct GroupRisk {
    Cut cut;
    std::uint32_t group{};
    std::size_t members{};
    std::array<Amount, currency_count> exposures{};
    std::optional<Amount> gross_usd;
    std::optional<Amount> mtm_usd;
    std::uint32_t flags{};
    bool operator==(const GroupRisk&) const = default;
};

// Different dimension routes share the same immutable payload and lifetime.
struct PositionInput { std::shared_ptr<const Event> event; };
struct ActivityInput { std::shared_ptr<const Event> event; };
struct ExposureInput { std::shared_ptr<const PositionSnapshot> position; };
struct ValuationInput { std::shared_ptr<const PositionSnapshot> position; };
struct SourceEnd {};
using Message = std::variant<Event, SourceEnd, PositionInput, ActivityInput,
    ExposureInput, ValuationInput, ActivitySnapshot, ExposureSnapshot,
    ValuationSnapshot, AccountRisk, Cut>;
using JournalEntry = std::variant<Event, Cut>;
using Journal = std::vector<JournalEntry>;
using Sources = std::array<std::vector<Event>, source_count>;

struct Options {
    std::string layout{"split"}; // single=1, dual=2, split=4 executors.
    std::size_t executors{}; // 0 = derive from layout and overrides.
    // Exact Node name, or prefix ending in '.', e.g. A. or C.account.
    std::map<std::string,std::size_t> executor_overrides;
    std::size_t partitions{2};
    std::size_t queue_capacity{8};
    std::size_t budget{8};
    std::size_t epoch_events{8};
    std::size_t reorder_capacity{1024};
    std::uint64_t max_age_ms{100};
    std::uint64_t timeout_ms{10'000};
    std::size_t slow_b_every{1}; // Test hook: schedule B every N executor rounds.
    std::vector<Account> accounts{1, 2, 3, 4};
};
struct Metrics {
    std::uint64_t source_duplicates{};
    std::uint64_t out_of_order{};
    std::uint64_t business_duplicates{};
    std::uint64_t stale_business_versions{};
    std::uint64_t conflicts{};
    std::uint64_t queue_full{};
    std::uint64_t messages_sent{};
    std::size_t queue_high_water{};
    std::uint64_t elapsed_us{};
};
struct Report {
    Journal journal;
    std::vector<AccountRisk> accounts;
    std::vector<GroupRisk> groups;
    Metrics metrics;
};

Sources make_scenario(const std::string& name = "normal");
void write_journal(std::ostream& out, const Journal& journal);
Journal read_journal(std::istream& in);
std::string business_json(const Report& report);
std::string report_json(const Report& report);

} // namespace risk

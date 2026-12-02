#include "risk/types.hpp"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace risk {
namespace {
// GCC/Clang extension used only for checked fixed-point arithmetic.
Amount narrow(__int128_t value) {
    if (value > std::numeric_limits<Amount>::max() ||
        value < std::numeric_limits<Amount>::min())
        throw std::overflow_error("fixed-point amount overflow");
    return static_cast<Amount>(value);
}
}
Amount checked_add(Amount a, Amount b) { return narrow(__int128_t(a) + b); }
Amount checked_sub(Amount a, Amount b) { return narrow(__int128_t(a) - b); }
Amount checked_mul(Amount a, Amount b) { return narrow(__int128_t(a) * b); }
Amount magnitude(Amount value) { return value < 0 ? narrow(-__int128_t(value)) : value; }
Amount convert(Amount amount, Amount rate) {
    auto product = __int128_t(amount) * rate;
    // Round half away from zero, independently of floating-point environment.
    product += product >= 0 ? scale / 2 : -scale / 2;
    return narrow(product / scale);
}
std::string money(Amount value) {
    const auto absolute = value < 0 ? -__int128_t(value) : __int128_t(value);
    std::ostringstream out;
    if (value < 0) out << '-';
    out << static_cast<std::uint64_t>(absolute / scale) << '.' << std::setw(6)
        << std::setfill('0') << static_cast<std::uint64_t>(absolute % scale);
    return out.str();
}
std::size_t account_partition(Account a, std::size_t n) { return a % n; }
std::size_t position_partition(Account a, Instrument i, std::size_t n) {
    return (std::uint64_t(a) * 131U + std::uint64_t(i) * 17U) % n;
}
std::size_t activity_partition(Account a, Venue v, std::size_t n) {
    return (std::uint64_t(a) * 67U + std::uint64_t(v) * 19U + 1U) % n;
}
std::uint32_t group_of(Account account) { return 1U + (account - 1U) / 2U; }
std::string decision(std::uint32_t flags) {
    if (flags & quality_mask) return "UNKNOWN";
    if (flags & (GrossBreach | TurnoverBreach)) return "BREACH";
    return "OK";
}
std::string flags_text(std::uint32_t flags) {
    const std::pair<Flag, const char*> names[] = {
        {SourceIncomplete,"SOURCE_INCOMPLETE"}, {InputConflict,"INPUT_CONFLICT"},
        {MissingPrice,"MISSING_PRICE"}, {StalePrice,"STALE_PRICE"},
        {MissingRate,"MISSING_RATE"}, {StaleRate,"STALE_RATE"},
        {MissingLimit,"MISSING_LIMIT"}, {MissingDependency,"MISSING_DEPENDENCY"},
        {GrossBreach,"GROSS_BREACH"}, {TurnoverBreach,"TURNOVER_BREACH"}};
    std::string result;
    for (const auto& [flag, name] : names) if (flags & flag) {
        if (!result.empty()) result += '|';
        result += name;
    }
    return result.empty() ? "NONE" : result;
}

Sources make_scenario(const std::string& name) {
    Sources sources;
    for (auto& source : sources) source.reserve(16);
    auto add = [&](Source source, Version seq, std::uint64_t time, EventBody body) {
        auto& event = sources[static_cast<std::size_t>(source)].emplace_back();
        event.source = source;
        event.source_seq = seq;
        event.time_ms = time;
        event.body = std::move(body);
    };
    const Trade t1{1001,1,Source::TradeA,1,0,0,1'000'000,1'080'000,false};
    auto t1_corrected = t1; t1_corrected.revision = 2;
    t1_corrected.quantity = 1'200'000; t1_corrected.price = 1'079'000;
    const Trade t2{1002,1,Source::TradeA,2,1,1,-200'000,1'250'000,false};
    auto t2_cancelled = t2; t2_cancelled.revision = 2; t2_cancelled.cancelled = true;
    add(Source::TradeA,1,10,t1);
    add(Source::TradeA,3,30,t1_corrected); // Transport reordering, healed by seq=2.
    add(Source::TradeA,2,20,t2);
    add(Source::TradeA,2,20,t2); // Transport duplicate.
    add(Source::TradeA,4,40,t1_corrected); // Same business revision, new transport seq.
    add(Source::TradeA,5,50,t2_cancelled);
    add(Source::TradeA,6,60,t1); // Stale business revision.
    add(Source::TradeB,1,12,Trade{2001,1,Source::TradeB,1,0,1,-300'000,1'082'000,false});
    add(Source::TradeB,2,15,t1); // Backup delivery of A's canonical business event.
    add(Source::TradeB,3,25,Trade{2002,1,Source::TradeB,3,1,0,500'000,1'240'000,false});
    add(Source::TradeB,4,45,Trade{2002,2,Source::TradeB,3,1,0,400'000,1'241'000,false});
    add(Source::Market,1,5,Quote{0,1,1'081'000});
    add(Source::Market,2,6,Quote{1,1,1'251'000});
    add(Source::Market,3,35,Quote{0,2,1'083'000});
    add(Source::Market,4,55,Quote{1,2,1'252'000});
    add(Source::Rates,1,5,Rate{1,1,1'081'000});
    add(Source::Rates,2,6,Rate{2,1,1'251'000});
    add(Source::Rates,3,35,Rate{1,2,1'083'000});
    add(Source::Rates,4,55,Rate{2,2,1'252'000});
    for (Account a = 1; a <= 4; ++a)
        add(Source::Config,a,1,Limit{a,1, a == 3 ? 1'000'000 * scale : 4'000'000 * scale,
                                   10'000'000 * scale});
    add(Source::Config,5,65,Limit{1,2,1'000'000 * scale,10'000'000 * scale});
    add(Source::Config,6,70,Tick{});
    if (name == "gap") {
        auto& events = sources[0];
        std::erase_if(events, [](const Event& e) { return e.source_seq == 2; });
    } else if (name == "conflict") {
        auto conflicting = t1_corrected; conflicting.quantity = 1'300'000;
        add(Source::TradeB,5,75,conflicting);
    } else if (name == "stale") {
        add(Source::Config,7,10'000,Tick{});
    } else if (name == "missing") {
        for (auto index : {2U,3U}) {
            auto& events = sources[index];
            std::erase_if(events, [](const Event& e) {
                if (const auto* q = std::get_if<Quote>(&e.body)) return q->instrument == 1;
                return std::get<Rate>(e.body).currency == 2;
            });
            Version seq = 0;
            for (auto& event : events) event.source_seq = ++seq;
        }
    } else if (name != "normal") {
        throw std::invalid_argument("unknown scenario: " + name);
    }
    return sources;
}

namespace {
void amount_json(std::ostream& out, const std::optional<Amount>& value) {
    if (value) out << *value; else out << "null";
}
void cut_json(std::ostream& out, const Cut& cut) {
    out << "\"epoch\":" << cut.epoch << ",\"through\":" << cut.through
        << ",\"time_ms\":" << cut.time_ms << ",\"final\":" << (cut.final ? "true" : "false")
        << ",\"source_progress\":[";
    bool first = true;
    for (const auto& source : cut.sources) {
        if (!first) out << ',';
        first = false;
        out << '[' << source.epoch << ',' << source.seq << ']';
    }
    out << ']';
}
template<class Map> void versions_json(std::ostream& out, const Map& versions) {
    out << '{';
    bool first = true;
    for (const auto& [key, value] : versions) {
        if (!first) out << ',';
        first = false;
        out << '"' << key << "\":" << value;
    }
    out << '}';
}
void exposures_json(std::ostream& out, const std::array<Amount, currency_count>& amounts) {
    out << '[' << amounts[0] << ',' << amounts[1] << ',' << amounts[2] << ']';
}
}

std::string business_json(const Report& report) {
    std::ostringstream out;
    out << "{\"units\":\"micro currency; USD,EUR,GBP\",\"accounts\":[";
    bool first = true;
    for (const auto& a : report.accounts) {
        if (!first) out << ',';
        first = false;
        out << '{'; cut_json(out,a.cut);
        out << ",\"account\":" << a.account << ",\"group\":" << a.group << ",\"exposures\":";
        exposures_json(out,a.exposures);
        out << ",\"gross_usd_micro\":"; amount_json(out,a.gross_usd);
        out << ",\"mtm_usd_micro\":"; amount_json(out,a.mtm_usd);
        out << ",\"turnover_usd_micro\":" << a.turnover_usd
            << ",\"active_trades\":" << a.active_trades
            << ",\"exposure_version\":" << a.exposure_version << ",\"position_versions\":";
        versions_json(out,a.position_versions);
        out << ",\"quote_versions\":"; versions_json(out,a.quote_versions);
        out << ",\"activity_versions\":"; versions_json(out,a.activity_versions);
        out << ",\"rate_versions\":[" << a.rate_versions[0] << ',' << a.rate_versions[1]
            << ',' << a.rate_versions[2] << "],\"limit_version\":" << a.limit_version
            << ",\"flags\":" << a.flags << ",\"decision\":\"" << decision(a.flags) << "\"}";
    }
    out << "],\"groups\":[";
    first = true;
    for (const auto& g : report.groups) {
        if (!first) out << ',';
        first = false;
        out << '{'; cut_json(out,g.cut);
        out << ",\"group\":" << g.group << ",\"members\":" << g.members << ",\"exposures\":";
        exposures_json(out,g.exposures);
        out << ",\"gross_usd_micro\":"; amount_json(out,g.gross_usd);
        out << ",\"mtm_usd_micro\":"; amount_json(out,g.mtm_usd);
        out << ",\"flags\":" << g.flags << ",\"decision\":\"" << decision(g.flags) << "\"}";
    }
    out << "]}";
    return out.str();
}
std::string report_json(const Report& report) {
    const auto& m = report.metrics;
    std::ostringstream out;
    out << "{\"business\":" << business_json(report) << ",\"metrics\":{"
        << "\"source_duplicates\":" << m.source_duplicates
        << ",\"out_of_order\":" << m.out_of_order
        << ",\"business_duplicates\":" << m.business_duplicates
        << ",\"stale_business_versions\":" << m.stale_business_versions
        << ",\"conflicts\":" << m.conflicts << ",\"queue_full\":" << m.queue_full
        << ",\"messages_sent\":" << m.messages_sent << ",\"queue_high_water\":" << m.queue_high_water
        << ",\"elapsed_us\":" << m.elapsed_us << "}}\n";
    return out.str();
}

} // namespace risk

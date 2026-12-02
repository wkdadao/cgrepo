#include "risk/types.hpp"

#include <istream>
#include <ostream>
#include <sstream>
#include <stdexcept>

namespace risk {
void write_journal(std::ostream& out, const Journal& journal) {
    out << "RISK_JOURNAL 1\n";
    for (const auto& entry : journal) {
        if (const auto* event = std::get_if<Event>(&entry)) {
            out << "E " << event->ingress_seq << ' ' << static_cast<unsigned>(event->source)
                << ' ' << event->source_epoch << ' ' << event->source_seq << ' ' << event->time_ms;
            std::visit([&](const auto& body) {
                using T = std::decay_t<decltype(body)>;
                if constexpr (std::is_same_v<T,Trade>)
                    out << " TRADE " << body.id << ' ' << body.revision << ' '
                        << static_cast<unsigned>(body.authority) << ' ' << body.account << ' '
                        << body.instrument << ' ' << body.venue << ' ' << body.quantity << ' '
                        << body.price << ' ' << body.cancelled;
                else if constexpr (std::is_same_v<T,Quote>)
                    out << " QUOTE " << body.instrument << ' ' << body.version << ' ' << body.price;
                else if constexpr (std::is_same_v<T,Rate>)
                    out << " RATE " << body.currency << ' ' << body.version << ' ' << body.price;
                else if constexpr (std::is_same_v<T,Limit>)
                    out << " LIMIT " << body.account << ' ' << body.version << ' '
                        << body.gross_usd << ' ' << body.turnover_usd;
                else out << " TICK";
            }, event->body);
        } else {
            const auto& cut = std::get<Cut>(entry);
            out << "C " << cut.epoch << ' ' << cut.through << ' ' << cut.time_ms << ' '
                << cut.final << ' ' << cut.flags;
            for (const auto& source : cut.sources) out << ' ' << source.epoch << ' ' << source.seq;
        }
        out << '\n';
    }
    if (!out) throw std::runtime_error("failed to write journal");
}

Journal read_journal(std::istream& in) {
    std::string line;
    if (!std::getline(in,line) || line != "RISK_JOURNAL 1")
        throw std::runtime_error("unsupported journal header");
    Journal journal;
    std::size_t line_number = 1;
    bool final = false;
    while (std::getline(in,line)) {
        ++line_number;
        if (line.empty()) continue;
        if (final) throw std::runtime_error("data after final cut");
        std::istringstream row(line);
        char kind{};
        row >> kind;
        if (kind == 'E') {
            Event event;
            unsigned source{};
            std::string type;
            row >> event.ingress_seq >> source >> event.source_epoch >> event.source_seq
                >> event.time_ms >> type;
            if (source >= source_count) throw std::runtime_error("invalid journal source");
            event.source = static_cast<Source>(source);
            if (type == "TRADE") {
                Trade body; unsigned authority{};
                row >> body.id >> body.revision >> authority >> body.account >> body.instrument
                    >> body.venue >> body.quantity >> body.price >> body.cancelled;
                if (authority > 1) throw std::runtime_error("invalid trade authority");
                body.authority = static_cast<Source>(authority); event.body = body;
            } else if (type == "QUOTE") {
                Quote body; row >> body.instrument >> body.version >> body.price; event.body = body;
            } else if (type == "RATE") {
                Rate body; row >> body.currency >> body.version >> body.price; event.body = body;
            } else if (type == "LIMIT") {
                Limit body; row >> body.account >> body.version >> body.gross_usd >> body.turnover_usd;
                event.body = body;
            } else if (type == "TICK") event.body = Tick{};
            else throw std::runtime_error("invalid journal event type");
            journal.emplace_back(std::move(event));
        } else if (kind == 'C') {
            Cut cut;
            row >> cut.epoch >> cut.through >> cut.time_ms >> cut.final >> cut.flags;
            for (auto& source : cut.sources) row >> source.epoch >> source.seq;
            final = cut.final;
            journal.emplace_back(cut);
        } else throw std::runtime_error("invalid journal row type");
        if (!row) throw std::runtime_error("malformed journal line " + std::to_string(line_number));
        std::string extra;
        if (row >> extra) throw std::runtime_error("extra fields on journal line " + std::to_string(line_number));
    }
    if (in.bad()) throw std::runtime_error("journal read failure");
    if (!final) throw std::runtime_error("incomplete journal: final cut missing");
    return journal;
}
} // namespace risk

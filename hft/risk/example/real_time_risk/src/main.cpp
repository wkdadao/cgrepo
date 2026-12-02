#include "risk/engine.hpp"

#include <charconv>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
std::uint64_t number(std::string_view text) {
    std::uint64_t value{};
    const auto [end,error] = std::from_chars(text.data(),text.data()+text.size(),value);
    if (error != std::errc{} || end != text.data()+text.size())
        throw std::invalid_argument("invalid nonnegative integer: " + std::string(text));
    return value;
}
void usage() {
    std::cout << "Real-time FX risk C++20 example\n"
        "  --layout single|dual|split   Executor placement (1/2/4 threads)\n"
        "  --partitions N               Logical partitions per pipeline\n"
        "  --executors N                Explicit executor count (otherwise derived)\n"
        "  --place NAME=EXECUTOR        Exact Node or prefix ending '.', repeatable\n"
        "  --capacity N                 Capacity of every SPSC edge\n"
        "  --budget N                   Bounded operations per async_run\n"
        "  --epoch-size N               Admitted source events per cut\n"
        "  --max-age-ms N               Maximum quote/rate age at logical cut time\n"
        "  --scenario normal|gap|conflict|stale|missing\n"
        "  --record PATH                Write admitted events and explicit cuts\n"
        "  --replay PATH                Replay a recorded journal\n"
        "  --json PATH                  Write all epochs and version provenance\n"
        "  --verify-layouts             Replay same journal using all layouts\n";
}
}

int main(int argc, char** argv) {
    try {
        risk::Options options;
        std::string scenario = "normal", record_path, replay_path, json_path;
        bool verify = false;
        for (int i=1;i<argc;++i) {
            const std::string_view arg = argv[i];
            if (arg == "--help") { usage(); return 0; }
            if (arg == "--verify-layouts") { verify = true; continue; }
            if (i+1 == argc) throw std::invalid_argument("missing value for " + std::string(arg));
            const std::string value = argv[++i];
            if (arg == "--layout") options.layout = value;
            else if (arg == "--partitions") options.partitions = number(value);
            else if (arg == "--executors") options.executors = number(value);
            else if (arg == "--place") {
                const auto equal = value.find('=');
                if (equal == std::string::npos || equal == 0)
                    throw std::invalid_argument("placement must be NAME=EXECUTOR");
                options.executor_overrides[value.substr(0,equal)] = number(std::string_view(value).substr(equal+1));
            }
            else if (arg == "--capacity") options.queue_capacity = number(value);
            else if (arg == "--budget") options.budget = number(value);
            else if (arg == "--epoch-size") options.epoch_events = number(value);
            else if (arg == "--max-age-ms") options.max_age_ms = number(value);
            else if (arg == "--scenario") scenario = value;
            else if (arg == "--record") record_path = value;
            else if (arg == "--replay") replay_path = value;
            else if (arg == "--json") json_path = value;
            else throw std::invalid_argument("unknown option: " + std::string(arg));
        }
        risk::Report report;
        if (replay_path.empty()) report = risk::run_live(risk::make_scenario(scenario),options);
        else {
            std::ifstream file(replay_path);
            if (!file) throw std::runtime_error("cannot open replay file");
            report = risk::run_replay(risk::read_journal(file),options);
        }
        if (verify) {
            for (const auto* layout : {"single","dual","split"}) {
                auto replay_options = options;
                replay_options.layout = layout;
                replay_options.executors = 0;
                replay_options.executor_overrides.clear();
                const auto replay = risk::run_replay(report.journal,replay_options);
                if (replay.accounts != report.accounts || replay.groups != report.groups)
                    throw std::runtime_error(std::string("layout result mismatch: ")+layout);
            }
            std::cout << "Replay comparison: single / dual / split MATCH\n";
        }
        if (!record_path.empty()) {
            std::ofstream file(record_path);
            if (!file) throw std::runtime_error("cannot open record file");
            risk::write_journal(file,report.journal);
        }
        if (!json_path.empty()) {
            std::ofstream file(json_path);
            file << risk::report_json(report);
            if (!file) throw std::runtime_error("cannot write JSON output");
        }
        std::cout << "layout=" << options.layout << " partitions=" << options.partitions
            << " capacity=" << options.queue_capacity << " budget=" << options.budget << '\n';
        for (const auto& value : report.accounts) if (value.cut.final) {
            std::cout << "account=" << value.account << " epoch=" << value.cut.epoch
                << " through=" << value.cut.through << " grossUSD="
                << (value.gross_usd ? risk::money(*value.gross_usd) : "null")
                << " mtmUSD=" << (value.mtm_usd ? risk::money(*value.mtm_usd) : "null")
                << " activeTrades=" << value.active_trades << " decision=" << risk::decision(value.flags)
                << " flags=" << risk::flags_text(value.flags) << '\n';
        }
        for (const auto& value : report.groups) if (value.cut.final)
            std::cout << "group=" << value.group << " members=" << value.members
                << " sumAccountGrossUSD=" << (value.gross_usd ? risk::money(*value.gross_usd) : "null")
                << " mtmUSD=" << (value.mtm_usd ? risk::money(*value.mtm_usd) : "null") << '\n';
        const auto& m = report.metrics;
        std::cout << "elapsed_us=" << m.elapsed_us << " messages=" << m.messages_sent
            << " queue_full=" << m.queue_full << " queue_high_water=" << m.queue_high_water
            << " source_duplicates=" << m.source_duplicates << " out_of_order=" << m.out_of_order
            << " business_duplicates=" << m.business_duplicates
            << " stale_business_versions=" << m.stale_business_versions << " conflicts=" << m.conflicts << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}

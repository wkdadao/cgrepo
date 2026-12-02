#include "risk/engine.hpp"
#include "risk/queue.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace {
void require(bool condition, const std::string& reason) {
    if (!condition) throw std::runtime_error(reason);
}
template<class F> void must_throw(F&& action) {
    bool threw = false;
    try { action(); } catch (const std::exception&) { threw = true; }
    require(threw,"expected an exception");
}
const risk::AccountRisk& final_account(const risk::Report& report, risk::Account account) {
    for (const auto& value : report.accounts) if (value.cut.final && value.account == account) return value;
    throw std::runtime_error("final account missing");
}
void same_business(const risk::Report& left, const risk::Report& right) {
    require(left.accounts == right.accounts,"account snapshots or provenance differ");
    require(left.groups == right.groups,"group snapshots differ");
    require(risk::business_json(left) == risk::business_json(right),"canonical business JSON differs");
}
}

int main() {
    using namespace risk;
    std::size_t passed = 0;
    auto test = [&](const char* name, const std::function<void()>& action) {
        try { action(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& error) {
            std::cerr << "FAIL " << name << ": " << error.what() << '\n'; throw;
        }
    };
    try {
        test("fixed-point rounding, negative values, overflow",[] {
            require(convert(1,500'000)==1 && convert(-1,500'000)==-1,"rounding rule");
            require(money(-1)=="-0.000001","negative formatting");
            must_throw([] { (void)checked_add(std::numeric_limits<Amount>::max(),1); });
            must_throw([] { (void)magnitude(std::numeric_limits<Amount>::min()); });
        });
        test("capacity-one FIFO and failed push retains payload",[] {
            Channel channel(1);
            const auto one = message(Event{Source::Config,1,1,1,0,Tick{}});
            const auto two = message(Event{Source::Config,1,2,2,0,Tick{}});
            require(channel.try_push(one),"initial push failed");
            require(!channel.try_push(two),"full queue accepted an item");
            require(two && std::get<Event>(*two).source_seq==2,"failed push consumed payload");
            MessagePtr out;
            require(channel.try_pop(out) && out==one,"FIFO first payload");
            require(channel.try_push(two),"retry failed");
            require(channel.try_pop(out) && out==two && !channel.try_pop(out),"FIFO second payload");
        });
        test("SPSC concurrent publication and visibility",[] {
            Channel channel(3);
            constexpr Version count = 30'000;
            std::jthread producer([&] {
                for (Version seq=1;seq<=count;++seq) {
                    const auto payload = message(Event{Source::Config,1,seq,seq,0,Tick{}});
                    while (!channel.try_push(payload)) std::this_thread::yield();
                }
            });
            bool correct = true;
            for (Version seq=1;seq<=count;++seq) {
                MessagePtr payload;
                while (!channel.try_pop(payload)) std::this_thread::yield();
                const auto& event = std::get<Event>(*payload);
                correct = correct && event.source_seq==seq && event.time_ms==seq;
            }
            producer.join();
            require(correct,"publication order or payload visibility failure");
        });
        Options baseline_options;
        baseline_options.layout = "single";
        baseline_options.epoch_events = 4;
        const auto normal = run_live(make_scenario(),baseline_options);
        test("economic values after revisions, cancellation, duplicate delivery",[&] {
            const auto& one = final_account(normal,1);
            const auto& two = final_account(normal,2);
            const auto& three = final_account(normal,3);
            const auto& four = final_account(normal,4);
            require(one.exposures[1]==900'000*scale,"EUR quantity after correction");
            require(one.exposures[0]==-970'200*scale,"USD cash contribution");
            require(one.gross_usd==1'944'900*scale && one.mtm_usd==4'500*scale,"account 1 valuation");
            require(one.turnover_usd==1'619'400*scale && one.active_trades==2,"effective activity");
            require(one.flags==GrossBreach && decision(one.flags)=="BREACH","gross limit update");
            require(two.gross_usd==0 && two.mtm_usd==0 && two.active_trades==0,"cancel must remove old contribution");
            require(three.gross_usd==997'200*scale && three.mtm_usd==4'400*scale,"GBP correction");
            require(four.gross_usd==0 && four.mtm_usd==0 && four.flags==0,"inactive configured account");
        });
        test("transport gaps heal; business duplicates and old revisions ignored",[&] {
            require(normal.metrics.source_duplicates==1,"transport duplicate count");
            require(normal.metrics.out_of_order>=1,"out-of-order not observed");
            require(normal.metrics.business_duplicates>=1 && normal.metrics.stale_business_versions>=1,"business filtering not exercised");
            require(normal.metrics.conflicts==0,"normal stream produced conflicts");
            for (const auto& a : normal.accounts) if (a.cut.final)
                require(!(a.flags & SourceIncomplete),"healed gap remained incomplete");
        });
        test("strict joins never combine different position epochs",[&] {
            for (const auto& a : normal.accounts)
                require(!(a.flags & MissingDependency),"join published mismatched dependencies");
            require(final_account(normal,1).position_versions.at(0)==3,"position version should count effective state changes");
            for (const auto& g : normal.groups) if (g.cut.final)
                require(g.mtm_usd==(g.group==1 ? 4'500*scale : 4'400*scale),"group total");
        });
        for (const auto* layout : {"single","dual","split"})
            test((std::string("same journal under ")+layout).c_str(),[&] {
                auto options = baseline_options; options.layout = layout;
                same_business(normal,run_replay(normal.journal,options));
            });
        test("logical state partitioning independent of physical placement",[&] {
            for (const auto partitions : {1U,3U,4U}) {
                auto options = baseline_options; options.partitions=partitions; options.layout="split";
                same_business(normal,run_replay(normal.journal,options));
            }
            require(position_partition(1,0,2)!=activity_partition(1,0,2),"fixture must exercise different dimension routes");
        });
        test("custom placement moves individual processors without changing semantics",[&] {
            auto options=baseline_options;
            options.layout="single"; options.executors=3;
            options.queue_capacity=1; options.budget=1;
            options.executor_overrides={{"A.",1},{"A.0",2},{"B.",2},{"C.account.",1},{"C.group.",0}};
            same_business(normal,run_replay(normal.journal,options));
            options.executor_overrides["Typo."]=0;
            must_throw([&] { (void)run_replay(normal.journal,options); });
        });
        test("capacity one, budget one, slow B: no deadlock or partial fan-out duplicates",[&] {
            for (const auto* layout : {"single","dual","split"}) {
                auto options = baseline_options; options.layout=layout;
                options.queue_capacity=1; options.budget=1; options.slow_b_every=7;
                const auto replay = run_replay(normal.journal,options);
                same_business(normal,replay);
                require(replay.metrics.queue_full>0 && replay.metrics.queue_high_water==1,"backpressure not exercised");
            }
        });
        test("journal text round trip preserves cuts and all business fields",[&] {
            std::stringstream text; write_journal(text,normal.journal);
            const auto journal=read_journal(text);
            require(journal==normal.journal,"journal codec changed fields");
            same_business(normal,run_replay(journal));
        });
        test("unresolved source gap yields UNKNOWN and reproducible recovery prefix",[] {
            auto options=Options{}; options.queue_capacity=1; options.budget=1;
            const auto report=run_live(make_scenario("gap"),options);
            for (const auto& a:report.accounts) if(a.cut.final)
                require((a.flags & SourceIncomplete) && decision(a.flags)=="UNKNOWN","gap falsely reported complete");
            const auto& cut=final_account(report,1).cut;
            require(cut.sources[0].seq==1,"source progressed across a gap");
            same_business(report,run_replay(report.journal,options));
        });
        test("conflicting same business version cannot silently become OK",[] {
            const auto report=run_live(make_scenario("conflict"));
            require(report.metrics.conflicts>0,"conflicting revision not detected");
            for (const auto& a:report.accounts) if(a.cut.final)
                require((a.flags & InputConflict) && decision(a.flags)=="UNKNOWN","conflict falsely reported healthy");
            same_business(report,run_replay(report.journal));
        });
        test("stale valuation and conversion produce null, not invented zero",[] {
            const auto report=run_live(make_scenario("stale"));
            const auto& account=final_account(report,1);
            require(!account.mtm_usd && !account.gross_usd,"stale result must be unavailable");
            require((account.flags & StalePrice) && (account.flags & StaleRate),"missing freshness flags");
            require(final_account(report,4).mtm_usd==0,"zero-position account requires no market data");
        });
        test("missing GBP price and conversion are explicit",[] {
            const auto report=run_live(make_scenario("missing"));
            const auto& account=final_account(report,3);
            require(!account.mtm_usd && !account.gross_usd,"partial numeric value leaked");
            require((account.flags & MissingPrice) && (account.flags & MissingRate),"missing data not classified");
        });
        test("silent partitions still advance cuts, including final empty cut",[] {
            Options options; options.partitions=4; options.queue_capacity=1; options.budget=1;
            const auto report=run_live(Sources{},options);
            require(report.accounts.size()==4 && report.groups.size()==2,"empty partitions stalled");
            for(const auto& a:report.accounts)
                require(a.cut.final && a.cut.through==0 && (a.flags & MissingLimit),"empty cut result invalid");
        });
        test("same transport sequence with different content is a source conflict",[] {
            auto sources=make_scenario();
            auto bad=sources[0].front(); std::get<Trade>(bad.body).quantity+=1;
            sources[0].push_back(bad);
            const auto report=run_live(sources);
            require(final_account(report,1).flags & InputConflict,"source sequence conflict ignored");
            same_business(report,run_replay(report.journal));
        });
        test("different source generation is rejected instead of resetting sequence",[] {
            auto sources=make_scenario();
            auto bad=sources[0].front(); bad.source_epoch=2;
            sources[0].push_back(bad);
            const auto report=run_live(sources);
            require(final_account(report,1).flags & InputConflict,"unconfigured session epoch accepted");
        });
        test("reorder capacity fails explicitly instead of losing trades",[] {
            Sources sources;
            sources[0]=make_scenario()[0];
            sources[0][0].source_seq=5;
            Options options; options.reorder_capacity=1;
            must_throw([&] { (void)run_live(sources,options); });
        });
        test("1000 trades with revisions, cancellations, reordering: independent final-value oracle",[] {
            Sources sources;
            std::array<Version,source_count> next{};
            auto append=[&](Source source, EventBody body) {
                const auto i=static_cast<std::size_t>(source);
                sources[i].push_back(Event{source,1,++next[i],1,0,std::move(body)});
            };
            std::array<std::array<Amount,2>,4> quantities{};
            std::array<Amount,4> cash{},turnover{};
            std::array<std::uint64_t,4> counts{};
            for(std::uint64_t i=0;i<1000;++i) {
                const auto source=i%2 ? Source::TradeB : Source::TradeA;
                const auto account=static_cast<Account>(1+i%4);
                const auto instrument=static_cast<Instrument>((i/4)%2);
                const auto venue=static_cast<Venue>((i/8)%2);
                const Amount quantity=i%3 ? 1000 : -1000;
                const Amount price=instrument ? 1'250'000 : 1'080'000;
                Trade trade{10'000+i,1,source,account,instrument,venue,quantity,price,false};
                append(source,trade);
                trade.revision=2; trade.quantity=quantity*3/2;
                append(source,trade);
                if(i%7==0) append(source,trade); // Business duplicate on a new source seq.
                if(i%11==0) sources[static_cast<std::size_t>(source)].push_back(sources[static_cast<std::size_t>(source)].back());
                if(i%5==0) { trade.revision=3; trade.cancelled=true; append(source,trade); }
                if(!trade.cancelled) {
                    quantities[account-1][instrument]+=trade.quantity;
                    cash[account-1]-=trade.quantity*price;
                    turnover[account-1]+=(trade.quantity<0 ? -trade.quantity : trade.quantity)*price;
                    ++counts[account-1];
                }
            }
            std::swap(sources[0][17],sources[0][18]);
            append(Source::Market,Quote{0,1,1'100'000});
            append(Source::Market,Quote{1,1,1'300'000});
            append(Source::Rates,Rate{1,1,1'100'000});
            append(Source::Rates,Rate{2,1,1'300'000});
            for(Account account=1;account<=4;++account)
                append(Source::Config,Limit{account,1,1'000'000'000*scale,1'000'000'000*scale});
            Options options; options.partitions=3; options.queue_capacity=2;
            options.budget=3; options.epoch_events=31;
            const auto report=run_live(sources,options);
            for(Account account=1;account<=4;++account) {
                const auto& value=final_account(report,account);
                const auto row=account-1;
                require(value.exposures[0]==cash[row] && value.exposures[1]==quantities[row][0]*scale &&
                    value.exposures[2]==quantities[row][1]*scale,"oracle currency balances");
                const auto mtm=cash[row]+quantities[row][0]*1'100'000+quantities[row][1]*1'300'000;
                require(value.mtm_usd==mtm && value.turnover_usd==turnover[row] &&
                    value.active_trades==counts[row] && value.flags==0,"oracle valuation/activity");
            }
            options.layout="single"; options.partitions=4; options.queue_capacity=1;
            same_business(report,run_replay(report.journal,options));
        });
        test("invalid runtime and replay metadata are rejected",[&] {
            auto bad=baseline_options; bad.partitions=0;
            must_throw([&] { (void)run_live(Sources{},bad); });
            auto journal=normal.journal;
            for(auto& entry:journal) if(auto* event=std::get_if<Event>(&entry)) { event->ingress_seq+=2; break; }
            must_throw([&] { (void)run_replay(journal); });
            journal=normal.journal;
            std::get<Cut>(journal.back()).sources[0].seq+=1;
            must_throw([&] { (void)run_replay(journal); });
        });
        test("truncated, trailing, and malformed journals fail closed",[&] {
            auto journal=normal.journal; journal.pop_back();
            std::stringstream truncated; write_journal(truncated,journal);
            must_throw([&] { (void)read_journal(truncated); });
            std::stringstream trailing; write_journal(trailing,normal.journal); trailing << "E 1\n";
            must_throw([&] { (void)read_journal(trailing); });
            std::stringstream malformed("RISK_JOURNAL 1\nE 1 0 1 1 10 TRADE\n");
            must_throw([&] { (void)read_journal(malformed); });
        });
        std::cout << "All " << passed << " tests passed\n";
        return 0;
    } catch (...) { return 1; }
}

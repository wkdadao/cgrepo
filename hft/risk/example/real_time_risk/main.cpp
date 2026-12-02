#include "runtime.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <utility>
using namespace risk;
using Key=std::pair<std::string,std::string>; // account + instrument/currency
using Num=double; // demo only; deterministic iteration, tolerance-based tests
void require(bool ok,const char* why){if(!ok) throw std::runtime_error(why);}
enum class Kind { Trade, Cancel, Correct, Price, Fx, Mapping, Limit };
struct Event { int source; Version seq; Kind kind; std::string a,b,id; Num x=0,y=0; };
using Batch=std::vector<Event>;
// Independent source cursors; the canonical order is acceptance order, not wall time.
struct Ingress {
    struct Cursor { Version next=1; std::map<Version,Event> pending; };
    std::map<int,Cursor> sources;
    Batch accepted;
    Version cut=0,epoch=0;
    std::vector<Ptr<Batch>> journal;
    void accept(Event e){
        auto& s=sources[e.source];
        if(e.seq<s.next) return;
        if(e.seq-s.next>=64) throw std::runtime_error("reorder window exhausted: recovery required");
        s.pending.try_emplace(e.seq,std::move(e));
        for(;;){auto it=s.pending.find(s.next); if(it==s.pending.end()) break;
            accepted.push_back(std::move(it->second)); s.pending.erase(it); ++s.next; ++cut;}
    }
    void seal(){
        bool complete=true;
        for(auto const& [id,s]:sources) complete &= s.pending.empty();
        journal.push_back(std::make_shared<const Frame<Batch>>(Frame<Batch>{++epoch,cut,complete,std::move(accepted)}));
        accepted.clear();
    }
};
struct Position { Num qty=0,cash=0; }; // base units, quote cash
using Positions=std::map<Key,Position>;
struct Trade { Key key; Num qty,price; };
struct PositionCalc {
    Positions positions;
    std::map<std::string,Trade> ledger; // globally unique business trade ID
    void apply(const Trade& t,Num sign){auto& p=positions[t.key]; p.qty+=sign*t.qty; p.cash-=sign*t.qty*t.price;}
    Positions operator()(const Batch& batch){
        for(auto const& e:batch){
            if(e.kind!=Kind::Trade && e.kind!=Kind::Cancel && e.kind!=Kind::Correct) continue;
            auto it=ledger.find(e.id);
            if(e.kind==Kind::Trade){
                if(it!=ledger.end()){require(it->second.key==Key{e.a,e.b} && it->second.qty==e.x && it->second.price==e.y,"conflicting trade ID"); continue;}
                Trade t{{e.a,e.b},e.x,e.y}; apply(t,1); ledger.emplace(e.id,t);
            }else{
                require(it!=ledger.end(),"unknown trade revision");
                if(e.kind==Kind::Correct) require(it->second.key==Key{e.a,e.b},"correction changes ownership");
                apply(it->second,-1);
                if(e.kind==Kind::Cancel) ledger.erase(it);
                else {it->second.qty=e.x; it->second.price=e.y; apply(it->second,1);}
            }
        } return positions;
    }
};
struct Market { std::map<std::string,Num> price,usd{{"USD",1}}; };
struct MarketCalc { Market state; Market operator()(const Batch& b){for(auto const& e:b){if(e.kind==Kind::Price)state.price[e.a]=e.x; if(e.kind==Kind::Fx)state.usd[e.a]=e.x;}return state;} };
struct Config { std::map<std::string,std::string> book; std::map<std::string,Num> limit; };
struct ConfigCalc { Config state; Config operator()(const Batch& b){for(auto const& e:b){if(e.kind==Kind::Mapping)state.book[e.a]=e.b; if(e.kind==Kind::Limit)state.limit[e.a]=e.x;}return state;} };
using Currency=std::map<Key,Num>;
Currency currency(const Positions& p){Currency c;for(auto const& [k,v]:p){c[{k.first,k.second.substr(0,3)}]+=v.qty;c[{k.first,k.second.substr(3,3)}]+=v.cash;}return c;}
struct Risk { Num pnl=0,gross=0; std::map<std::string,Num> exposure; };
using Risks=std::map<std::string,Risk>;
struct Valuation { Num pnl=0,gross=0; };
using Values=std::map<Key,Valuation>;
Values value(const Positions& p,const Market& m){Values out; for(auto const& [k,v]:p){if(v.qty==0 && v.cash==0)continue; auto px=m.price.at(k.second),fx=m.usd.at(k.second.substr(3,3));out[k]={(v.qty*px+v.cash)*fx,std::abs(v.qty*px*fx)};}return out;}
Currency exposure(const Currency& c,const Market& m){Currency out;for(auto const& [k,v]:c)if(v!=0)out[k]=v*m.usd.at(k.second);return out;}
void add(Risk& a,const Risk& b){a.pnl+=b.pnl;a.gross+=b.gross;for(auto const& [c,v]:b.exposure)a.exposure[c]+=v;}
Risks accounts(const Values& v,const Currency& c){Risks r;for(auto const& [k,x]:v){r[k.first].pnl+=x.pnl;r[k.first].gross+=x.gross;}for(auto const& [k,x]:c)r[k.first].exposure[k.second]+=x;return r;}
struct Hierarchy { Risks account,book; Risk firm; };
Hierarchy aggregate(const Risks& a,const Config& c){Hierarchy h;h.account=a;for(auto const& [k,v]:a){add(h.book[c.book.at(k)],v);add(h.firm,v);}return h;}
struct Report { Hierarchy risk; std::map<std::string,Num> utilization; };
Report limits(const Hierarchy& h,const Config& c){Report r{h,{}};for(auto const& [k,v]:h.account){auto it=c.limit.find(k);if(it!=c.limit.end()){require(it->second>0,"invalid limit");r.utilization[k]=v.gross/it->second;}}return r;}
// Each edge is SPSC. Fan-out shares an immutable frame, not mutable business state.
std::vector<Ptr<Report>> run(const std::vector<Ptr<Batch>>& journal,int mode){
    Spsc<Batch> ip,im,ic;
    Spsc<Positions> pc,pv; Spsc<Market> mv,me; Spsc<Config> ca,cl;
    Spsc<Currency> ce,ea; Spsc<Values> va; Spsc<Risks> aa;
    Spsc<Hierarchy> al; Spsc<Report> sink;
    Stage<Positions,Batch> p({&ip},{&pc,&pv},PositionCalc{});
    Stage<Market,Batch> m({&im},{&mv,&me},MarketCalc{});
    Stage<Config,Batch> c({&ic},{&ca,&cl},ConfigCalc{});
    Stage<Currency,Positions> cp({&pc},{&ce},currency);
    Stage<Values,Positions,Market> v({&pv,&mv},{&va},value);
    Stage<Currency,Currency,Market> e({&ce,&me},{&ea},exposure);
    Stage<Risks,Values,Currency> a({&va,&ea},{&aa},accounts);
    Stage<Hierarchy,Risks,Config> h({&aa,&ca},{&al},aggregate);
    Stage<Report,Hierarchy,Config> l({&al,&cl},{&sink},limits);
    std::vector<std::vector<Task*>> groups;
    if(mode==1)groups={{&p,&m,&c,&cp,&v,&e,&a,&h,&l}};
    else if(mode==3)groups={{&p,&m,&c,&cp},{&v,&e},{&a,&h,&l}};
    else {require(mode==9,"mode must be 1, 3 or 9");groups={{&p},{&m},{&c},{&cp},{&v},{&e},{&a},{&h},{&l}};}
    std::atomic<bool> failed=false;
    std::vector<std::jthread> workers;
    for(auto g:groups)workers.emplace_back([g,&failed](std::stop_token stop){try{while(!stop.stop_requested()){
        bool progress=false;for(auto* t:g)progress |= t->async_run()==Status::Progress;
        if(!progress)std::this_thread::yield();
    }}catch(...){failed.store(true);}});
    std::vector<Ptr<Report>> reports; std::size_t sent=0;
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while(reports.size()<journal.size()){
        require(!failed.load(),"worker failed (missing data or invariant violation)");
        require(std::chrono::steady_clock::now()<deadline,"pipeline timeout");
        if(sent<journal.size() && ip.room() && im.room() && ic.room()){
            auto f=journal[sent++];ip.push(f);im.push(f);ic.push(f);
        }
        if(auto f=sink.peek()){reports.push_back(f);sink.pop();}else std::this_thread::yield();
    }
    return reports; // jthreads request stop and join before stages/channels die
}
Ingress scenario(){
    Ingress i;
    i.accept({5,1,Kind::Mapping,"A1","G10",""});i.accept({5,2,Kind::Mapping,"A2","Asia",""});
    i.accept({6,1,Kind::Limit,"A1","","",1200000});
    i.accept({3,1,Kind::Price,"EURUSD","","",1.11});i.accept({3,2,Kind::Price,"USDJPY","","",150});
    i.accept({4,1,Kind::Fx,"EUR","","",1.11});i.accept({4,2,Kind::Fx,"JPY","","",1.0/150});
    i.accept({1,1,Kind::Trade,"A1","EURUSD","T1",1000000,1.10});i.seal();
    i.accept({1,3,Kind::Correct,"A1","EURUSD","T1",800000,1.10}); // gap
    i.accept({2,1,Kind::Trade,"A1","EURUSD","T2",-300000,1.11});
    i.accept({2,1,Kind::Trade,"A1","EURUSD","T2",-300000,1.11}); // transport duplicate
    i.accept({3,3,Kind::Price,"EURUSD","","",1.12});i.accept({4,3,Kind::Fx,"EUR","","",1.12});i.seal();
    i.accept({1,2,Kind::Trade,"A2","USDJPY","T3",100000,150}); // releases correction
    i.accept({2,2,Kind::Cancel,"A1","EURUSD","T2"});i.accept({5,3,Kind::Mapping,"A1","Asia",""});i.seal();
    i.seal(); // no-change progress: same cut, new epoch
    return i;
}
void check(const std::vector<Ptr<Report>>& r){
    require(r.size()==4,"report count");
    const std::array<Num,4> pnl{10000,17000,16000,16000};
    const std::array<Num,4> gross{1110000,784000,996000,996000};
    for(std::size_t i=0;i<r.size();++i){auto const& f=*r[i];require(f.epoch==i+1,"epoch order");require(f.complete==(i!=1),"gap quality");require(std::abs(f.data.risk.firm.pnl-pnl[i])<1e-6,"PnL");require(std::abs(f.data.risk.firm.gross-gross[i])<1e-6,"gross");}
    require(r[2]->cut==r[3]->cut,"no-change cut");
    require(r[2]->data.risk.book.size()==1 && r[2]->data.risk.book.contains("Asia"),"mapping migration");
    require(std::abs(r[2]->data.utilization.at("A1")-896000.0/1200000)<1e-9,"limit");
    require(std::abs(r[2]->data.risk.account.at("A1").exposure.at("EUR")-896000)<1e-6,"exposure");
}
int main(){try{auto i=scenario();for(int mode:{1,3,9}){auto r=run(i.journal,mode);check(r);for(auto const& f:r)std::cout<<"workers="<<mode<<" epoch="<<f->epoch<<" cut="<<f->cut<<" complete="<<f->complete<<" pnl="<<f->data.risk.firm.pnl<<" gross="<<f->data.risk.firm.gross<<'\n';}std::cout<<"All checks passed\n";}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}

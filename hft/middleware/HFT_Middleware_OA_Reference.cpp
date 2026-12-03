#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <optional>
#include <map>
#include <unordered_map>
#include <vector>
#include <span>
#include <thread>
#include <utility>
#include <limits>
using U = std::uint64_t;
using I = std::int64_t;
// BEGIN spsc
// SPSC only; trivially copyable integer payload.
template<std::size_t N>
class Spsc {
    static_assert(N > 0 && (N & (N-1)) == 0);
    std::array<U,N> slots{};
    alignas(64) std::atomic<U> w{0};
    alignas(64) std::atomic<U> r{0};
public:
    bool push(U x) noexcept {
        U p = w.load(std::memory_order_relaxed);
        if (p-r.load(std::memory_order_acquire)==N)
            return false;
        slots[p & (N-1)] = x;
        w.store(p+1,std::memory_order_release);
        return true;
    }
    bool pop(U& x) noexcept {
        U p = r.load(std::memory_order_relaxed);
        if (p==w.load(std::memory_order_acquire))
            return false;
        x = slots[p & (N-1)];
        r.store(p+1,std::memory_order_release);
        return true;
    }
};
// END spsc
// BEGIN reorder
// Same validated epoch. Sequences start at 1, no wrap.
template<std::size_t W>
class Reorder {
    static_assert(W > 0 && (W & (W-1)) == 0);
    struct Event { U seq, value; };
    std::array<std::optional<Event>,W> slots{};
    U applied = 0;
public:
    enum class Result { Buffered, Duplicate, Conflict, GapTooLarge };
    Result insert(U seq,U value) {
        if (seq<=applied) return Result::Duplicate;
        if (seq-applied>W) return Result::GapTooLarge;
        auto& s=slots[seq & (W-1)];
        if (s) return s->seq==seq && s->value==value
            ? Result::Duplicate : Result::Conflict;
        s=Event{seq,value};
        return Result::Buffered;
    }
    template<class Apply>
    std::size_t drain(Apply apply,std::size_t budget) {
        std::size_t count=0;
        while (count<budget) {
            auto& s=slots[(applied+1)&(W-1)];
            if (!s || s->seq!=applied+1) break;
            if (!apply(s->seq,s->value)) break;
            s.reset(); ++applied; ++count;
        }
        return count;
    }
    U watermark() const { return applied; }
};
// END reorder
// BEGIN parse
// Toy framing: u16 total length (includes itself),
// u16 template id, then payload. Little endian.
U read16(std::span<const std::uint8_t> b) {
    return U(b[0]) | (U(b[1]) << 8);
}
// Validate the whole packet before any business action.
bool validPacket(std::span<const std::uint8_t> b) {
    while (!b.empty()) {
        if (b.size()<4) return false;
        auto len=read16(b);
        if (len<4 || len>b.size()) return false;
        b=b.subspan(len);
    }
    return true;
}
template<class Handler>
bool parsePacket(std::span<const std::uint8_t> b,Handler h) {
    if (!validPacket(b)) return false;
    while (!b.empty()) {
        auto len=read16(b);
        auto id=read16(b.subspan(2));
        h(id,b.subspan(4,len-4));
        b=b.subspan(len);
    }
    return true;
}
std::optional<std::pair<U,std::size_t>>
varint(std::span<const std::uint8_t> b) {
    U v=0;
    for (std::size_t i=0;i<b.size() && i<10;++i) {
        auto x=b[i];
        if (i==9 && x>1) return std::nullopt;
        v |= U(x&0x7f) << (7*i);
        if (!(x&0x80)) return {{v,i+1}};
    }
    return std::nullopt;
}
// END parse
// BEGIN book
// One instrument, integer ticks/quantities, single owner.
// Allocations are allowed in this baseline implementation.
class Book {
    struct Order { bool buy; I price; I qty; };
    std::unordered_map<U,Order> orders;
    std::map<I,I> bids, asks;
public:
    bool add(U id,bool buy,I price,I qty) {
        if (qty<=0 || orders.contains(id)) return false;
        auto& levels=buy?bids:asks;
        auto it=levels.find(price);
        if (it!=levels.end() &&
            qty>std::numeric_limits<I>::max()-it->second)
            return false;
        orders.emplace(id,Order{buy,price,qty});
        levels[price]+=qty;
        return true;
    }
    bool reduce(U id,I qty) { // execute or cancel
        auto it=orders.find(id);
        if (it==orders.end() || qty<=0 || qty>it->second.qty)
            return false;
        auto& o=it->second;
        auto& levels=o.buy?bids:asks;
        auto level=levels.find(o.price);
        level->second-=qty; o.qty-=qty;
        if (!level->second) levels.erase(level);
        if (!o.qty) orders.erase(it);
        return true;
    }
    bool erase(U id) {
        auto it=orders.find(id);
        return it!=orders.end() && reduce(id,it->second.qty);
    }
    std::vector<std::pair<I,I>> top(bool buy,std::size_t n) const {
        std::vector<std::pair<I,I>> out;
        if (buy) {
            for (auto it=bids.rbegin();it!=bids.rend() && out.size()<n;++it)
                out.emplace_back(*it);
        } else {
            for (auto it=asks.begin();it!=asks.end() && out.size()<n;++it)
                out.emplace_back(*it);
        }
        return out;
    }
};
// END book
// BEGIN join
// Complete inputs 1..V; D1 results ordered and possibly sparse.
// Marker confirms all needed results <= V were received.
class Join {
    std::map<U,I> changes; // D1 state changes keyed by version
    U validThrough=0, applied=0;
    I current=0;
public:
    bool change(U version,I value) {
        if (version<=validThrough) return false;
        return changes.emplace(version,value).second;
    }
    bool marker(U v) {
        if (v<validThrough) return false;
        validThrough=v; return true;
    }
    std::optional<I> apply(U version) {
        if (version!=applied+1 || version>validThrough)
            return std::nullopt;
        if (auto it=changes.find(version);it!=changes.end()) {
            current=it->second; changes.erase(it);
        }
        applied=version;
        return current;
    }
};
// END join
// BEGIN reserve
// Linear nonnegative exposure model, single owner.
// Same stable request IDs over the entire retained history.
class Risk {
    struct Reservation { I original, remaining; bool accepted; };
    struct Fill { U reservation; I qty; };
    struct Cancel { U reservation; };
    I limit, exposure, reserved=0;
    std::unordered_map<U,Reservation> requests;
    std::unordered_map<U,Fill> fills;
    std::unordered_map<U,Cancel> cancels;
public:
    enum class Result { Accepted, Rejected, Duplicate, Conflict, Invalid };
    Risk(I l,I e):limit(l),exposure(e) { assert(l>=e && e>=0); }
    Result reserve(U id,I q) {
        if (q<=0) return Result::Invalid;
        if (auto it=requests.find(id);it!=requests.end()) {
            if (it->second.original!=q) return Result::Conflict;
            return it->second.accepted?Result::Accepted:Result::Rejected;
        }
        bool ok=q<=limit-exposure-reserved;
        requests.emplace(id,Reservation{q,ok?q:0,ok});
        if (ok) reserved+=q;
        return ok?Result::Accepted:Result::Rejected;
    }
    Result fill(U exec,U id,I q) {
        if (auto it=fills.find(exec);it!=fills.end())
            return it->second.reservation==id && it->second.qty==q
                ? Result::Duplicate : Result::Conflict;
        auto it=requests.find(id);
        if (it==requests.end() || q<=0 || q>it->second.remaining)
            return Result::Invalid;
        fills.emplace(exec,Fill{id,q});
        it->second.remaining-=q; reserved-=q; exposure+=q;
        return Result::Accepted;
    }
    Result cancelConfirmed(U cid,U id) {
        if (auto it=cancels.find(cid);it!=cancels.end())
            return it->second.reservation==id
                ? Result::Duplicate : Result::Conflict;
        auto it=requests.find(id);
        if (it==requests.end() || !it->second.accepted)
            return Result::Invalid;
        cancels.emplace(cid,Cancel{id});
        reserved-=it->second.remaining;
        it->second.remaining=0;
        return Result::Accepted;
    }
    std::pair<I,I> state() const { return {exposure,reserved}; }
};
// END reserve
int main() {
    Spsc<4> q; U x;
    assert(!q.pop(x)); for(U i=0;i<4;i++) assert(q.push(i));
    assert(!q.push(99)); for(U i=0;i<4;i++){assert(q.pop(x));assert(x==i);}
    Spsc<1024> threaded;
    std::thread producer([&]{for(U i=0;i<100000;i++)while(!threaded.push(i))std::this_thread::yield();});
    for(U i=0;i<100000;i++){while(!threaded.pop(x))std::this_thread::yield();assert(x==i);} producer.join();
    Reorder<8> r; using R=Reorder<8>::Result;
    assert(r.insert(2,22)==R::Buffered); assert(r.insert(2,23)==R::Conflict);
    assert(r.insert(10,100)==R::GapTooLarge); assert(r.insert(1,11)==R::Buffered);
    assert(r.drain([](U,U){return false;},8)==0); assert(r.watermark()==0);
    assert(r.drain([](U s,U v){return v==11*s;},8)==2); assert(r.watermark()==2);
    assert(r.insert(1,11)==R::Duplicate);
    std::array<std::uint8_t,9> b{4,0,7,0,5,0,8,0,42};
    U sum=0;assert(parsePacket(b,[&](U id,auto){sum+=id;})); assert(sum==15);
    assert(!parsePacket(std::span(b).first(8),[&](U,auto){assert(false);}));
    std::array<std::uint8_t,2> v{0x96,1}; assert(varint(v)->first==150);
    std::array<std::uint8_t,10> overflow{};overflow.fill(0xff);assert(!varint(overflow));
    Book book;assert(book.add(1,true,100,10));assert(book.add(2,true,100,20));
    assert(!book.add(1,true,101,1)); assert(book.reduce(1,3)); assert(book.top(true,1)[0].second==27);
    assert(!book.reduce(1,8)); assert(book.erase(1)); assert(book.erase(2)); assert(book.top(true,1).empty());
    Join j;assert(j.change(2,20));assert(j.change(4,40));assert(j.marker(3));assert(!j.apply(2));
    assert(j.apply(1)==0);assert(j.apply(2)==20);assert(j.apply(3)==20);assert(!j.apply(4));assert(j.marker(4));assert(j.apply(4)==40);
    Risk risk(1000,600);using RR=Risk::Result;
    assert(risk.reserve(501,300)==RR::Accepted);assert(risk.reserve(501,300)==RR::Accepted);
    assert(risk.reserve(501,400)==RR::Conflict);assert(risk.reserve(502,101)==RR::Rejected);
    assert(risk.fill(1,501,100)==RR::Accepted);assert(risk.fill(1,501,100)==RR::Duplicate);
    assert(risk.cancelConfirmed(1,501)==RR::Accepted);assert(risk.cancelConfirmed(1,501)==RR::Duplicate);
    assert((risk.state()==std::pair<I,I>{700,0}));assert(risk.reserve(502,101)==RR::Rejected);
}

// C++20, x86-64 AVX2. Single writer; input books are immutable during aggregation.
#include <immintrin.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <queue>
#include <random>
#include <span>
#include <stdexcept>
#include <vector>

using Px = int32_t;
using Qty = int64_t;
constexpr Px invalid = std::numeric_limits<Px>::min();
struct Level { Px px; Qty qty; bool operator==(const Level&) const = default; };
using Book = std::vector<Level>;
using Books = std::vector<Book>;
using Out = std::span<Level>;
// Bid: strictly descending unique prices per source, qty > 0; reserve INT32_MIN.
// All quantities and sums fit int64_t. Ask: negate valid ticks, then negate output.
void check(bool x) { if (!x) throw std::runtime_error("check failed"); }

size_t reference(const Books& books, Out out) {
    std::map<Px, Qty, std::greater<>> totals;
    for (const auto& b : books) for (auto l : b) totals[l.px] += l.qty;
    size_t n = 0;
    for (auto [p,q] : totals) { if (n == out.size()) break; out[n++] = {p,q}; }
    return n;
}

struct Heads {
    static constexpr size_t capacity = 64;
    alignas(32) std::array<Px, capacity> p;
    std::array<size_t, capacity> pos{};
    explicit Heads(const Books& b) {
        check(b.size() <= capacity); p.fill(invalid);
        for (size_t i=0;i<b.size();++i) if (!b[i].empty()) p[i]=b[i][0].px;
    }
    Qty advance(const Books& b, size_t i) {
        Qty q=b[i][pos[i]++].qty;
        p[i]=pos[i]<b[i].size()?b[i][pos[i]].px:invalid;
        return q;
    }
};
size_t scalar_merge(const Books& b, Out out) {
    Heads h(b); size_t n=0;
    while (n<out.size()) {
        Px best=invalid;
        for (size_t i=0;i<b.size();++i) best=std::max(best,h.p[i]);
        if (best==invalid) break;
        Qty q=0;
        for (size_t i=0;i<b.size();++i) if(h.p[i]==best) q+=h.advance(b,i);
        out[n++]={best,q};
    }
    return n;
}
size_t unrolled8(const Books& b, Out out) {
    check(b.size()<=8); Heads h(b); size_t n=0;
    while(n<out.size()) {
        const auto& p=h.p;
        Px best=std::max(std::max(std::max(p[0],p[1]),std::max(p[2],p[3])),
                         std::max(std::max(p[4],p[5]),std::max(p[6],p[7])));
        if(best==invalid) break;
        unsigned m=unsigned(p[0]==best)|(unsigned(p[1]==best)<<1)|
          (unsigned(p[2]==best)<<2)|(unsigned(p[3]==best)<<3)|
          (unsigned(p[4]==best)<<4)|(unsigned(p[5]==best)<<5)|
          (unsigned(p[6]==best)<<6)|(unsigned(p[7]==best)<<7);
        Qty q=0; while(m) { auto i=std::countr_zero(m); m&=m-1; q+=h.advance(b,i); }
        out[n++]={best,q};
    }
    return n;
}
size_t heap_merge(const Books& b, Out out) {
    using Node=std::pair<Px,size_t>; std::priority_queue<Node> heap;
    std::vector<size_t> pos(b.size());
    for(size_t i=0;i<b.size();++i) if(!b[i].empty()) heap.emplace(b[i][0].px,i);
    size_t n=0;
    while(n<out.size()&&!heap.empty()) {
        Px p=heap.top().first; Qty q=0;
        do { auto i=heap.top().second; heap.pop(); q+=b[i][pos[i]++].qty;
             if(pos[i]<b[i].size()) heap.emplace(b[i][pos[i]].px,i);
        } while(!heap.empty()&&heap.top().first==p);
        out[n++]={p,q};
    }
    return n;
}
inline Px hmax(__m256i v) {
    __m128i m=_mm_max_epi32(_mm256_castsi256_si128(v),_mm256_extracti128_si256(v,1));
    m=_mm_max_epi32(m,_mm_shuffle_epi32(m,0x4e));
    m=_mm_max_epi32(m,_mm_shuffle_epi32(m,0xb1));
    return _mm_cvtsi128_si32(m);
}
size_t avx_merge(const Books& b, Out out) {
    Heads h(b); size_t n=0, groups=(b.size()+7)/8;
    while(n<out.size()&&groups) {
        __m256i v=_mm256_set1_epi32(invalid);
        for(size_t g=0;g<groups;++g) v=_mm256_max_epi32(v,_mm256_load_si256((const __m256i*)(h.p.data()+8*g)));
        Px best=hmax(v); if(best==invalid) break;
        Qty q=0; auto needle=_mm256_set1_epi32(best);
        for(size_t g=0;g<groups;++g) {
            auto p=_mm256_load_si256((const __m256i*)(h.p.data()+8*g));
            unsigned m=_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(p,needle)));
            while(m) { auto i=std::countr_zero(m); m&=m-1; q+=h.advance(b,8*g+i); }
        }
        out[n++]={best,q};
    }
    return n;
}

// Bitonic network, descending. Sort keys and original indices together.
// Strict comparisons ensure equal keys keep both payloads (no duplication).
struct Vec { __m256i p, id; };
template<int D,int MinMask> inline Vec stage(Vec v) {
    auto ix=_mm256_setr_epi32(0^D,1^D,2^D,3^D,4^D,5^D,6^D,7^D);
    auto p=_mm256_permutevar8x32_epi32(v.p,ix);
    auto id=_mm256_permutevar8x32_epi32(v.id,ix);
    auto gt=_mm256_cmpgt_epi32(v.p,p), lt=_mm256_cmpgt_epi32(p,v.p);
    auto swap=_mm256_blend_epi32(lt,gt,MinMask);
    return {_mm256_blendv_epi8(v.p,p,swap),_mm256_blendv_epi8(v.id,id,swap)};
}
inline Vec merge_network(Vec v) {
    return stage<1,0xaa>(stage<2,0xcc>(stage<4,0xf0>(v)));
}
inline Vec sort_network(Vec v) {
    return merge_network(stage<1,0x5a>(stage<2,0x3c>(stage<1,0x66>(v))));
}
using Block=std::array<Level,4>;
constexpr Level pad{invalid,0};
std::array<Level,8> network(std::array<Level,8> a,bool merge) {
    auto p=_mm256_setr_epi32(a[0].px,a[1].px,a[2].px,a[3].px,a[4].px,a[5].px,a[6].px,a[7].px);
    Vec v{p,_mm256_setr_epi32(0,1,2,3,4,5,6,7)};
    v=merge?merge_network(v):sort_network(v);
    alignas(32) int ids[8]; _mm256_store_si256((__m256i*)ids,v.id);
    std::array<Level,8> r; for(int i=0;i<8;++i) r[i]=a[ids[i]]; return r;
}
struct Emit {
    Out out; size_t n=0;
    bool add(Level l) {
        if(l.px==invalid) return true;
        if(n&&out[n-1].px==l.px) { out[n-1].qty+=l.qty; return true; }
        if(n==out.size()) return false;
        out[n++]=l; return true;
    }
};
size_t sort_top1(const Books& b,Out out) {
    check(b.size()<=8); std::array<Level,8> a; a.fill(pad);
    for(size_t i=0;i<b.size();++i) if(!b[i].empty()) a[i]=b[i][0];
    Emit e{out}; for(auto l:network(a,false)) if(!e.add(l)) break; return e.n;
}
Block read4(const Book& b,size_t& i) {
    Block r; r.fill(pad); for(auto& l:r) if(i<b.size()) l=b[i++]; return r;
}
std::array<Level,8> merge_blocks(Block a,Block b) {
    return network({a[0],a[1],a[2],a[3],b[3],b[2],b[1],b[0]},true);
}
// Streaming merge: output high half, retain low half, refill from highest next head.
size_t merge_two(const Book& a,const Book& b,Out out) {
    if(out.empty()) return 0;
    size_t i=0,j=0; Emit e{out};
    auto x=read4(a,i); auto y=read4(b,j); auto r=merge_blocks(x,y);
    for(;;) {
        for(size_t k=0;k<4;++k) if(!e.add(r[k])) return e.n;
        if(i==a.size()&&j==b.size()) {
            for(size_t k=4;k<8;++k) if(!e.add(r[k])) break;
            return e.n;
        }
        Block carry{r[4],r[5],r[6],r[7]};
        bool takeA=j==b.size()||(i<a.size()&&a[i].px>=b[j].px);
        r=merge_blocks(carry,takeA?read4(a,i):read4(b,j));
    }
}
// Truncate each intermediate to K distinct prices; a discarded price cannot be global top K.
size_t merge_tree(const Books& b,Out out) {
    if(b.empty()||out.empty()) return 0;
    Books work=b;
    while(work.size()>1) {
        Books next; next.reserve((work.size()+1)/2);
        for(size_t i=0;i<work.size();i+=2) {
            if(i+1==work.size()) { next.push_back(std::move(work[i])); continue; }
            Book dst(out.size()); dst.resize(merge_two(work[i],work[i+1],dst));
            next.push_back(std::move(dst));
        }
        work=std::move(next);
    }
    size_t n=std::min(out.size(),work[0].size()); std::copy_n(work[0].begin(),n,out.begin()); return n;
}

using Grid=std::vector<Qty>; using Grids=std::vector<Grid>;
Grids make_grid(const Books& b,Px base,size_t range) {
    Grids g(b.size(),Grid(range));
    for(size_t i=0;i<b.size();++i) for(auto l:b[i]) {
        int64_t j=int64_t(l.px)-base; check(j>=0&&uint64_t(j)<range); g[i][j]=l.qty;
    }
    return g;
}
void grid_scalar(const Grids& g,Grid& total) {
    std::fill(total.begin(),total.end(),0);
    for(const auto& b:g) for(size_t i=0;i<total.size();++i) total[i]+=b[i];
}
void grid_avx(const Grids& g,Grid& total) {
    size_t i=0;
    for(;total.size()-i>=4;i+=4) {
        auto a=_mm256_setzero_si256(), b=a,c=a,d=a; size_t k=0;
        for(;g.size()-k>=4;k+=4) {
            a=_mm256_add_epi64(a,_mm256_loadu_si256((const __m256i*)(g[k].data()+i)));
            b=_mm256_add_epi64(b,_mm256_loadu_si256((const __m256i*)(g[k+1].data()+i)));
            c=_mm256_add_epi64(c,_mm256_loadu_si256((const __m256i*)(g[k+2].data()+i)));
            d=_mm256_add_epi64(d,_mm256_loadu_si256((const __m256i*)(g[k+3].data()+i)));
        }
        a=_mm256_add_epi64(_mm256_add_epi64(a,b),_mm256_add_epi64(c,d));
        for(;k<g.size();++k) a=_mm256_add_epi64(a,_mm256_loadu_si256((const __m256i*)(g[k].data()+i)));
        _mm256_storeu_si256((__m256i*)(total.data()+i),a);
    }
    for(;i<total.size();++i) { Qty q=0; for(const auto& b:g) q+=b[i]; total[i]=q; }
}
size_t grid_top(const Grid& g,Px base,Out out) {
    size_t n=0; for(size_t i=g.size();i&&n<out.size();) { --i; if(g[i]) out[n++]={Px(int64_t(base)+i),g[i]}; } return n;
}
// Price-major layout: qty[price][LP], mask 0 or all-ones per LP.
Qty eligible_qty(std::span<const Qty> q,std::span<const uint64_t> mask) {
    check(q.size()==mask.size()); size_t i=0; auto acc=_mm256_setzero_si256();
    for(;q.size()-i>=4;i+=4) acc=_mm256_add_epi64(acc,_mm256_and_si256(
        _mm256_loadu_si256((const __m256i*)(q.data()+i)),_mm256_loadu_si256((const __m256i*)(mask.data()+i))));
    alignas(32) Qty lanes[4]; _mm256_store_si256((__m256i*)lanes,acc);
    Qty r=lanes[0]+lanes[1]+lanes[2]+lanes[3]; for(;i<q.size();++i) if(mask[i]) r+=q[i]; return r;
}
// Two-level occupancy bitmap: summary bit indicates nonempty 64-price word.
struct Incremental {
    Grids g; Grid total; std::vector<uint64_t> bits,summary; Px base;
    Incremental(Grids initial,Px p,size_t range):g(std::move(initial)),total(range),bits((range+63)/64),summary((bits.size()+63)/64),base(p) {
        grid_avx(g,total); for(size_t i=0;i<range;++i) refresh(i);
    }
    void refresh(size_t i) {
        auto w=i/64, bit=uint64_t(1)<<(i%64); auto old=bits[w];
        if(total[i]) bits[w]|=bit; else bits[w]&=~bit;
        if(bool(old)!=bool(bits[w])) { auto m=uint64_t(1)<<(w%64); if(bits[w]) summary[w/64]|=m; else summary[w/64]&=~m; }
    }
    void set(size_t book,size_t i,Qty q) {
        total[i]+=q-g[book][i]; g[book][i]=q; refresh(i);
    }
    // Contiguous absolute-quantity update; input must not alias internal arrays.
    void batch(size_t book,size_t start,std::span<const Qty> q) {
        check(book<g.size()&&start<=total.size()&&q.size()<=total.size()-start);
        size_t i=0;
        for(;q.size()-i>=4;i+=4) {
            auto* old=g[book].data()+start+i; auto* sum=total.data()+start+i;
            auto v=_mm256_loadu_si256((const __m256i*)(q.data()+i));
            auto d=_mm256_sub_epi64(v,_mm256_loadu_si256((const __m256i*)old));
            _mm256_storeu_si256((__m256i*)sum,_mm256_add_epi64(_mm256_loadu_si256((const __m256i*)sum),d));
            _mm256_storeu_si256((__m256i*)old,v);
            for(size_t k=0;k<4;++k) refresh(start+i+k);
        }
        for(;i<q.size();++i) set(book,start+i,q[i]);
    }
    size_t top(Out out) const {
        size_t n=0;
        for(size_t s=summary.size();s&&n<out.size();) {
            --s; auto m=summary[s];
            while(m&&n<out.size()) {
                unsigned j=63-std::countl_zero(m); m^=uint64_t(1)<<j; size_t w=64*s+j; auto v=bits[w];
                while(v&&n<out.size()) { unsigned k=63-std::countl_zero(v); v^=uint64_t(1)<<k; size_t i=64*w+k; out[n++]={Px(int64_t(base)+i),total[i]}; }
            }
        }
        return n;
    }
};

Books generate(std::mt19937& rng,size_t count,int depth,int range) {
    Books b(count); for(auto& book:b) {
        std::map<Px,Qty,std::greater<>> m;
        for(int i=0;i<depth;++i) m[Px(rng()%range)]+=1+rng()%100;
        for(auto [p,q]:m) book.push_back({p,q});
    } return b;
}
using Fn=size_t(*)(const Books&,Out);
void tests() {
    std::mt19937 rng(42);
    for(int t=0;t<2500;++t) {
        size_t count=rng()%33; int range=1+rng()%300, depth=rng()%50; auto b=generate(rng,count,depth,range);
        Book want(rng()%65),got(want.size()); size_t n=reference(b,want);
        auto verify=[&](size_t k){ check(k==n&&std::equal(want.begin(),want.begin()+n,got.begin())); };
        for(Fn f:{scalar_merge,heap_merge,avx_merge,merge_tree}) verify(f(b,got));
        if(count<=8) {
            verify(unrolled8(b,got)); auto shallow=b; for(auto& x:shallow) if(x.size()>1) x.resize(1);
            Book expected(got.size()); auto m=reference(shallow,expected); auto k=sort_top1(b,got);
            check(k==m&&std::equal(expected.begin(),expected.begin()+m,got.begin()));
        }
        auto g=make_grid(b,0,range); Grid a(range),v(range); grid_scalar(g,a); grid_avx(g,v); check(a==v); verify(grid_top(v,0,got));
        Incremental inc(g,0,range); verify(inc.top(got));
        if(count) {
            for(int u=0;u<10;++u) { size_t lp=rng()%count,i=rng()%range; Qty q=rng()%100; inc.set(lp,i,q); g[lp][i]=q; }
            size_t lp=rng()%count,i=rng()%range; Grid q(std::min<size_t>(range-i,11)); for(auto& x:q) x=rng()%100;
            inc.batch(lp,i,q); std::copy(q.begin(),q.end(),g[lp].begin()+i); grid_scalar(g,a);
            check(inc.total==a); Book expected(got.size()); auto k=grid_top(a,0,expected); auto m=inc.top(got); check(k==m&&std::equal(expected.begin(),expected.begin()+k,got.begin()));
        }
    }
    // Exhaustive 0/1 network inputs, checking payload identity too.
    for(unsigned m=0;m<256;++m) {
        std::array<Level,8> a; for(int i=0;i<8;++i) a[i]={Px((m>>i)&1),i+1}; auto r=network(a,false);
        unsigned seen=0; for(int i=0;i<8;++i) { if(i) check(r[i-1].px>=r[i].px); check(r[i]==a[r[i].qty-1]); seen|=1u<<(r[i].qty-1); } check(seen==255);
    }
    Incremental sparse(Grids(1,Grid(8201)), -100,8201); sparse.set(0,8199,8); sparse.set(0,4096,4); sparse.set(0,63,2);
    Book out(3); check(sparse.top(out)==3&&out[0].px==8099&&out[1].px==3996&&out[2].px==-37);
    sparse.set(0,8199,0); check(sparse.top(out)==2&&out[0].px==3996);
    std::array<Qty,5> q{1,2,3,4,5}; std::array<uint64_t,5> mask{~0ull,0,~0ull,0,~0ull}; check(eligible_qty(q,mask)==9);
    std::cout<<"Correctness tests passed\n";
}

// GCC/Clang compiler barrier: outputs remain observable, even with inlining.
inline void escape(const void* p) { asm volatile("" : : "g"(p) : "memory"); }
template<class F> void bench(const char* name,size_t rounds,F f) {
    uint64_t checksum=0; for(size_t i=0;i<100;++i) checksum+=f(i);
    auto begin=std::chrono::steady_clock::now();
    for(size_t i=0;i<rounds;++i) checksum+=f(i);
    auto ns=std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-begin).count();
    std::cout<<name<<": "<<ns/rounds<<" ns/op, checksum="<<checksum<<'\n';
}
int main() {
    tests(); std::mt19937 rng(77); constexpr size_t samples=128, rounds=20000;
    for(size_t count:{4u,8u,16u,32u}) for(int range:{64,1024}) {
        std::vector<Books> input; std::vector<Grids> dense;
        for(size_t s=0;s<samples;++s) { input.push_back(generate(rng,count,32,range)); dense.push_back(make_grid(input.back(),0,range)); }
        Book out(10); Grid total(range); std::cout<<"\nB="<<count<<" R="<<range<<" D<=32 K=10\n";
        auto run=[&](const char* name,Fn fn){bench(name,rounds,[&](size_t i){auto n=fn(input[i%samples],out);escape(out.data());return uint64_t(n?out[0].qty:0);});};
        run("scalar linear",scalar_merge); if(count<=8) run("unrolled 8",unrolled8); run("heap",heap_merge); run("AVX2 heads",avx_merge); run("AVX2 merge tree (allocating)",merge_tree);
        auto dg=[&](const char* name,auto fn){bench(name,rounds,[&](size_t i){fn(dense[i%samples],total);auto n=grid_top(total,0,out);escape(out.data());return uint64_t(n?out[0].qty:0);});};
        dg("dense scalar + top",grid_scalar); dg("dense AVX2 + top",grid_avx);
        // A different workload: one absolute update + query, no snapshot reconstruction.
        Incremental inc(dense[0],0,range); std::vector<std::array<size_t,3>> updates(samples);
        for(auto& u:updates) u={rng()%count,rng()%range,rng()%100};
        bench("incremental single + bitmap top",rounds,[&](size_t i){auto u=updates[i%samples];inc.set(u[0],u[1],Qty(u[2]));auto n=inc.top(out);escape(out.data());return uint64_t(n?out[0].qty:0);});
    }
    // Separate snapshot-update microbenchmark, identical update stream for both implementations.
    auto g=make_grid(generate(rng,8,64,1024),0,1024); Incremental scalar(g,0,1024),avx(g,0,1024); Book out(10);
    std::vector<Grid> patches(samples,Grid(64)); for(auto& p:patches) for(auto& x:p) x=rng()%100;
    bench("64 contiguous scalar updates + bitmap top",rounds,[&](size_t i){auto& p=patches[i%samples];for(size_t j=0;j<p.size();++j)scalar.set(i%8,32+j,p[j]);auto n=scalar.top(out);escape(out.data());return uint64_t(n?out[0].qty:0);});
    bench("64 contiguous AVX2 updates + bitmap top",rounds,[&](size_t i){avx.batch(i%8,32,patches[i%samples]);auto n=avx.top(out);escape(out.data());return uint64_t(n?out[0].qty:0);});
    check(scalar.total==avx.total);
}

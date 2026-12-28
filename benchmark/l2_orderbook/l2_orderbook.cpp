// Price-based L2 order book benchmark | single writer, full-depth, one side.
// Linux x86-64, GCC / libstdc++:
//   g++ -std=c++20 -O3 -DNDEBUG -march=native -pthread l2_orderbook.cpp -o l2
//   ./l2 verify
//   ./l2 smoke
//   ./l2 time E,R,S,DP,DPH S4,sparse,cold4 300000 3 10 190
// Optional -DL2_USE_ABSL for D/N/O, -DL2_PROFILE for allocation counters.
// See README.md for linked libraries, workloads, metrics and reference results.
#if !defined(__x86_64__) || (!defined(__linux__) && !defined(_WIN32))
#error "Use GCC with libstdc++ on x86-64 Linux or MinGW-w64"
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sched.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <memory_resource>
#include <new>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <cpuid.h>
#include <x86intrin.h>
#ifndef __GLIBCXX__
#error "Intrusive RB tree requires the libstdc++ red-black tree primitives"
#endif
#ifdef L2_USE_ABSL
#include <absl/container/btree_map.h>
#include <absl/container/flat_hash_map.h>
#endif

// 1. Contract and comparison baselines.
// p 为归一化 tick，越小越优。q 是聚合后的绝对数量，0 表示删除。
// 每次回放只维护一侧，所有实现都保留完整深度。top 按最优价优先输出。
using namespace std;
using P = uint32_t;
using Q = int64_t;
using U = uint64_t;
constexpr P nil = ~P(0);
struct L {
    P p;
    Q q;
    bool operator==(const L &) const = default;
};
struct Config {
    P n, r;
};
struct Counters {
    U moved = 0, leaves = 0, emptied = 0, probes = 0, hits = 0, up = 0, down = 0, promote = 0,
      words = 0, rehash = 0;
};
inline Counters ctr;
#ifdef L2_PROFILE
#define COUNT(...)                                                                                     \
    do {                                                                                               \
        __VA_ARGS__;                                                                                   \
    } while (0)
#else
#define COUNT(...)                                                                                     \
    do {                                                                                               \
    } while (0)
#endif
// Price ticks are canonical, best (=lowest) first. q=0 erases.
// The get() contract returns 0 on a missing price.
template <class Map> struct Ordered {
    Map t;
    Ordered(Config) {}
    void set(P p, Q q) {
        if (q)
            t.insert_or_assign(p, q);
        else
            t.erase(p);
    }
    Q get(P p) {
        auto it = t.find(p);
        return it == t.end() ? 0 : it->second;
    }
    P top(L *out, P k) {
        P n = 0;
        for (auto &[p, q] : t) {
            out[n++] = {p, q};
            if (n == k)
                break;
        }
        return n;
    }
};
using A = Ordered<map<P, Q>>;
#ifdef L2_USE_ABSL
using D = Ordered<absl::btree_map<P, Q>>;
template <class T> using HashIndex = absl::flat_hash_map<P, T>;
template <class T> using OrderIndex = absl::btree_map<P, T>;
#else
// Only non-hash templates are instantiated in an offline build.
template <class> struct HashIndex {};
template <class> struct OrderIndex {};
#endif
struct UnusedIndex {};
struct PooledMap {
    pmr::unsynchronized_pool_resource pool;
    pmr::map<P, Q> t{&pool};
    PooledMap(Config) {}
    void set(P p, Q q) {
        if (q)
            t.insert_or_assign(p, q);
        else
            t.erase(p);
    }
    Q get(P p) {
        auto i = t.find(p);
        return i == t.end() ? 0 : i->second;
    }
    P top(L *out, P k) {
        P n = 0;
        for (auto &[p, q] : t) {
            out[n++] = {p, q};
            if (n == k)
                break;
        }
        return n;
    }
};
// The optional L2_SHIFT build compares explicit 16-byte shifts to library vector
// insert/erase. It is a separate experiment; base measurements use std::vector.
template <class T> struct ManualShift : vector<T> {
    static_assert(sizeof(T) == 16 && is_trivially_copyable_v<T>);
    using It = typename vector<T>::iterator;
    using vector<T>::insert;
    static inline void one(T *to, const T *from) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i_u *>(from));
        asm volatile("" : "+x"(v));
        _mm_storeu_si128(reinterpret_cast<__m128i_u *>(to), v);
    }
    It insert(It it, T &&value) {
        auto n = this->size(), pos = size_t(it - this->begin());
        this->emplace_back();
        T *p = this->data();
        for (size_t i = n; i > pos; --i)
            one(p + i, p + i - 1);
        p[pos] = value;
        return this->begin() + pos;
    }
    It erase(It it) {
        auto pos = size_t(it - this->begin());
        T *p = this->data();
        for (size_t i = pos; i + 1 < this->size(); i++)
            one(p + i, p + i + 1);
        this->pop_back();
        return this->begin() + pos;
    }
};
#ifdef L2_SHIFT
template <class T> using Store = ManualShift<T>;
#else
template <class T> using Store = vector<T>;
#endif
struct Vec {
    Store<L> v;
    Vec(Config c) { v.reserve(c.n + 4); }
    auto find(P p) {
        return lower_bound(v.begin(), v.end(), p, [](auto a, P b) { return a.p > b; });
    }
    Q get(P p) {
        auto i = find(p);
        return i != v.end() && i->p == p ? i->q : 0;
    }
    void set(P p, Q q) {
        auto i = find(p);
        if (i != v.end() && i->p == p) {
            if (q)
                i->q = q;
            else {
                COUNT(ctr.moved += (v.end() - i - 1) * sizeof(L));
                v.erase(i);
            }
        } else if (q) {
            COUNT(ctr.moved += (v.end() - i) * sizeof(L));
            v.insert(i, L{p, q});
        }
    }
    P top(L *out, P k) {
        P n = min<P>(k, v.size());
        copy_n(v.rbegin(), n, out);
        return n;
    }
};
// Use the same libstdc++ balancing primitives as std::map, embedded in stable nodes.
// There is no key lookup on erase after a hash hit.
template <bool Hashed = false> struct Tree {
    using Base = std::_Rb_tree_node_base;
    struct Node : Base {
        P p;
        Q q;
    };
    std::_Rb_tree_header header;
    Base &h = header._M_header;
    unique_ptr<Node[]> nodes;
    P used = 0, freeId = nil, cap;
    [[no_unique_address]] conditional_t<Hashed, HashIndex<P>, UnusedIndex> ht;
    Tree(Config c) : nodes(new Node[c.n + 4]), cap(c.n + 4) {
        if constexpr (Hashed)
            ht.reserve(cap);
    }
    Node *locate(P p, Base *&par, bool &left) {
        par = &h;
        left = true;
        for (Base *b = h._M_parent; b;) {
            Node *n = static_cast<Node *>(b);
            if (p == n->p)
                return n;
            par = b;
            left = p < n->p;
            b = left ? b->_M_left : b->_M_right;
        }
        return nullptr;
    }
    Q get(P p) {
        if constexpr (Hashed) {
            auto i = ht.find(p);
            return i == ht.end() ? 0 : nodes[i->second].q;
        }
        Base *par;
        bool left;
        auto n = locate(p, par, left);
        return n ? n->q : 0;
    }
    void set(P p, Q q) {
        Base *par;
        bool left;
        Node *n;
        if constexpr (Hashed) {
            auto i = ht.find(p);
            if (i != ht.end()) {
                n = &nodes[i->second];
                if (q) {
                    n->q = q;
                    return;
                }
                ht.erase(i);
            } else {
                if (!q)
                    return;
                n = locate(p, par, left);
            }
        } else
            n = locate(p, par, left);
        if (n) {
            if (q)
                n->q = q;
            else {
                std::_Rb_tree_rebalance_for_erase(n, h);
                n->p = freeId;
                freeId = P(n - nodes.get());
            }
            return;
        }
        if (!q)
            return;
        P id;
        if (freeId != nil) {
            id = freeId;
            freeId = nodes[id].p;
        } else {
            if (used >= cap)
                throw runtime_error("node pool full");
            id = used++;
        }
        n = &nodes[id];
        n->p = p;
        n->q = q;
        std::_Rb_tree_insert_and_rebalance(left, n, par, h);
        if constexpr (Hashed) {
#ifdef L2_PROFILE
            auto cap0 = ht.capacity();
#endif
            ht.emplace(p, id);
            COUNT(ctr.rehash += (cap0 != ht.capacity()));
        }
    }
    P top(L *out, P k) {
        P i = 0;
        for (Base *b = h._M_left; b != &h; b = std::_Rb_tree_increment(b)) {
            auto *n = static_cast<Node *>(b);
            out[i++] = {n->p, n->q};
            if (i == k)
                break;
        }
        return i;
    }
};
// Contiguous front segment, best at the back. The cold tree contains strictly
// greater prices. Low-water refill batches are optional, always exact.
template <P H = 110, P Batch = 1> struct Hybrid {
    Vec hot;
    Tree<> cold;
    P size = 0;
    Hybrid(Config c) : hot({H + 1, c.r}), cold(c) {}
    Q get(P p) { return hot.v.empty() || p <= hot.v.front().p ? hot.get(p) : cold.get(p); }
    void set(P p, Q q) {
        auto &v = hot.v;
        if (size == v.size() && v.size() < H) {
            hot.set(p, q);
            size = P(v.size());
            return;
        }
        if (!v.empty() && p <= v.front().p) {
            P before = P(v.size());
            hot.set(p, q);
            size += P(v.size()) - before;
            if (v.size() > H) {
                auto a = v.front();
                v.erase(v.begin());
                cold.set(a.p, a.q);
            } else if (v.size() <= H - Batch && size > v.size()) {
                L x[Batch];
                P n = cold.top(x, Batch);
                reverse(x, x + n);
                v.insert(v.begin(), x, x + n);
                for (P i = 0; i < n; i++)
                    cold.set(x[i].p, 0);
                COUNT(ctr.promote += n);
            }
        } else {
            // Exact size is only needed to recognize an empty cold half.
            cold.set(p, q);
        }
        size = P(v.size()) + P(cold.h._M_parent != nullptr);
    }
    P top(L *out, P k) {
        P n = hot.top(out, k);
        return n == k ? n : n + cold.top(out + n, k - n);
    }
};
// 2. Dense and demand-paged bitmaps (E, F).
// A multi-level bitset. Level i+1 marks nonempty words of level i.
struct Summary {
    vector<vector<U>> a;
    explicit Summary(P r) {
        do {
            r = (r + 63) / 64;
            a.emplace_back(r, 0);
        } while (r > 1);
    }
    void set(P p, bool yes) {
        for (auto &v : a) {
            U &w = v[p / 64];
            U m = 1ull << (p % 64);
            bool old = bool(w);
            if (yes)
                w |= m;
            else
                w &= ~m;
            if (old == bool(w))
                break;
            p /= 64;
        }
    }
    P next(P p, P depth = 0) const {
        auto &v = a[depth];
        P j = p / 64;
        if (j >= v.size())
            return nil;
        COUNT(++ctr.words);
        U w = v[j] & (~0ull << (p % 64));
        if (w)
            return j * 64 + countr_zero(w);
        if (depth + 1 == a.size())
            return nil;
        j = next(j + 1, depth + 1);
        return j == nil ? nil : j * 64 + countr_zero(v[j]);
    }
};
struct Dense {
    vector<Q> q;
    Summary bm;
    Dense(Config c) : q(c.r), bm(c.r) {}
    void set(P p, Q x) {
        auto &y = q[p];
        if (bool(x) != bool(y))
            bm.set(p, x != 0);
        y = x;
    }
    Q get(P p) { return q[p]; }
    P top(L *out, P k) {
        P i = 0;
        for (P p = bm.next(0); p != nil; p = bm.next((p | 63) + 1)) {
            P base = p & ~63u;
            for (U w = bm.a[0][p / 64]; w; w &= w - 1) {
                P j = base + countr_zero(w);
                out[i++] = {j, q[j]};
                if (i == k)
                    return i;
            }
        }
        return i;
    }
};
// Stable, on-demand chunk pool. Cleared objects must be empty on release.
template <class T, P Chunk = 64> struct Pool {
    vector<unique_ptr<T[]>> chunks;
    vector<T *> spare;
    P used = 0;
    T *take() {
        if (!spare.empty()) {
            auto a = spare.back();
            spare.pop_back();
            return a;
        }
        if (used % Chunk == 0)
            chunks.emplace_back(new T[Chunk]{});
        return &chunks.back()[used++ % Chunk];
    }
    void give(T *x) { spare.push_back(x); }
};
template <P S = 256> struct Page {
    static_assert(S % 64 == 0 && S <= 4096);
    U mask = 0, bits[S / 64]{};
    Q q[S]{};
    Q get(P i) const { return q[i]; }
    bool empty() const { return mask == 0; }
    void set(P i, Q x) {
        if (bool(q[i]) != bool(x)) {
            P j = i / 64;
            U m = 1ull << (i % 64);
            if (x) {
                bits[j] |= m;
                mask |= 1ull << j;
            } else {
                bits[j] &= ~m;
                if (!bits[j])
                    mask &= ~(1ull << j);
            }
        }
        q[i] = x;
    }
    P emit(P base, L *out, P k) const {
        P i = 0;
        for (U m = mask; m; m &= m - 1) {
            P j = countr_zero(m);
            for (U b = bits[j]; b; b &= b - 1) {
                P t = 64 * j + countr_zero(b);
                out[i++] = {base + t, q[t]};
                if (i == k)
                    return i;
            }
        }
        return i;
    }
};
struct Leaf {
    U bits = 0;
    Q q[64]{};
    bool empty() const { return !bits; }
    Q get(P i) const { return q[i]; }
    void set(P i, Q x) {
        q[i] = x;
        if (x)
            bits |= 1ull << i;
        else
            bits &= ~(1ull << i);
    }
    P emit(P base, L *out, P k) const {
        P i = 0;
        for (U w = bits; w; w &= w - 1) {
            P j = countr_zero(w);
            out[i++] = {base + j, q[j]};
            if (i == k)
                break;
        }
        return i;
    }
};
template <P S = 256> struct Paged {
    using T = conditional_t<S == 64, Leaf, Page<S>>;
    vector<T *> d;
    Summary bm;
    Pool<T, 16> pool;
    Paged(Config c) : d((c.r + S - 1) / S), bm(P(d.size())) {}
    void set(P p, Q q) {
        P j = p / S;
        auto &x = d[j];
        if (!x) {
            if (!q)
                return;
            x = pool.take();
            bm.set(j, true);
            COUNT(++ctr.leaves);
        }
        x->set(p % S, q);
        if (!q && x->empty()) {
            pool.give(x);
            x = nullptr;
            bm.set(j, false);
            COUNT(++ctr.emptied);
        }
    }
    Q get(P p) {
        auto a = d[p / S];
        return a ? a->get(p % S) : 0;
    }
    P top(L *out, P k) {
        P n = 0;
        for (P j = bm.next(0); j != nil; j = bm.next(j + 1)) {
            n += d[j]->emit(j * S, out + n, k - n);
            if (n == k)
                break;
        }
        return n;
    }
};

// ---- 3. Radix and sorted buckets (G–L, O) ----

template <class T, P S> struct Cache {
    struct Entry {
        P id = nil;
        T *x = nullptr;
    };
    array<Entry, S> slots{};
    T *probe(P id) {
        if constexpr (S) {
            COUNT(++ctr.probes);
            auto &e = slots[id % S];
            if (e.id == id) {
                COUNT(++ctr.hits);
                return e.x;
            }
        }
        return nullptr;
    }
    void put(P id, T *x) {
        if constexpr (S)
            slots[id % S] = {id, x};
    }
    void forget(P id) {
        if constexpr (S) {
            auto &e = slots[id % S];
            if (e.id == id)
                e = {};
        }
    }
};
// Each internal node contains a child occupancy mask. Paths are pruned when
// their last price disappears. Cache entries never outlive the leaf.
template <P CS = 0, P Bits = 6> struct Radix {
    static constexpr P F = 1u << Bits;
    static_assert(Bits >= 4 && Bits <= 6);
    struct Node {
        U bits = 0;
        void *ch[F]{};
    };
    Pool<Node> nodes;
    Pool<Leaf> leaves;
    Node root;
    Cache<Leaf, CS> cache;
    int shift = 0;
    Radix(Config c) {
        for (P m = (c.r - 1) / 64; m >= F; m >>= Bits)
            shift += Bits;
    }
    Leaf *find(P id, bool add) {
        if (auto a = cache.probe(id))
            return a;
        Node *n = &root;
        for (int s = shift;; s -= Bits) {
            P j = (id >> s) & (F - 1);
            auto &x = n->ch[j];
            if (!x) {
                if (!add)
                    return nullptr;
                if (s)
                    x = nodes.take();
                else {
                    x = leaves.take();
                    COUNT(++ctr.leaves);
                }
                n->bits |= 1ull << j;
            }
            if (!s) {
                auto a = static_cast<Leaf *>(x);
                cache.put(id, a);
                return a;
            }
            n = static_cast<Node *>(x);
        }
    }
    void prune(Node *n, P id, int s) {
        P j = (id >> s) & (F - 1);
        auto &x = n->ch[j];
        if (s) {
            auto k = static_cast<Node *>(x);
            prune(k, id, s - Bits);
            if (k->bits)
                return;
            nodes.give(k);
        } else {
            leaves.give(static_cast<Leaf *>(x));
            cache.forget(id);
            COUNT(++ctr.emptied);
        }
        x = nullptr;
        n->bits &= ~(1ull << j);
    }
    Q get(P p) {
        auto a = find(p / 64, false);
        return a ? a->get(p % 64) : 0;
    }
    void set(P p, Q q) {
        auto a = find(p / 64, q != 0);
        if (!a)
            return;
        a->set(p % 64, q);
        if (!q && a->empty())
            prune(&root, p / 64, shift);
    }
    P walk(Node *n, P base, int s, L *out, P k) {
        P i = 0;
        for (U w = n->bits; w; w &= w - 1) {
            P j = countr_zero(w), id = (base << Bits) | j;
            auto x = n->ch[j];
            i += s ? walk(static_cast<Node *>(x), id, s - Bits, out + i, k - i)
                   : static_cast<Leaf *>(x)->emit(id * 64, out + i, k - i);
            if (i == k)
                break;
        }
        return i;
    }
    P top(L *out, P k) { return walk(&root, 0, shift, out, k); }
};
struct Small {
    Vec v{{0, 64}};
    bool empty() const { return v.v.empty(); }
    Q get(P i) { return v.get(i); }
    void set(P i, Q x) { v.set(i, x); }
    P emit(P base, L *out, P k) {
        P n = v.top(out, k);
        for (P i = 0; i < n; i++)
            out[i].p += base;
        return n;
    }
};
// Inline one level, then small sorted vector, then bitmap leaf. 9 up / 5 down.
struct Adaptive {
    L one{};
    unique_ptr<Small> few;
    unique_ptr<Leaf> many;
    bool empty() const { return !one.q && !few && !many; }
    Q get(P i) { return many ? many->get(i) : few ? few->get(i) : one.p == i ? one.q : 0; }
    void set(P i, Q x) {
        if (many) {
            many->set(i, x);
            if (!x && popcount(many->bits) <= 5) {
                few = make_unique<Small>();
                L tmp[8];
                auto n = many->emit(0, tmp, 8);
                for (P j = n; j--;)
                    few->set(tmp[j].p, tmp[j].q);
                many.reset();
                COUNT(++ctr.down);
            }
            return;
        }
        if (!few) {
            if (!one.q || i == one.p) {
                one = {i, x};
                return;
            }
            if (!x)
                return;
            few = make_unique<Small>();
            few->set(one.p, one.q);
            one = {};
            COUNT(++ctr.up);
        }
        few->set(i, x);
        auto &v = few->v.v;
        if (v.size() == 1) {
            one = v[0];
            few.reset();
            COUNT(++ctr.down);
        } else if (v.size() > 8) {
            many = make_unique<Leaf>();
            for (auto l : v)
                many->set(l.p, l.q);
            few.reset();
            COUNT(++ctr.up);
        }
    }
    P emit(P base, L *out, P k) {
        if (many)
            return many->emit(base, out, k);
        if (few)
            return few->emit(base, out, k);
        *out = {base + one.p, one.q};
        return 1;
    }
};
template <class T = Leaf, P CS = 0, bool Hash = false> struct Buckets {
    struct Entry {
        P id;
        T *x;
    };
    Store<Entry> d;
    Cache<T, CS> cache;
    Pool<T> pool;
    [[no_unique_address]] conditional_t<Hash, HashIndex<T *>, UnusedIndex> ht;
    [[no_unique_address]] conditional_t<Hash, OrderIndex<T *>, UnusedIndex> order;
    Buckets(Config c) {
        P cap = min(c.n + 4, (c.r + 63) / 64);
        if constexpr (Hash)
            ht.reserve(cap);
        else
            d.reserve(cap);
    }
    auto pos(P id) {
        return lower_bound(d.begin(), d.end(), id, [](auto a, P b) { return a.id > b; });
    }
    T *find(P id, bool add) {
        if constexpr (Hash) {
            auto t = ht.find(id);
            if (t != ht.end())
                return t->second;
            if (!add)
                return nullptr;
            auto x = pool.take();
#ifdef L2_PROFILE
            auto old = ht.capacity();
#endif
            ht.emplace(id, x);
            order.emplace(id, x);
            COUNT(++ctr.leaves; ctr.rehash += old != ht.capacity());
            return x;
        } else {
            if (auto x = cache.probe(id))
                return x;
            auto i = pos(id);
            if (i == d.end() || i->id != id) {
                if (!add)
                    return nullptr;
                COUNT(ctr.moved += (d.end() - i) * sizeof(Entry); ++ctr.leaves);
                i = d.insert(i, Entry{id, pool.take()});
            }
            cache.put(id, i->x);
            return i->x;
        }
    }
    Q get(P p) {
        auto a = find(p / 64, false);
        return a ? a->get(p % 64) : 0;
    }
    void set(P p, Q q) {
        P id = p / 64;
        auto a = find(id, q != 0);
        if (!a)
            return;
        a->set(p % 64, q);
        if (!q && a->empty()) {
            if constexpr (Hash) {
                order.erase(id);
                ht.erase(id);
            } else {
                cache.forget(id);
                auto i = pos(id);
                COUNT(ctr.moved += (d.end() - i - 1) * sizeof(Entry));
                d.erase(i);
            }
            pool.give(a);
            COUNT(++ctr.emptied);
        }
    }
    P top(L *out, P k) {
        P n = 0;
        if constexpr (Hash) {
            for (auto &[id, x] : order) {
                n += x->emit(id * 64, out + n, k - n);
                if (n == k)
                    break;
            }
        } else {
            for (auto i = d.rbegin(); i != d.rend(); ++i) {
                n += i->x->emit(i->id * 64, out + n, k - n);
                if (n == k)
                    break;
            }
        }
        return n;
    }
};

// ---- 4. Grouped scans and inline singletons (Q, R, S) ----

// Same backing layout and writes as E. Enumerate all active leaf words
// in a 4096-tick group from one register before asking for the next group.
struct DenseStream : Dense {
    using Dense::Dense;
    P top(L *out, P k) {
        if (bm.a.size() < 2)
            return Dense::top(out, k);
        P n = 0;
        for (P child = bm.next(0, 1); child != nil; child = bm.next((child | 63) + 1, 1)) {
            P group = child / 64;
            for (U mask = bm.a[1][group]; mask; mask &= mask - 1) {
                P j = group * 64 + countr_zero(mask);
                for (U bits = bm.a[0][j]; bits; bits &= bits - 1) {
                    P p = j * 64 + countr_zero(bits);
                    out[n++] = {p, q[p]};
                    if (n == k)
                        return n;
                }
            }
        }
        return n;
    }
};
// One 16-byte directory entry per 64 ticks. Empty or singleton groups have
// no external quantity storage. With 2+ prices the payload lives in the pool.
struct InlinePage {
    struct Block {
        Q v[64];
    };
    struct Entry {
        U bits = 0;
        union {
            Q one = 0;
            Block *ptr;
        };
        bool single() const { return has_single_bit(bits); }
    };
    vector<Entry> d;
    Summary bm;
    Pool<Block> pool;
    InlinePage(Config c) : d((c.r + 63) / 64), bm(P(d.size())) {}
    Q get(P p) {
        auto &e = d[p / 64];
        P i = p % 64;
        if (!(e.bits & (1ull << i)))
            return 0;
        return e.single() ? e.one : e.ptr->v[i];
    }
    void set(P p, Q x) {
        P j = p / 64, i = p % 64;
        auto &e = d[j];
        U m = 1ull << i;
        if (!e.bits) {
            if (x) {
                e.bits = m;
                e.one = x;
                bm.set(j, true);
                COUNT(++ctr.leaves);
            }
        } else if (e.bits == m) {
            e.one = x;
            if (!x) {
                e.bits = 0;
                bm.set(j, false);
                COUNT(++ctr.emptied);
            }
        } else if (e.single()) {
            if (!x)
                return;
            Block *b = pool.take();
            b->v[countr_zero(e.bits)] = e.one;
            b->v[i] = x;
            e.bits |= m;
            e.ptr = b;
            COUNT(++ctr.up);
        } else if (x) {
            e.ptr->v[i] = x;
            e.bits |= m;
        } else {
            e.bits &= ~m;
            if (e.single()) {
                auto b = e.ptr;
                e.one = b->v[countr_zero(e.bits)];
                pool.give(b);
                COUNT(++ctr.down);
            }
        }
    }
    P top(L *out, P k) {
        P n = 0;
        for (P j = bm.next(0); j != nil; j = bm.next(j + 1)) {
            auto &e = d[j];
            if (e.single()) {
                out[n++] = {j * 64 + P(countr_zero(e.bits)), e.one};
                if (n == k)
                    return n;
            } else
                for (U w = e.bits; w; w &= w - 1) {
                    P i = countr_zero(w);
                    out[n++] = {j * 64 + i, e.ptr->v[i]};
                    if (n == k)
                        return n;
                }
        }
        return n;
    }
};
// InlinePage with leaf groups enumerated by a register-resident bit mask.
struct InlineStream : InlinePage {
    using InlinePage::InlinePage;
    P top(L *out, P k) {
        P n = 0;
        for (P first = bm.next(0); first != nil; first = bm.next((first | 63) + 1)) {
            P group = first / 64;
            for (U m = bm.a[0][group]; m; m &= m - 1) {
                P j = group * 64 + countr_zero(m);
                auto &e = d[j];
                if (e.single()) {
                    out[n++] = {j * 64 + P(countr_zero(e.bits)), e.one};
                    if (n == k)
                        return n;
                } else
                    for (U w = e.bits; w; w &= w - 1) {
                        P i = countr_zero(w);
                        out[n++] = {j * 64 + i, e.ptr->v[i]};
                        if (n == k)
                            return n;
                    }
            }
        }
        return n;
    }
};

// ---- 5. Bitmap + packed quantities (DP, DPH, H8, H16) ----

// Each bin owns chunks of 64 fixed-capacity payloads. Reuse the first slot
// of a returned payload for its free link. Allocations count toward peak.
struct Bin {
    vector<unique_ptr<Q[]>> chunks;
    Q *free_head = nullptr;
    P used = 0;
    Q *take(P capacity) {
        if (free_head) {
            auto p = free_head;
            memcpy(&free_head, p, sizeof(free_head));
            return p;
        }
        if (used % 64 == 0)
            chunks.push_back(make_unique<Q[]>(64 * capacity));
        return chunks.back().get() + capacity * (used++ % 64);
    }
    void give(Q *p) {
        memcpy(p, &free_head, sizeof(free_head));
        free_head = p;
    }
};
static_assert(sizeof(Q) == sizeof(uintptr_t) && sizeof(Q *) == 8 && alignof(Q) >= 2);
struct Extra {
    U ranks = 0, shifts = 0, copied = 0, resized = 0, toDense = 0, toPacked = 0;
};
inline Extra metrics;
// H=0: pure bitmap + packed array (capacity = bit_ceil(nonempty count)).
// H=8 or 16: fixed H packed slots, direct indexing above H. Return when
// occupancy drops to H/2 to avoid thrashing on alternating H and H+1.
// Slots are valid iff their bit is set. Unused dense cells may be stale.
// Lazy=true: still packed at every size. Store log2(capacity) in low
// pointer bits and shrink only down to half capacity at 25% utilization.
template <P H, bool Lazy = false> struct Packed {
    static_assert(H == 0 || H == 8 || H == 16);
    static_assert(!Lazy || (!H && alignof(Q) >= 8));
    struct Entry {
        U bits = 0;
        uintptr_t data = 0; // one int64 quantity OR tagged pointer to a bin payload
        bool direct() const { return H != 0 && (data & 1u); }
        Q *ptr() const { return reinterpret_cast<Q *>(data & ~uintptr_t{Lazy ? 7 : 1}); }
        void bind(Q *p, bool dense = false) {
            data = reinterpret_cast<uintptr_t>(p) | uintptr_t(dense);
        }
        void packed(Q *p, P cap) {
            data = reinterpret_cast<uintptr_t>(p);
            if constexpr (Lazy)
                data |= uintptr_t(countr_zero(cap));
        }
        P cap() const { return P(1) << (data & 7); }
    };
    static_assert(sizeof(Entry) == 16);
    vector<Entry> d;
    Summary bm;
    array<Bin, 6> bins; // 2,4,8,16,32,64
    Packed(Config c) : d((c.r + 63) / 64), bm(P(d.size())) {}
    Q *take(P cap) { return bins[countr_zero(cap) - 1].take(cap); }
    void give(Q *p, P cap) { bins[countr_zero(cap) - 1].give(p); }
    static P capacity(P n) { return H ? H : bit_ceil(n); }
    static P rank(U bits, U mask) {
        COUNT(++metrics.ranks);
        return popcount(bits & (mask - 1));
    }
    Q get(P p) const {
        auto &e = d[p / 64];
        P i = p % 64;
        U m = 1ull << i;
        if (!(e.bits & m))
            return 0;
        if (e.bits == m)
            return Q(e.data);
        return e.ptr()[e.direct() ? i : rank(e.bits, m)];
    }
    // In-place moves and cross-payload copies are counted separately.
    static void shift(Q *dst, const Q *src, P count) {
        if (count) {
            memmove(dst, src, count * sizeof(Q));
            COUNT(metrics.shifts += count * 8);
        }
    }
    static void copyq(Q *dst, const Q *src, P count) {
        if (count) {
            memcpy(dst, src, count * sizeof(Q));
            COUNT(metrics.copied += count * 8);
        }
    }
    void set(P p, Q x) {
        P j = p / 64, i = p % 64;
        auto &e = d[j];
        U m = 1ull << i, w = e.bits;
        if (!w) {
            if (x) {
                e.bits = m;
                e.data = uintptr_t(x);
                bm.set(j, true);
                COUNT(++ctr.leaves);
            }
            return;
        }
        if (w == m) {
            e.data = uintptr_t(x);
            if (!x) {
                e.bits = 0;
                bm.set(j, false);
                COUNT(++ctr.emptied);
            }
            return;
        }
        if (has_single_bit(w)) {
            if (!x)
                return;
            Q *b = take(capacity(2));
            P pos = w < m;
            b[pos] = x;
            b[1 - pos] = Q(e.data);
            e.bits = w | m;
            e.packed(b, capacity(2));
            COUNT(++ctr.up; metrics.copied += 8);
            return;
        }
        Q *a = e.ptr();
        if constexpr (H) {
            if (e.direct()) {
                if (x) {
                    a[i] = x;
                    e.bits = w | m;
                    return;
                }
                if (!(w & m))
                    return;
                U after = w ^ m;
                if (P(popcount(after)) <= H / 2) {
                    Q *b = take(H);
                    P z = 0;
                    for (U r = after; r; r &= r - 1)
                        b[z++] = a[countr_zero(r)];
                    give(a, 64);
                    e.bind(b);
                    COUNT(++metrics.toPacked; metrics.copied += 8 * z);
                }
                e.bits = after;
                return;
            }
        }
        if (w & m) {
            P pos = rank(w, m);
            if (x) {
                a[pos] = x;
                return;
            }
            P n = popcount(w);
            U after = w ^ m;
            if (n == 2) {
                Q last = a[1 - pos];
                give(a, Lazy ? e.cap() : capacity(2));
                e.data = uintptr_t(last);
                COUNT(++ctr.down; metrics.copied += 8);
            } else if (Lazy && (n - 1) * 4 <= e.cap()) {
                P cap = e.cap();
                Q *b = take(cap / 2);
                copyq(b, a, pos);
                copyq(b + pos, a + pos + 1, n - pos - 1);
                give(a, cap);
                e.packed(b, cap / 2);
                COUNT(++metrics.resized);
            } else if (!H && !Lazy && has_single_bit(n - 1)) {
                Q *b = take(n - 1);
                copyq(b, a, pos);
                copyq(b + pos, a + pos + 1, n - pos - 1);
                give(a, (n - 1) * 2);
                e.bind(b);
                COUNT(++metrics.resized);
            } else
                shift(a + pos, a + pos + 1, n - pos - 1);
            e.bits = after;
            return;
        }
        if (!x)
            return;
        P n = popcount(w);
        if constexpr (H) {
            if (n == H) {
                Q *b = take(64);
                P z = 0;
                for (U left = w; left; left &= left - 1)
                    b[countr_zero(left)] = a[z++];
                b[i] = x;
                give(a, H);
                e.bind(b, true);
                e.bits = w | m;
                COUNT(++metrics.toDense; metrics.copied += 8 * n);
                return;
            }
        }
        P pos = rank(w, m);
        if (!H && (Lazy ? n == e.cap() : has_single_bit(n))) {
            Q *b = take(n * 2);
            copyq(b, a, pos);
            copyq(b + pos + 1, a + pos, n - pos);
            give(a, n);
            a = b;
            e.packed(b, n * 2);
            COUNT(++metrics.resized);
        } else
            shift(a + pos + 1, a + pos, n - pos);
        a[pos] = x;
        e.bits = w | m;
    }
    // Same summary scan as S. A packed leaf needs one sequential read per level.
    P top(L *out, P k) const {
        P n = 0;
        for (P first = bm.next(0); first != nil; first = bm.next((first | 63) + 1)) {
            P group = first / 64;
            for (U mask = bm.a[0][group]; mask; mask &= mask - 1) {
                P j = group * 64 + countr_zero(mask);
                auto &e = d[j];
                U w = e.bits;
                if (has_single_bit(w)) {
                    out[n++] = {j * 64 + P(countr_zero(w)), Q(e.data)};
                    if (n == k)
                        return n;
                } else {
                    Q *a = e.ptr();
                    P pos = 0;
                    bool direct = e.direct();
                    for (; w; w &= w - 1) {
                        P i = countr_zero(w);
                        out[n++] = {j * 64 + i, a[direct ? i : pos++]};
                        if (n == k)
                            return n;
                    }
                }
            }
        }
        return n;
    }
};

// ---- 6. Synthetic, seeded workloads ----

struct Scenario {
    string name;
    P n, r;
    // layout: 0 stratified, 1 one per 128, 4/16/32 clustered; 2 uniform, 3 dense front.
    P layout = 0, hot = 90, warm = 9, churn = 20;
    string kind = "mix";
    P param = 0, books = 1;
};
struct Event {
    P p, book;
    Q q;
};
struct Trace {
    Scenario s;
    vector<L> init;
    vector<Event> ev;
    vector<vector<L>> endbooks;
    P warmup = 0;
    U mod = 0, add = 0, del = 0;
    Config cfg() const { return {s.n, s.r}; }
};
static vector<P> layout(Scenario s, mt19937_64 &g) {
    vector<P> a(s.n);
    if (s.layout == 2) {
        set<P> t;
        while (t.size() < s.n)
            t.insert(g() % s.r);
        copy(t.begin(), t.end(), a.begin());
        return a;
    }
    for (P i = 0; i < s.n; ++i) {
        if (s.layout >= 1000) {
            // Same number of live prices and same range for all occupancies.
            // One occupied 64-tick bucket in each group of 2*b buckets.
            P b = s.layout - 1000, group = i / b, first = group * (2 * b);
            P width = min(2 * b, s.r / 64 - first);
            P j = first + P((U(group) * 2654435761u + 17) % width);
            P lo = (i % b) * 64 / b, hi = (i % b + 1) * 64 / b;
            a[i] = j * 64 + lo + P(g() % (hi - lo));
        } else if (s.layout == 3)
            a[i] = i < 256 ? i * 2 : 512 + P(U(i - 256) * (s.r - 512) / (s.n - 256));
        else if (s.layout) {
            auto b = s.layout;
            a[i] = (i / b) * (128 * b) + (i % b) * (64 / b) + P(g() % (64 / b));
        } else {
            P lo = U(i) * s.r / s.n, hi = U(i + 1) * s.r / s.n;
            a[i] = lo + g() % (hi - lo);
        }
    }
    return a;
}
static Trace build(Scenario s, P total, P seed) {
    Trace t;
    t.s = s;
    mt19937_64 rng(seed);
    auto a = layout(s, rng);
    if (s.kind == "trend" || s.kind == "gap") {
        P start = s.kind == "gap" ? s.param : 0;
        for (P i = 0; i < s.n; i++)
            a[i] = start + i * 2;
    }
    for (P i = 0; i < s.n; i++) {
        if (a[i] >= s.r || (i && a[i] <= a[i - 1]))
            throw runtime_error("invalid initial layout");
        t.init.push_back({a[i], Q(i + 1)});
    }
    vector<vector<L>> live(s.books, t.init);
    if (s.kind == "burst")
        t.warmup = 0;
    else
        t.warmup = min<P>(20000, total / 5) / 2 * 2;
    t.ev.reserve(size_t(total) + t.warmup + 2 * s.param * (s.kind == "sweep"));
    auto send = [&](P b, P i, P p, Q q) {
        auto &l = live[b][i];
        if (!q && !l.q)
            throw runtime_error("double erase");
        if (t.ev.size() >= t.warmup) {
            if (!q)
                ++t.del;
            else if (!l.q)
                ++t.add;
            else
                ++t.mod;
        }
        t.ev.push_back({p, b, q});
        l = {p, q};
    };
    auto qty = [&]() { return Q(2000001 + rng() % 2000000000); };
    auto rank = [&]() -> P {
        P m = rng() % 100;
        if (s.name == "W1" && m == 99)
            return rng() % 10 ? 10 + rng() % 100 : 110 + rng() % (s.n - 110);
        if (s.kind == "uniform")
            return rng() % s.n;
        if (s.kind == "zipf")
            return min<P>(s.n - 1, P(exp((rng() % 1000000) / 1000000. * log(double(s.n) + 1))) - 1);
        if (s.kind == "fixed")
            return min(s.n - 1, s.param);
        if (s.kind == "flip")
            return rng() % 10 < 7 ? (rng() % 8) : (8 + rng() % 103);
        if (m < s.hot || s.n <= 10)
            return rng() % min(10u, s.n);
        if (m < s.hot + s.warm || s.n <= 110)
            return 10 + rng() % (min(110u, s.n) - 10);
        return 110 + rng() % (s.n - 110);
    };
    // Draw quantity before price explicitly, matching the original GCC build.
    auto fresh = [&](P i, P old) -> P {
        if (s.layout >= 1000) {
            P b = s.layout - 1000, lo = (i % b) * 64 / b, hi = (i % b + 1) * 64 / b;
            U random = rng();
            if (hi == lo + 1)
                return old;
            return (old / 64) * 64 + lo + ((old % 64 - lo) + 1 + random % (hi - lo - 1)) % (hi - lo);
        }
        if (s.layout == 0 && s.kind != "flip") {
            P lo = U(i) * s.r / s.n, hi = U(i + 1) * s.r / s.n;
            if (hi > lo + 1)
                return lo + (old - lo + 1 + rng() % (hi - lo - 1)) % (hi - lo);
        }
        if (s.layout == 1 || s.layout == 4 || s.layout == 16 || s.layout == 32) {
            P span = 64 / s.layout;
            return (old / span) * span + ((old % span) + 1 + rng() % (span - 1)) % span;
        }
        return old;
    };
    vector<uint8_t> occupied;
    if (s.kind == "wander") {
        occupied.resize(s.r);
        for (auto p : a)
            occupied[p] = 1;
    }
    P head = 0, last = a.back();
    while (t.ev.size() < total + t.warmup) {
        P b = rng() % s.books;
        auto &v = live[b];
        if (s.kind == "wander") {
            P i = rng() % s.n, p = v[i].p;
            if (rng() % 3 == 0)
                send(b, i, p, qty());
            else {
                P dst;
                do {
                    dst = rng() % s.r;
                } while (occupied[dst]);
                occupied[p] = 0;
                occupied[dst] = 1;
                send(b, i, p, 0);
                send(b, i, dst, qty());
            }
        } else if (s.kind == "burst") {
            for (P j = 0; j < s.param; j += 2) {
                P i = s.hot == 100 ? rng() % 10 : 110 + rng() % (s.n - 110);
                P p = v[i].p;
                Q q = v[i].q;
                send(b, i, p, 0);
                send(b, i, p, q);
            }
            send(b, 0, v[0].p, qty());
        } else if (s.kind == "sweep") {
            for (P i = 0; i < s.param; i++)
                send(b, i, v[i].p, 0);
            for (P i = s.param; i--;)
                send(b, i, v[i].p, qty());
        } else if (s.kind == "trend") {
            send(b, head, v[head].p, 0);
            last += 2;
            if (last >= s.r)
                throw runtime_error("trend range");
            send(b, head, last, qty());
            head = (head + 1) % s.n;
        } else if (s.kind == "gap") {
            P gap = s.param;
            send(b, 0, v[0].p, 0);
            send(b, 0, 0, qty());
            send(b, 0, 0, 0);
            send(b, 0, gap, qty());
        } else if (s.kind == "delayed") {
            // Randomize the order of reinsertion. Up to 64 simultaneous holes.
            vector<P> holes;
            for (P m = 0; m < 64; ++m) {
                P i;
                do {
                    i = rng() % s.n;
                } while (!v[i].q);
                send(b, i, v[i].p, 0);
                holes.push_back(i);
            }
            shuffle(holes.begin(), holes.end(), rng);
            for (P i : holes) {
                Q x = qty();
                send(b, i, fresh(i, v[i].p), x);
            }
        } else if (s.kind == "flip") {
            for (P i = 0; i < 6; i++)
                send(b, i, v[i].p, 0);
            for (P i = 0; i < 6; i++)
                send(b, i, v[i].p, qty());
        } else {
            P i = rank(), p = v[i].p;
            if (rng() % (200 - s.churn) < s.churn) {
                send(b, i, p, 0);
                Q x = qty();
                send(b, i, fresh(i, p), x);
            } else
                send(b, i, p, qty());
        }
    }
    for (auto &v : live) {
        if (s.kind == "wander")
            sort(v.begin(), v.end(), [](auto x, auto y) { return x.p < y.p; });
        if (head)
            rotate(v.begin(), v.begin() + head, v.end());
        for (P i = 0; i < v.size(); i++)
            if (!v[i].q || (i && v[i].p <= v[i - 1].p))
                throw runtime_error("end state");
    }
    t.endbooks = move(live);
    return t;
}
// Trace labels are stable across machines. All level counts are per side.
static vector<Scenario> scenarios() {
    vector<Scenario> v{{"S1", 10, 32},
                       {"S2", 100, 256},
                       {"S3", 1000, 2048},
                       {"S4", 10000, 20000},
                       {"S5", 10000, 100000},
                       {"S6", 10000, 1000000},
                       {"S7", 10000, 10000000},
                       {"S8", 100000, 200000},
                       {"S9", 100000, 10000000},
                       {"S10", 1000000, 2000000},
                       {"S11", 1000000, 100000000},
                       {"S12", 100000, 1000000000},
                       {"sparse", 10000, 1280000, 1},
                       {"sparse80", 10000, 1280000, 1, 11, 9, 80},
                       {"coldOnly", 10000, 1280000, 1, 0, 0, 100},
                       {"dense80", 10000, 20000, 0, 11, 9, 80},
                       {"cluster4", 10000, 1280000, 4, 11, 9, 80},
                       {"cluster16", 10000, 1280000, 16, 11, 9, 80},
                       {"cluster32", 10000, 1280000, 32, 11, 9, 80},
                       {"cluster", 10000, 1280000, 32},
                       {"random", 10000, 1280000, 2},
                       {"center", 10000, 1280000, 3},
                       {"rndMod", 10000, 1280000, 1, 0, 0, 0, "uniform"},
                       {"bigMod", 1000000, 100000000, 0, 0, 0, 0, "uniform"},
                       {"U1", 10000, 1280000, 1, 90, 9, 0},
                       {"U2", 10000, 1280000, 1, 90, 9, 2},
                       {"U4", 10000, 1280000, 1, 90, 9, 50},
                       {"U5", 10000, 1280000, 1, 90, 9, 90},
                       {"U6", 10000, 1280000, 1, 90, 9, 100},
                       {"W1", 10000, 1280000, 1, 99, 1, 20},
                       {"W3", 10000, 1280000, 1, 70, 20, 20},
                       {"W4", 10000, 1280000, 1, 40, 30, 20},
                       {"W5", 10000, 1280000, 1, 10, 10, 20},
                       {"uniform", 10000, 1280000, 1, 0, 0, 20, "uniform"},
                       {"zipf", 10000, 1280000, 1, 0, 0, 20, "zipf"},
                       {"mid", 10000, 1280000, 1, 0, 0, 100, "fixed", 5000},
                       {"worst", 10000, 1280000, 1, 0, 0, 100, "fixed", 9999},
                       {"best", 10000, 1280000, 1, 0, 0, 100, "fixed", 0},
                       {"modBest", 10000, 1280000, 1, 0, 0, 0, "fixed", 0},
                       {"modMid", 10000, 1280000, 1, 0, 0, 0, "fixed", 5000},
                       {"delayed", 10000, 1280000, 1, 0, 0, 100, "delayed"},
                       {"trend", 10000, 4000000, 0, 0, 0, 100, "trend"},
                       {"flip", 10000, 64000, 0, 0, 0, 100, "flip"}};
    for (P n : {10, 50, 100, 500, 1000})
        v.push_back({"sweep" + to_string(n), 10000, 1280000, 1, 0, 0, 100, "sweep", n});
    for (P n : {100, 1000, 10000, 100000})
        v.push_back({"gap" + to_string(n), 10000, 200000, 0, 0, 0, 100, "gap", n});
    for (P n : {2, 10, 100, 1000, 10000})
        for (P h : {0, 100})
            v.push_back(
                {string(h ? "hot" : "burst") + to_string(n), 10000, 1280000, 1, h, 0, 100, "burst", n});
    for (P n : {1, 8, 32, 128, 512})
        v.push_back({"multi" + to_string(n), 1000, 128000, 1, 90, 9, 20, "mix", 0, n});
    for (P b : {1, 2, 3, 4, 5, 8, 9, 16, 17, 32, 33, 64}) {
        string label = to_string(b);
        v.push_back({"occ" + label, 10000, 1280000, 1000 + b, 90, 9, 20});
        v.push_back({"cold" + label, 10000, 1280000, 1000 + b, 11, 9, 80});
        v.push_back({"mod" + label, 10000, 1280000, 1000 + b, 0, 0, 0, "uniform"});
        v.push_back({"sweepB" + label, 10000, 1280000, 1000 + b, 0, 0, 100, "sweep", 500});
        v.push_back({"burstB" + label, 10000, 1280000, 1000 + b, 0, 0, 100, "burst", 100});
        v.push_back({"multiB" + label, 1000, 128000, 1000 + b, 90, 9, 20, "mix", 0, 512});
        v.push_back({"largeB" + label, 1000000, 128000000, 1000 + b, 90, 9, 20});
    }
    for (P b : {2, 4, 8, 16, 32})
        v.push_back({"wander" + to_string(b), 10000, 640000 / b, 2, 0, 0, 80, "wander"});
    return v;
}
// Fingerprint inputs only. Excluded from all timers and memory baselines.
static U trace_id(const Trace &t) {
    U h = 14695981039346656037ull;
    auto mix = [&](U x) {
        h ^= x;
        h *= 1099511628211ull;
    };
    mix(t.s.r);
    mix(t.s.books);
    mix(t.warmup);
    for (auto l : t.init) {
        mix(l.p);
        mix(l.q);
    }
    for (auto e : t.ev) {
        mix(e.book);
        mix(e.p);
        mix(e.q);
    }
    return h;
}

// ---- 7. Instrumentation and CPU affinity ----

// L2_PROFILE is a separate program; counter paths never run in timed builds.
#ifdef L2_PROFILE
static size_t live_bytes, peak_bytes, calls;
static void *counted(size_t n, size_t align) {
    if (n > numeric_limits<size_t>::max() - align - 2 * sizeof(size_t))
        throw bad_alloc();
    void *raw = malloc(n + align + 2 * sizeof(size_t));
    if (!raw)
        throw bad_alloc();
    auto p = (size_t *)((size_t(raw) + align - 1 + 2 * sizeof(size_t)) & ~(align - 1));
    p[-2] = size_t(raw);
    p[-1] = n;
    live_bytes += n;
    peak_bytes = max(peak_bytes, live_bytes);
    calls++;
    return p;
}
static void release(void *p) noexcept {
    if (p) {
        live_bytes -= ((size_t *)p)[-1];
        free((void *)((size_t *)p)[-2]);
    }
}
void *operator new(size_t n) {
    return counted(n, alignof(max_align_t));
}
void *operator new[](size_t n) {
    return ::operator new(n);
}
void *operator new(size_t n, align_val_t a) {
    return counted(n, size_t(a));
}
void *operator new[](size_t n, align_val_t a) {
    return ::operator new(n, a);
}
void operator delete(void *p) noexcept {
    release(p);
}
void operator delete[](void *p) noexcept {
    release(p);
}
void operator delete(void *p, size_t) noexcept {
    release(p);
}
void operator delete[](void *p, size_t) noexcept {
    release(p);
}
void operator delete(void *p, align_val_t) noexcept {
    release(p);
}
void operator delete[](void *p, align_val_t) noexcept {
    release(p);
}
void operator delete(void *p, size_t, align_val_t) noexcept {
    release(p);
}
void operator delete[](void *p, size_t, align_val_t) noexcept {
    release(p);
}
static U rss() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pm{};
    return GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm)) ? pm.WorkingSetSize : 0;
#else
    ifstream in("/proc/self/statm");
    U v = 0, r = 0;
    in >> v >> r;
    return r * sysconf(_SC_PAGESIZE);
#endif
}
#endif

template <class T> static T number(string_view s, T lo, T hi) {
    T x{};
    auto [p, ec] = from_chars(s.data(), s.data() + s.size(), x);
    if (ec != errc{} || p != s.data() + s.size() || x < lo || x > hi)
        throw invalid_argument("numeric argument out of range: " + string(s));
    return x;
}
static void pin() {
    const char *requested = getenv("L2_CPU");
    int cpu = -1;
#ifdef _WIN32
    DWORD_PTR allowed = 0, system_mask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system_mask) || !allowed)
        throw runtime_error("cannot read CPU affinity");
    if (requested)
        cpu = number<int>(requested, 0, int(sizeof(allowed) * 8 - 1));
    else
        cpu = (allowed & 4) ? 2 : countr_zero(allowed);
    bool pinned = (allowed & (DWORD_PTR(1) << cpu)) &&
                  SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu);
#else
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
        throw runtime_error("sched_getaffinity failed");
    if (requested)
        cpu = number<int>(requested, 0, CPU_SETSIZE - 1);
    else if (CPU_ISSET(2, &allowed))
        cpu = 2;
    else
        for (int i = 0; i < CPU_SETSIZE; ++i)
            if (CPU_ISSET(i, &allowed)) {
                cpu = i;
                break;
            }
    cpu_set_t cp;
    CPU_ZERO(&cp);
    if (cpu < 0 || !CPU_ISSET(cpu, &allowed))
        throw runtime_error("L2_CPU is outside the allowed CPU set");
    CPU_SET(cpu, &cp);
    bool pinned = !sched_setaffinity(0, sizeof(cp), &cp);
#endif
    if (!pinned)
        throw runtime_error("affinity failed, set L2_CPU to an allowed logical CPU");
    cerr << "cpu=" << cpu << " compiler=" << __VERSION__ << '\n';
}
#ifndef L2_PROFILE
static double ghz = 1;
static inline U tick() {
    unsigned aux;
    asm volatile("" ::: "memory");
    U x = __rdtscp(&aux);
    _mm_lfence();
    asm volatile("" ::: "memory");
    return x;
}

static void timer() {
    unsigned a0, b0, c0, d0;
    if (!__get_cpuid(0x80000001, &a0, &b0, &c0, &d0) || !(d0 & (1u << 27)))
        throw runtime_error("RDTSCP is required for timing");
    if (!__get_cpuid(0x80000007, &a0, &b0, &c0, &d0) || !(d0 & (1u << 8)))
        cerr << "warning: invariant TSC not advertised, validate clock stability\n";
    auto start = chrono::steady_clock::now();
    auto a = tick();
    this_thread::sleep_for(chrono::milliseconds(100));
    auto b = tick();
    auto stop = chrono::steady_clock::now();
    ghz = (b - a) / chrono::duration<double, nano>(stop - start).count();
    vector<P> ns(100000);
    for (auto &x : ns) {
        auto u = tick();
        x = tick() - u;
    }
    sort(ns.begin(), ns.end());
    cerr << "tsc_GHz=" << ghz << " empty_ns p50=" << ns[50000] / ghz << " p99=" << ns[99000] / ghz
         << " p999=" << ns[99900] / ghz << "\n";
}
static U part(vector<P> &v, double f) {
    return v.empty() ? 0 : v[size_t(ceil(f * v.size())) - 1];
}
static void dist(vector<P> &v) {
    sort(v.begin(), v.end());
    for (double f : {.50, .90, .99, .999, .9999, 1.})
        cout << ',' << part(v, f) / ghz;
}
#endif

// ---- 8. Validation, replay and measurement ----

// Deterministic transition and rank tests. The normal verify target also
// runs 50k randomized updates per implementation against std::map.
template <class B> U boundary() {
    constexpr P r = 8203;
    B book({512, r});
    map<P, Q> ref;
    vector<L> tmp(514);
    U checks = 0;
    auto apply = [&](P p, Q x) {
        ++checks;
        if (x)
            ref[p] = x;
        else
            ref.erase(p);
        book.set(p, x);
        if (book.get(p) != x)
            throw logic_error("wrong changed quantity");
        for (P i = p & ~63u; i < r && i < (p & ~63u) + 64; ++i) {
            auto it = ref.find(i);
            if (book.get(i) != (it == ref.end() ? 0 : it->second))
                throw logic_error("wrong slot");
        }
        for (P k : {1, 10, 50, 100, 513}) {
            P n = book.top(tmp.data(), k);
            if (n != min<P>(k, ref.size()))
                throw logic_error("size mismatch");
            auto i = ref.begin();
            for (P j = 0; j < n; j++, i++)
                if (tmp[j] != L{i->first, i->second})
                    throw logic_error("price order");
        }
    };
    for (P p : {0, 63, 64, 4095, 4096, 8191, 8192, 8202})
        apply(p, 100 + p);
    for (P offset : {128, 4032, 4160}) {
        // Include positions at both word ends, swap every live rank out and back.
        for (P i = 0; i < 64; i++)
            apply(offset + i, 0);
        for (P n = 1; n <= 64; n++) {
            apply(offset + n - 1, 600 + n);
            for (P i = 0; i < n; i++) {
                apply(offset + i, 0);
                apply(offset + i, 0);
                apply(offset + i, Q(1ll << 48) + i);
                apply(offset + i, Q(1ll << 48) + i);
            }
        }
        for (P n = 64; n > 0; n--)
            apply(offset + n - 1, 0);
        for (P i = 64; i--;)
            apply(offset + i, 42000 + i);
        for (P i = 0; i < 64; i++)
            apply(offset + i, 0);
    }
    while (!ref.empty())
        apply(ref.begin()->first, 0);
    mt19937 g(889);
    vector<P> seq;
    for (P i = 0; i < 256; ++i)
        seq.push_back(3904 + i);
    for (int cycle = 0; cycle < 50; cycle++) {
        shuffle(seq.begin(), seq.end(), g);
        for (auto x : seq)
            apply(x, x + cycle + 1);
        shuffle(seq.begin(), seq.end(), g);
        for (auto x : seq)
            apply(x, 0);
    }
    return checks;
}
struct Pub {
    L buf[100];
    P n = 0;
    U writes = 0;
    template <class B> void apply(B &b, const Event &e, int k) {
        b.set(e.p, e.q);
        if (k && (k < 0 || k == 1 || n < P(k) || e.p <= buf[n - 1].p)) {
            n = b.top(buf, P(abs(k)));
            ++writes;
            asm volatile("" ::"r"(buf), "r"(n) : "memory");
        }
    }
};
static void check(bool ok, const char *msg) {
    if (!ok)
        throw runtime_error(msg);
}
template <class B> struct Replay {
    vector<unique_ptr<B>> books;
    vector<Pub> pubs;
    const Trace &t;
    int k;
    Replay(const Trace &x, int mode) : pubs(x.s.books), t(x), k(mode) {
        for (P i = 0; i < x.s.books; i++) {
            books.emplace_back(make_unique<B>(t.cfg()));
            B &b = *books.back();
            for (auto a = t.init.rbegin(); a != t.init.rend(); ++a)
                b.set(a->p, a->q);
            if (k)
                pubs[i].n = b.top(pubs[i].buf, abs(k));
        }
    }
    inline void apply(const Event &e) { pubs[e.book].apply(*books[e.book], e, k); }
    void warm() {
        for (P i = 0; i < t.warmup; i++)
            apply(t.ev[i]);
        for (auto &p : pubs)
            p.writes = 0;
    }
    U writes() const {
        U n = 0;
        for (auto &x : pubs)
            n += x.writes;
        return n;
    }
    void verify() {
        vector<L> all(t.s.n + 1);
        for (P i = 0; i < t.s.books; ++i) {
            auto &b = *books[i];
            auto &v = t.endbooks[i];
            auto &pub = pubs[i];
            P n = b.top(all.data(), t.s.n + 1);
            check(n == v.size() && equal(v.begin(), v.end(), all.begin()), "full book mismatch");
            if (k)
                check(pub.n == min<P>(v.size(), abs(k)) && equal(pub.buf, pub.buf + pub.n, v.begin()),
                      "publication mismatch");
        }
    }
};
template <class B> static void differential() {
    // Deliberately outside the timed path: empty book, absent deletes, arbitrary
    // insertions, repeated writes, bucket retirement/reuse and partial top views.
    for (P r : {130u, 1250000u}) {
        P cap = 512;
        B b({cap, r});
        A ref({cap, r});
        mt19937_64 g(4321);
        vector<P> keys;
        set<P> live;
        Pub pub[4];
        int ks[4] = {1, 10, 50, 100};
        L x[513], y[513];
        for (P i = 0; i < 25000; i++) {
            P p = (g() % 3 ? g() % r : g() % min<P>(128, r));
            Q q = g() % 9 + 1;
            if (!keys.empty() && (g() % 2 || keys.size() == cap)) {
                P j = g() % keys.size();
                p = keys[j];
                if (g() % 2 || keys.size() == cap) {
                    q = 0;
                    keys[j] = keys.back();
                    keys.pop_back();
                    live.erase(p);
                }
            } else if (!live.count(p)) {
                if (g() % 4 == 0)
                    q = 0;
                else {
                    keys.push_back(p);
                    live.insert(p);
                }
            }
            Event e{p, 0, q};
            ref.set(p, q);
            b.set(p, q);
            check(ref.get(p) == b.get(p), "point lookup");
            P d = g() % r;
            check(ref.get(d) == b.get(d), "random lookup");
            P limit = i % 511 ? 100 : 513;
            P n = ref.top(x, limit);
            check(b.top(y, limit) == n && equal(x, x + n, y), "reference top");
            for (int j = 0; j < 4; j++) {
                auto &z = pub[j];
                P k = ks[j];
                if (k == 1 || z.n < k || e.p <= z.buf[z.n - 1].p)
                    z.n = b.top(z.buf, k);
                check(z.n == min(n, k) && equal(z.buf, z.buf + z.n, x), "changed only");
            }
        }
        for (auto p : keys)
            b.set(p, 0);
        check(b.top(y, 513) == 0, "empty after drain");
    }
}
static string action;
static unsigned round_no;
static P run_seed;
static U fingerprint;
#ifndef L2_PROFILE
// K-th live price (1-based) without a top array for random access/vector,
// ordered maps, intrusive tree and dense. Other books expose prefix iteration.
static L kth(Vec &b, P rank) {
    return b.v[b.v.size() - rank];
}
template <bool H> static L kth(Tree<H> &b, P rank) {
    auto p = b.h._M_left;
    while (--rank)
        p = std::_Rb_tree_increment(p);
    auto x = static_cast<typename Tree<H>::Node *>(p);
    return {x->p, x->q};
}
template <class T> static L kth(Ordered<T> &b, P rank) {
    auto p = b.t.begin();
    while (--rank)
        ++p;
    return {p->first, p->second};
}
template <P H, P B> static L kth(Hybrid<H, B> &b, P rank) {
    P n = b.hot.v.size();
    return rank <= n ? kth(b.hot, rank) : kth(b.cold, rank - n);
}
static L kth(Dense &b, P rank) {
    for (P p = b.bm.next(0); p != nil; p = b.bm.next((p | 63) + 1)) {
        U w = b.bm.a[0][p / 64];
        P n = popcount(w);
        if (rank > n) {
            rank -= n;
            continue;
        }
#ifdef __BMI2__
        w = _pdep_u64(1ull << (rank - 1), w);
#else
        while (--rank)
            w &= w - 1;
#endif
        P price = (p & ~63u) + countr_zero(w);
        return {price, b.q[price]};
    }
    throw runtime_error("rank out of range");
}
template <class B> static L kth(B &b, P rank) {
    L out[100];
    b.top(out, rank);
    return out[rank - 1];
}
#endif
template <class B> static void run(const string &id, const Trace &t, int k) {
    if (action == "verify") {
        differential<B>();
        U steps = boundary<B>();
        cout << id << ",50000," << steps << ",PASS\n";
        return;
    }
    const auto &v = t.ev;
    size_t n = v.size() - t.warmup;
    auto prefix = [&]() {
        cout << id << ',' << t.s.name << ',' << round_no << ',' << k << ',' << n << ',' << t.s.n << ','
             << t.s.r << ',' << t.s.books << ',' << run_seed << ',' << t.warmup << ',' << hex
             << fingerprint << dec;
    };
#ifdef L2_PROFILE
    auto pre = rss();
    auto base = live_bytes;
    peak_bytes = base;
    Replay<B> a(t, k);
    auto initial = live_bytes - base;
    a.warm();
    ctr = {};
    metrics = {};
    auto before = calls;
    for (size_t i = t.warmup; i < v.size(); i++)
        a.apply(v[i]);
    auto end = live_bytes - base, peak = peak_bytes - base, allocated = calls - before, post = rss();
    prefix();
    cout << ',' << initial << ',' << end << ',' << peak << ',' << pre << ',' << post << ',' << allocated
         << ',' << ctr.moved << ',' << ctr.leaves << ',' << ctr.emptied << ',' << ctr.probes << ','
         << ctr.hits << ',' << ctr.up << ',' << ctr.down << ',' << ctr.promote << ',' << ctr.words
         << ',' << ctr.rehash << ',' << a.writes() << ',' << metrics.ranks << ',' << metrics.shifts
         << ',' << metrics.copied << ',' << metrics.resized << ',' << metrics.toDense << ','
         << metrics.toPacked << '\n';
    a.verify();
#else
    if (action == "query" || action == "kth") {
        Replay<B> a(t, 0);
        auto &b = *a.books[0];
        L out[100];
        U sum = 0;
        if (k != 0) {
            P len = b.top(out, abs(k));
            check(len == min<P>(abs(k), t.init.size()) && equal(out, out + len, t.init.begin()),
                  "query mismatch");
        }
        if (action == "kth") {
            check(k > 0 && P(k) <= t.s.n, "invalid rank");
            for (int j = 1; j <= k; j++)
                check(kth(b, j) == t.init[j - 1], "Kth mismatch");
        }
        for (size_t i = 0; i < t.warmup; i++) {
            if (action == "kth") {
                auto z = kth(b, 1 + v[i].p % k);
                sum += z.p + z.q;
            } else if (!k)
                sum += b.get(v[i].p);
            else {
                auto size = b.top(out, abs(k));
                asm volatile("" ::"r"(out) : "memory");
                sum += out[size - 1].q;
            }
        }
        auto start = tick();
        if (action == "kth")
            for (size_t i = t.warmup; i < v.size(); i++) {
                P j = 1 + v[i].p % k;
                L z = kth(b, j);
                sum += z.q + z.p;
                asm volatile("" ::: "memory");
            }
        else if (k == 0)
            for (size_t i = t.warmup; i < v.size(); i++)
                sum += b.get(v[i].p);
        else
            for (size_t i = t.warmup; i < v.size(); i++) {
                auto size = b.top(out, abs(k));
                asm volatile("" ::"r"(out) : "memory");
                sum += out[size - 1].q;
            }
        auto end = tick();
        prefix();
        cout << ',' << (end - start) / ghz / n << ',' << sum << '\n';
        return;
    }
    if (action == "burst") {
        P step = t.s.param + 1;
        check(t.warmup == 0 && n % step == 0, "invalid burst length");
        vector<P> chunks, probes;
        chunks.reserve(n / step);
        probes.reserve(n / step);
        for (int mode = 0; mode < 2; mode++) {
            Replay<B> a(t, k);
            for (size_t i = 0; i < n; i += step) {
                U begin = 0;
                if (!mode)
                    begin = tick();
                for (P j = 0; j + 1 < step; j++)
                    a.apply(v[i + j]);
                if (mode)
                    begin = tick();
                a.apply(v[i + step - 1]);
                U end = tick();
                (mode ? probes : chunks).push_back(P(min<U>(end - begin, nil)));
            }
            a.verify();
        }
        prefix();
        cout << ',' << chunks.size();
        dist(chunks);
        dist(probes);
        cout << '\n';
        return;
    }
    double avg = 0;
    U pubs = 0;
    {
        Replay<B> a(t, k);
        a.warm();
        U start = tick();
        for (size_t i = t.warmup; i < v.size(); i++)
            a.apply(v[i]);
        U stop = tick();
        avg = (stop - start) / ghz / n;
        pubs = a.writes();
        a.verify();
    }
    vector<P> times(n);
    {
        Replay<B> a(t, k);
        a.warm();
        for (size_t i = t.warmup; i < v.size(); i++) {
            const auto &e = v[i];
            U start = tick();
            a.apply(e);
            U stop = tick();
            times[i - t.warmup] = P(min<U>(stop - start, nil));
        }
        check(a.writes() == pubs, "writes differ");
        a.verify();
    }
    prefix();
    cout << ',' << pubs << ',' << t.mod << ',' << t.add << ',' << t.del << ',' << avg << ','
         << 1000 / avg;
    dist(times);
    cout << '\n';
#endif
}

// ---- 9. Implementations, presets and command line ----

using Fn = void (*)(const string &, const Trace &, int);
static const map<string, Fn> impl = {{"A", run<A>},
                                     {"B", run<Vec>},
                                     {"C", run<Tree<>>},
#ifdef L2_USE_ABSL
                                     {"D", run<D>},
                                     {"N", run<Tree<true>>},
                                     {"O", run<Buckets<Leaf, 0, true>>},
#endif
                                     {"E", run<Dense>},
                                     {"F", run<Paged<>>},
                                     {"G", run<Radix<>>},
                                     {"H", run<Radix<4>>},
                                     {"I", run<Buckets<Small>>},
                                     {"J", run<Buckets<>>},
                                     {"K", run<Buckets<Leaf, 4>>},
                                     {"L", run<Buckets<Adaptive>>},
                                     {"M", run<Hybrid<>>},
                                     {"P", run<PooledMap>},
                                     {"Q", run<InlinePage>},
                                     {"R", run<DenseStream>},
                                     {"S", run<InlineStream>},
                                     {"DP", run<Packed<0>>},
                                     {"DPH", run<Packed<0, true>>},
                                     {"H8", run<Packed<8>>},
                                     {"H16", run<Packed<16>>}};
struct Plan {
    string ids, scenes;
    P events, rounds;
    string ks;
    P seed;
};
#ifdef L2_USE_ABSL
static const string base_ids = "A,B,C,D,E,F,G,H,I,J,K,L,M,N,O,P";
static const string scale_ids = "D,E,H,M,N,O,Q,R,S";
#else
static const string base_ids = "A,B,C,E,F,G,H,I,J,K,L,M,P";
static const string scale_ids = "E,H,M,Q,R,S";
#endif
static const map<string, Plan> presets = {
    {"smoke", {"all", "S1,S4,sparse", 10000, 1, "10", 130}},
    {"core", {base_ids, "S1,S2,S3,S4,S5,S6,S7,sparse,cluster", 300000, 3, "10", 130}},
    {"churn", {base_ids, "sparse80,cluster32,dense80,delayed", 40000, 3, "10", 130}},
    {"scale", {scale_ids, "S4,sparse,sparse80,cluster32,delayed,S10,S11,S12", 300000, 3, "10", 667}},
    {"packed",
     {"DP,E,H16,H8,R,S", "occ1,occ2,occ3,occ4,occ5,occ8,occ9,occ16,occ17,occ32,occ33,occ64", 300000, 3,
      "10", 190}},
    {"confirm", {"DP,DPH,S", "multiB2,multiB4,multiB8,largeB4,S11", 1000000, 5, "10", 7135}}};

static void usage() {
    cout << R"(Usage
  ./l2 --list
  ./l2 verify [all|ID,ID,...]
  ./l2 smoke|core|churn|scale|packed|confirm
  ./l2 time|query|kth|burst IDs SCENES EVENTS ROUNDS K SEED
  ./l2 time E,R,S,DP,DPH S4,sparse,cold4 300000 3 10 190
CSV lists use commas without spaces. L2_CPU selects an allowed logical CPU.
K=0 update only, 1 best, 2..100 conditional Top K, negative forces output.
query uses 0 for get, positive for Top K. kth uses ranks 1..K.
D, N and O require -DL2_USE_ABSL. See README.md before large tests.
)";
#ifdef L2_PROFILE
    cout << "Allocation build: verify, presets and time only. One round per preset.\n";
#endif
}
static vector<string> split(const string &list) {
    if (list.empty() || list.back() == ',')
        throw invalid_argument("empty CSV argument");
    istringstream s(list);
    vector<string> v;
    string a;
    while (getline(s, a, ',')) {
        if (a.empty() || find(v.begin(), v.end(), a) != v.end())
            throw invalid_argument("empty or duplicate CSV value: " + a);
        v.push_back(a);
    }
    return v;
}
static vector<string> ids_for(const string &list) {
    vector<string> ids;
    if (list == "all") {
        for (auto &[id, fn] : impl)
            ids.push_back(id);
    } else
        ids = split(list);
    for (auto &id : ids)
        if (!impl.contains(id))
            throw invalid_argument("unavailable implementation " + id +
                                   " (see --list, D/N/O require -DL2_USE_ABSL)");
    return ids;
}
static void list_all() {
    cout << "IDs";
    for (auto &[id, fn] : impl)
        cout << " " << id;
    cout << "\nscene,levels,range,books,kind,layout,hot,warm,churn,param\n";
    for (auto &s : scenarios())
        cout << s.name << ',' << s.n << ',' << s.r << ',' << s.books << ',' << s.kind << ',' << s.layout
             << ',' << s.hot << ',' << s.warm << ',' << s.churn << ',' << s.param << '\n';
}
static void csv_header() {
    cout << "id,scene,round,k,events,levels,range,books,seed,warmup,trace";
#ifdef L2_PROFILE
    cout << ",initial_B,final_B,peak_B,rss_before,rss_after,allocs,moved_B,opens,closes,probes,hits,up,"
            "down,promote,words,capacity_changes,writes,ranks,shift_B,copy_B,resizes,to_dense,to_"
            "packed\n";
#else
    if (action == "query" || action == "kth")
        cout << ",ns,checksum\n";
    else if (action == "burst")
        cout << ",pairs,group50,group90,group99,group999,group9999,groupMax,probe50,probe90,probe99,"
                "probe999,probe9999,probeMax\n";
    else
        cout << ",writes,mods,adds,deletes,ns,Mops,p50,p90,p99,p999,p9999,max\n";
#endif
}
int main(int argc, char **argv) {
    try {
        if (argc == 1 || string_view(argv[1]) == "--help") {
            usage();
            return 0;
        }
        action = argv[1];
        if (action == "--list") {
            list_all();
            return 0;
        }
        if (action == "verify") {
            check(argc <= 3, "verify [all|ID,ID,...]");
            cout << "id,random_updates,boundary_updates,result\n";
            for (auto &id : ids_for(argc == 3 ? argv[2] : "all")) {
                cerr << "checking " << id << '\n';
                impl.at(id)(id, {}, 0);
                cout.flush();
            }
            return 0;
        }
        Plan plan;
        if (presets.contains(action)) {
            check(argc == 2, "a preset takes no additional arguments");
            plan = presets.at(action);
#ifdef L2_PROFILE
            plan.rounds = 1;
            if (action == "scale")
                plan.events = 30000;
#endif
            action = "time";
        } else {
            check(argc == 8, "expected MODE IDs SCENES EVENTS ROUNDS K SEED, see --help");
            check(action == "time" || action == "query" || action == "burst" || action == "kth",
                  "unknown mode");
            plan = {argv[2],
                    argv[3],
                    number<P>(argv[4], 1, 100000000),
                    number<P>(argv[5], 1, 10000),
                    argv[6],
                    number<P>(argv[7], 0, nil)};
        }
#ifdef L2_PROFILE
        check(action == "time", "use the timing build for query, kth or burst");
#endif
        check(plan.seed <= nil - plan.rounds, "seed plus round exceeds uint32_t");
        auto ids = ids_for(plan.ids);
        auto names = split(plan.scenes);
        vector<int> ks;
        for (auto &key : split(plan.ks))
            ks.push_back(number<int>(key, -100, 100));
        const auto config = scenarios();
        map<string, Scenario> selected;
        for (auto &name : names) {
            auto it =
                find_if(config.begin(), config.end(), [&](const auto &s) { return s.name == name; });
            if (it == config.end())
                throw invalid_argument("unknown scene " + name + " (see --list)");
            check((action == "burst") == (it->kind == "burst"),
                  "burst scenes require burst mode and vice versa");
            if (action == "query" || action == "kth")
                check(it->books == 1, "static queries require a single book");
            for (auto k : ks) {
                if (action == "kth")
                    check(k > 0 && P(k) <= it->n, "rank must be 1..min(100,levels)");
                if (action == "query")
                    check(k >= 0, "query K must be non-negative");
            }
            selected.emplace(name, *it);
        }
        bool wide = getenv("L2_WIDE_DENSE") && string_view(getenv("L2_WIDE_DENSE")) == "1";
        auto skip = [&](const string &id, const Scenario &s) {
            return !wide && (id == "E" || id == "R") && U(s.r) * s.books > 120000000;
        };
        for (auto &[name, s] : selected)
            if (all_of(ids.begin(), ids.end(), [&](const auto &id) { return skip(id, s); }))
                throw runtime_error(name +
                                    " exceeds dense memory guard for every selected ID, see README.md");
        pin();
#ifndef L2_PROFILE
        timer();
#else
        cerr << "allocation counters enabled, no latency measurements\n";
#endif
        cout << fixed << setprecision(3);
        csv_header();
        for (round_no = 1; round_no <= plan.rounds; round_no++) {
            run_seed = plan.seed + round_no;
            mt19937_64 gen(run_seed);
            shuffle(names.begin(), names.end(), gen);
            for (auto &name : names) {
                const auto &sc = selected.at(name);
                cerr << "scene=" << name << " round=" << round_no << " seed=" << run_seed << '\n';
                auto t = build(sc, plan.events, run_seed);
                fingerprint = trace_id(t);
                for (int k : ks) {
                    shuffle(ids.begin(), ids.end(), gen);
                    for (const auto &id : ids) {
                        if (skip(id, sc)) {
                            cerr << "skip " << id << " (dense memory guard)\n";
                            continue;
                        }
                        impl.at(id)(id, t, k);
                        cout.flush();
                    }
                }
            }
        }
        if (!cout)
            throw runtime_error("output write failed");
        return 0;
    } catch (const exception &e) {
        cerr << "ERROR: " << e.what() << '\n';
        return 1;
    }
}

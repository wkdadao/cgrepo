// L3 market-data replay: 3 price indexes x 7 FIFO queues, one writer, one side.
// GCC / Linux x86-64, with Abseil development headers and libraries:
// g++ -std=c++20 -O3 -march=native -DNDEBUG -pthread l3_orderbook.cpp -o l3 $(pkg-config --cflags --libs absl_flat_hash_map)
// ./l3 verify   |  ./l3 smoke   |  ./l3 matrix > results.csv
// Add -DL3_PROFILE to build the separate memory/counter binary.
// No project headers, input files, Python or external data feeds required.
// Default snapshot: best 10 levels, 100 detail records TOTAL, FIFO by price.
// Prices are normalized so lower ticks have higher priority. IDs are worker-unique.
#if !defined(__x86_64__) || (!defined(__linux__) && !defined(_WIN32))
#error "Use GCC for x86-64 Linux or MinGW-w64 on x86-64 Windows"
#endif
#include <cstddef>
#include <new>
#include <type_traits>

// ========== 1. Types, synthetic event contract, snapshots and stable pools ==========
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <absl/container/flat_hash_map.h>

namespace l3 {
using U = std::uint32_t;
using Id = std::uint64_t;
using Qty = std::int64_t;
using std::string;
using std::vector;
constexpr U none = UINT32_MAX, depth = 10, max_out = 500;
inline void require(bool ok, const char *s) {
    if (!ok)
        throw std::runtime_error(s);
}
enum class Mode { Update, L2, L3, Conditional };
struct Item {
    Id id;
    Qty qty;
};
struct Row {
    Qty qty;
    U price, count, offset, written;
};
struct Snapshot {
    Id seq;
    U book, n, used;
    bool truncated;
    Row levels[depth];
    Item orders[max_out];
};
struct Op {
    enum Kind : U { Add, Cancel, Change, Fill, Replace, Refresh } kind;
    U price;
    Id id;
    Qty qty;
    Id new_id;
};
struct Msg {
    U book, end, phase, wave;
};
struct Scene {
    string name;
    U levels, range, books, hot, front, back;
};
struct Trace {
    Scene s;
    vector<Op> initial, ops;
    vector<Msg> msgs;
    U warm = 0, per_book = 0;
    Id fingerprint = 0;
};
inline Id mix(Id h, Id x) {
    return (h ^ x) * 1099511628211ULL;
}
inline Id digest(const Snapshot &s) {
    Id h = mix(mix(mix(mix(mix(1469598103934665603ULL, s.seq), s.book), s.n), s.used), s.truncated);
    for (U i = 0; i < s.n; ++i) {
        auto &r = s.levels[i];
        for (U x : {r.price, r.count, r.offset, r.written})
            h = mix(h, x);
        h = mix(h, r.qty);
    }
    for (U i = 0; i < s.used; ++i)
        h = mix(mix(h, s.orders[i].id), s.orders[i].qty);
    return h;
}
struct Metrics {
    Id created = 0, dropped = 0, moved = 0, compact = 0, blocks = 0, freed = 0, up = 0, down = 0,
       hash_growth = 0;
};
#ifdef L3_PROFILE
#define RECORD(x)                                                                                          \
    do {                                                                                                   \
        x;                                                                                                 \
    } while (false)
#else
#define RECORD(x)                                                                                          \
    do {                                                                                                   \
    } while (false)
#endif
// Stable, reusable slots. Free slots store the next free index in their own storage.
template <class T> class Fixed {
    union Slot {
        U next;
        T value;
        Slot() {}
        ~Slot() {}
    };
    std::unique_ptr<Slot[]> data;
    U cap = 0, used = 0, free = none;

  public:
    static_assert(std::is_trivially_destructible_v<T>);
    void reserve(U n) {
        cap = n;
        data.reset(new Slot[n]);
    }
    U take() {
        U i = free;
        if (i != none)
            free = data[i].next;
        else {
            require(used < cap, "order pool exhausted");
            i = used++;
        }
        ::new (static_cast<void *>(&data[i].value)) T;
        return i;
    }
    void give(U i) {
        data[i].next = free;
        free = i;
    }
    T &operator[](U i) { return data[i].value; }
    U index(const T *p) const {
        return U((reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(data.get())) / sizeof(Slot));
    }
};
// Stable slab pool for levels and queue blocks. Level vectors retain capacity on reuse.
template <class T, U N = 512> class Slab {
    vector<std::unique_ptr<T[]>> slabs;
    vector<U> free;
    U used = 0;

  public:
    U take() {
        if (!free.empty()) {
            U i = free.back();
            free.pop_back();
            return i;
        }
        if (used % N == 0)
            slabs.emplace_back(new T[N]);
        return used++;
    }
    T &operator[](U i) { return slabs[i / N][i % N]; }
    void give(U i) { free.push_back(i); }
};
} // namespace l3

// ========== 2. Price indexes: B (sorted vector), E (dense bitmap), H8 (hybrid) ==========
namespace l3 {
// Integer prices increase from best to worst. Only IDs move, never live Level objects.
struct Sorted {
    struct Pair {
        U price, level;
    };
    vector<Pair> a;
    void init(U, U n) { a.reserve(n + 4); }
    auto pos(U p) {
        return std::lower_bound(a.begin(), a.end(), p, [](Pair x, U y) { return x.price > y; });
    }
    template <class Create> U get_or_add(U p, Create make, Metrics &m) {
        auto it = pos(p);
        if (it != a.end() && it->price == p)
            return it->level;
        U i = make();
        RECORD(m.moved += (a.end() - it) * sizeof(Pair));
        a.insert(it, {p, i});
        return i;
    }
    void erase(U p, Metrics &m) {
        auto it = pos(p);
        require(it != a.end() && it->price == p, "B: missing price");
        RECORD(m.moved += (a.end() - it - 1) * sizeof(Pair));
        a.erase(it);
    }
    template <class Fn> void walk(Fn f) {
        for (auto it = a.rbegin(); it != a.rend(); ++it)
            if (!f(it->price, it->level))
                break;
    }
};
struct Summary {
    vector<vector<Id>> t;
    void init(U n) {
        do {
            n = (n + 63) / 64;
            t.emplace_back(n, 0);
        } while (n > 1);
    }
    void mark(U p, bool on) {
        for (auto &a : t) {
            Id mask = Id(1) << (p % 64);
            Id &x = a[p / 64];
            Id old = x;
            x = on ? x | mask : x & ~mask;
            if (bool(old) == bool(x))
                break;
            p /= 64;
        }
    }
    U next(U p, U k = 0) const {
        U i = p / 64;
        if (i >= t[k].size())
            return none;
        Id x = t[k][i] & (~Id(0) << (p % 64));
        if (!x) {
            if (k + 1 == t.size())
                return none;
            i = next(i + 1, k + 1);
            if (i == none)
                return none;
            x = t[k][i];
        }
        return i * 64 + std::countr_zero(x);
    }
    template <class Fn> void each(Fn f) {
        for (U p = next(0); p != none; p = next((p | 63u) + 1)) {
            for (Id bits = t[0][p / 64]; bits; bits &= bits - 1)
                if (!f((p & ~63u) + std::countr_zero(bits)))
                    return;
        }
    }
};
struct Dense {
    vector<U> a;
    Summary summary;
    void init(U range, U) {
        a.resize(range);
        summary.init(range);
    }
    template <class Create> U get_or_add(U p, Create make, Metrics &) {
        if (!a[p]) {
            a[p] = make() + 1;
            summary.mark(p, true);
        }
        return a[p] - 1;
    }
    void erase(U p, Metrics &) {
        a[p] = 0;
        summary.mark(p, false);
    }
    template <class Fn> void walk(Fn f) {
        summary.each([&](U p) { return f(p, a[p] - 1); });
    }
};
// Shared per-writer backing space, no per-book slab rounding for many small books.
struct Bins {
    template <U N> struct Bin {
        vector<std::unique_ptr<U[]>> chunks;
        vector<U *> spare;
        U left = 0;
        U *take() {
            if (!spare.empty()) {
                auto a = spare.back();
                spare.pop_back();
                return a;
            }
            if (!left) {
                chunks.emplace_back(new U[512 * N]);
                left = 512;
            }
            return chunks.back().get() + N * (--left);
        }
    };
    Bin<8> small;
    Bin<64> direct;
};
struct Packed {
    struct Entry {
        Id bits = 0;
        uintptr_t data = 0; // singleton ID or aligned pointer, low bit tags direct mode
        U *ptr() const { return reinterpret_cast<U *>(data & ~uintptr_t(1)); }
        bool full() const { return data & 1; }
        U at(U i) const {
            if (std::has_single_bit(bits))
                return U(data);
            return ptr()[full() ? i : std::popcount(bits & ((Id(1) << i) - 1))];
        }
    };
    static_assert(sizeof(Entry) == 16);
    vector<Entry> a;
    Summary summary;
    Bins *bins = nullptr;
    void init(U range, U) {
        a.resize((range + 63) / 64);
        summary.init(U(a.size()));
    }
    template <class Create> U get_or_add(U p, Create make, Metrics &m) {
        U j = p / 64, i = p % 64;
        auto &e = a[j];
        Id b = e.bits, mask = Id(1) << i;
        if (b & mask)
            return e.at(i);
        U v = make(), n = std::popcount(b);
        if (!n) {
            e.data = v;
            summary.mark(j, true);
        } else if (n == 1) {
            auto t = bins->small.take();
            t[b < mask] = v;
            t[b > mask] = U(e.data);
            e.data = reinterpret_cast<uintptr_t>(t);
        } else if (e.full())
            e.ptr()[i] = v;
        else if (n == 8) {
            auto t = bins->direct.take(), old = e.ptr();
            U k = 0;
            for (Id x = b; x; x &= x - 1)
                t[std::countr_zero(x)] = old[k++];
            t[i] = v;
            bins->small.spare.push_back(old);
            e.data = reinterpret_cast<uintptr_t>(t) | 1;
            RECORD(++m.up);
        } else {
            U r = std::popcount(b & (mask - 1));
            auto t = e.ptr();
            std::memmove(t + r + 1, t + r, (n - r) * sizeof(U));
            t[r] = v;
            RECORD(m.moved += (n - r) * sizeof(U));
        }
        e.bits = b | mask;
        return v;
    }
    void erase(U p, Metrics &m) {
        U j = p / 64;
        auto &e = a[j];
        Id mask = Id(1) << (p % 64), b = e.bits;
        require(b & mask, "H8: missing price");
        Id after = b ^ mask;
        U n = std::popcount(after);
        if (!n) {
            e.data = 0;
            summary.mark(j, false);
        } else if (e.full()) {
            if (n <= 4) {
                auto old = e.ptr(), t = bins->small.take();
                U k = 0;
                for (Id x = after; x; x &= x - 1)
                    t[k++] = old[std::countr_zero(x)];
                bins->direct.spare.push_back(old);
                e.data = reinterpret_cast<uintptr_t>(t);
                RECORD(++m.down);
            }
        } else if (n == 1) {
            auto old = e.ptr();
            e.data = old[after > mask];
            bins->small.spare.push_back(old);
        } else {
            U r = std::popcount(b & (mask - 1));
            auto t = e.ptr();
            std::memmove(t + r, t + r + 1, (n - r) * sizeof(U));
            RECORD(m.moved += (n - r) * sizeof(U));
        }
        e.bits = after;
    }
    template <class Fn> void walk(Fn f) {
        summary.each([&](U j) {
            auto &e = a[j];
            U rank = 0;
            for (Id x = e.bits; x; x &= x - 1) {
                U i = std::countr_zero(x);
                U v = std::has_single_bit(e.bits) ? U(e.data) : e.ptr()[e.full() ? i : rank++];
                if (!f(64 * j + i, v))
                    return false;
            }
            return true;
        });
    }
};
} // namespace l3

// ========== 3. FIFO: index, pointer, vector, small vector, tombstones and blocks ==========
namespace l3 {
// The hash always stores a 32-bit handle. For Q8 this encodes a block and slot.
struct Empty {};
struct Link {
    U prev, next;
};
struct Ptr {
    void *prev, *next;
};
struct Pos {
    U slot;
};
struct Indexed {
    U block, slot;
};
struct Ends {
    U first = none, last = none;
};
struct PtrEnds {
    void *first = nullptr, *last = nullptr;
};
struct Flat {
    vector<U> ids;
};
struct Small {
    U local[8];
    vector<U> overflow;
};
struct Holes {
    vector<U> ids;
    vector<Id> bits;
};

template <int Q> class Queues {
    static constexpr U width = Q == 8 ? 16 : 32;
    using Extra = std::conditional_t<
        Q == 1, Link,
        std::conditional_t<Q == 2, Ptr,
                           std::conditional_t<Q == 5, Pos, std::conditional_t<Q == 6, Indexed, Empty>>>>;

  public:
    using State = std::conditional_t<
        Q == 2, PtrEnds,
        std::conditional_t<Q == 3, Flat,
                           std::conditional_t<Q == 4, Small, std::conditional_t<Q == 5, Holes, Ends>>>>;
    struct Node {
        Item item;
        U level;
        [[no_unique_address]] Extra extra;
    };
    struct Block {
        U prev, next, bits, end;
        std::conditional_t<Q == 8, Item, U> slots[width];
        U owner;
    };
    Fixed<Node> orders;
    Slab<Block> blocks;
    void reserve(U n) {
        if constexpr (Q != 8)
            orders.reserve(n);
    }
    Item &item(U i) {
        if constexpr (Q == 8)
            return blocks[i / width].slots[i % width];
        else
            return orders[i].item;
    }
    U owner(U i) {
        if constexpr (Q == 8)
            return blocks[i / width].owner;
        else
            return orders[i].level;
    }
    U append(State &s, U count, Item val, U level, Metrics &m) {
        U i = none;
        if constexpr (Q != 8) {
            i = orders.take();
            orders[i].item = val;
            orders[i].level = level;
        }
        if constexpr (Q == 1) {
            orders[i].extra = {s.last, none};
            if (s.last != none)
                orders[s.last].extra.next = i;
            else
                s.first = i;
            s.last = i;
        } else if constexpr (Q == 2) {
            auto *n = &orders[i];
            n->extra = {s.last, nullptr};
            if (s.last)
                static_cast<Node *>(s.last)->extra.next = n;
            else
                s.first = n;
            s.last = n;
        } else if constexpr (Q == 3)
            s.ids.push_back(i);
        else if constexpr (Q == 4) {
            if (count < 8)
                s.local[count] = i;
            else {
                if (count == 8)
                    s.overflow.assign(s.local, s.local + 8);
                s.overflow.push_back(i);
            }
        } else if constexpr (Q == 5) {
            U k = U(s.ids.size());
            if (k % 64 == 0)
                s.bits.push_back(0);
            s.ids.push_back(i);
            s.bits[k / 64] |= Id(1) << (k % 64);
            orders[i].extra.slot = k;
        } else {
            if (s.last == none || blocks[s.last].end == width) {
                U j = blocks.take();
                auto &b = blocks[j];
                b.prev = s.last;
                b.next = none;
                b.bits = b.end = 0;
                b.owner = level;
                if (s.last == none)
                    s.first = j;
                else
                    blocks[s.last].next = j;
                s.last = j;
                RECORD(++m.blocks);
            }
            auto &b = blocks[s.last];
            U k = b.end++;
            b.bits |= U(1) << k;
            if constexpr (Q == 6) {
                b.slots[k] = i;
                orders[i].extra = {s.last, k};
            } else {
                b.slots[k] = val;
                i = s.last * width + k;
            }
        }
        return i;
    }
    // count is the live size BEFORE deletion. A reused level always has an empty queue.
    void erase(State &s, U count, U i, Metrics &m) {
        if constexpr (Q == 1) {
            auto [p, n] = orders[i].extra;
            if (p != none)
                orders[p].extra.next = n;
            else
                s.first = n;
            if (n != none)
                orders[n].extra.prev = p;
            else
                s.last = p;
        } else if constexpr (Q == 2) {
            auto [p, n] = orders[i].extra;
            if (p)
                static_cast<Node *>(p)->extra.next = n;
            else
                s.first = n;
            if (n)
                static_cast<Node *>(n)->extra.prev = p;
            else
                s.last = p;
        } else if constexpr (Q == 3 || Q == 4) {
            U *a;
            if constexpr (Q == 3)
                a = s.ids.data();
            else
                a = count <= 8 ? s.local : s.overflow.data();
            auto p = std::find(a, a + count, i);
            require(p != a + count, "queue: missing handle");
            size_t len = (a + count - 1 - p) * sizeof(U);
            std::memmove(p, p + 1, len);
            RECORD(m.moved += len);
            if constexpr (Q == 3)
                s.ids.pop_back();
            else if (count > 8) {
                s.overflow.pop_back();
                if (count == 9) {
                    std::copy_n(a, 8, s.local);
                    s.overflow.clear();
                }
            }
        } else if constexpr (Q == 5) {
            U k = orders[i].extra.slot;
            s.bits[k / 64] &= ~(Id(1) << (k % 64));
            if (count == 1) {
                s.ids.clear();
                s.bits.clear();
            } else if (s.ids.size() >= 16 && 2 * (count - 1) <= s.ids.size()) {
                U dest = 0;
                for (U w = 0; w < s.bits.size(); ++w)
                    for (Id x = s.bits[w]; x; x &= x - 1) {
                        U j = s.ids[64 * w + std::countr_zero(x)];
                        s.ids[dest] = j;
                        orders[j].extra.slot = dest++;
                    }
                s.ids.resize(dest);
                s.bits.assign((dest + 63) / 64, ~Id(0));
                if (dest % 64)
                    s.bits.back() = (Id(1) << (dest % 64)) - 1;
                RECORD(++m.compact; m.moved += sizeof(U) * dest);
            }
        } else {
            U j, k;
            if constexpr (Q == 6) {
                j = orders[i].extra.block;
                k = orders[i].extra.slot;
            } else {
                j = i / width;
                k = i % width;
            }
            auto &b = blocks[j];
            b.bits &= ~(U(1) << k);
            if (!b.bits) {
                if (b.prev == none)
                    s.first = b.next;
                else
                    blocks[b.prev].next = b.next;
                if (b.next == none)
                    s.last = b.prev;
                else
                    blocks[b.next].prev = b.prev;
                blocks.give(j);
                RECORD(++m.freed);
            }
        }
        if constexpr (Q != 8)
            orders.give(i);
    }
    template <class Fn> void visit(State &s, U count, U limit, Fn fn) {
        if (!limit)
            return;
        if constexpr (Q == 1) {
            for (U i = s.first; i != none; i = orders[i].extra.next) {
                fn(i, orders[i].item);
                if (!--limit)
                    return;
            }
        } else if constexpr (Q == 2) {
            for (auto p = static_cast<Node *>(s.first); p; p = static_cast<Node *>(p->extra.next)) {
                fn(orders.index(p), p->item);
                if (!--limit)
                    return;
            }
        } else if constexpr (Q == 3 || Q == 4) {
            U *a;
            if constexpr (Q == 3)
                a = s.ids.data();
            else
                a = count <= 8 ? s.local : s.overflow.data();
            for (U k = 0; k < std::min(count, limit); ++k)
                fn(a[k], orders[a[k]].item);
        } else if constexpr (Q == 5) {
            for (U w = 0; w < s.bits.size(); ++w)
                for (Id x = s.bits[w]; x; x &= x - 1) {
                    U i = s.ids[w * 64 + std::countr_zero(x)];
                    fn(i, orders[i].item);
                    if (!--limit)
                        return;
                }
        } else {
            for (U j = s.first; j != none; j = blocks[j].next) {
                auto &b = blocks[j];
                for (U x = b.bits; x; x &= x - 1) {
                    U k = std::countr_zero(x);
                    if constexpr (Q == 6) {
                        U i = b.slots[k];
                        fn(i, orders[i].item);
                    } else
                        fn(j * width + k, b.slots[k]);
                    if (!--limit)
                        return;
                }
            }
        }
    }
};
} // namespace l3

// ========== 4. Order ID lookup, level aggregates, snapshot construction and audit ==========
namespace l3 {
template <class Price, int Q> struct Engine {
    struct Level {
        U price, book, count;
        Qty total;
        typename Queues<Q>::State state;
    };
    vector<Price> prices;
    Bins bins;
    Slab<Level> levels;
    Queues<Q> q;
    absl::flat_hash_map<Id, U> loc;
    Metrics stats;
    U range;
    explicit Engine(const Trace &t) : prices(t.s.books), range(t.s.range) {
        U reserve = U(t.initial.size() + 64);
        loc.reserve(reserve);
        q.reserve(reserve);
        for (auto &p : prices) {
            if constexpr (std::is_same_v<Price, Packed>)
                p.bins = &bins;
            p.init(range, t.s.levels);
        }
        for (U i = 0; i < t.initial.size(); ++i)
            add(i / t.per_book, t.initial[i].price, {t.initial[i].id, t.initial[i].qty});
        stats = {};
    }
    void add(U book, U p, Item x) {
        require(p < range && x.qty > 0, "bad add");
#ifdef L3_PROFILE
        auto old = loc.capacity();
#endif
        auto [it, ok] = loc.try_emplace(x.id, 0);
        require(ok, "duplicate order");
        RECORD(stats.hash_growth += old != loc.capacity());
        U l = prices[book].get_or_add(
            p,
            [&] {
                U i = levels.take();
                auto &v = levels[i];
                v.book = book;
                v.price = p;
                v.count = 0;
                v.total = 0;
                RECORD(++stats.created);
                return i;
            },
            stats);
        auto &v = levels[l];
        it->second = q.append(v.state, v.count, x, l, stats);
        ++v.count;
        v.total += x.qty;
    }
    void apply(U book, const Op &op) {
        if (op.kind == Op::Add)
            return add(book, op.price, {op.id, op.qty});
        auto it = loc.find(op.id);
        require(it != loc.end(), "unknown order");
        U i = it->second, l = q.owner(i);
        auto &v = levels[l];
        auto &x = q.item(i);
        require(v.book == book, "wrong book");
        if (op.kind == Op::Refresh && v.price == op.price) {
            v.total += op.qty - x.qty;
            x.qty = op.qty;
            return;
        }
        if (op.kind == Op::Change || op.kind == Op::Fill) {
            require(op.qty > 0 && (op.kind != Op::Fill || op.qty <= x.qty), "bad quantity");
            Qty next = op.kind == Op::Fill ? x.qty - op.qty : op.qty;
            if (next) {
                v.total += next - x.qty;
                x.qty = next;
                return;
            }
        }
        v.total -= x.qty;
        q.erase(v.state, v.count, i, stats);
        loc.erase(it);
        if (!--v.count) {
            prices[book].erase(v.price, stats);
            levels.give(l);
            RECORD(++stats.dropped);
        }
        if (op.kind == Op::Refresh)
            add(book, op.price, {op.id, op.qty});
        if (op.kind == Op::Replace)
            add(book, op.price, {op.new_id, op.qty});
    }
    void snapshot(Snapshot &out, U b, Id seq, U limit) {
        out.seq = seq;
        out.book = b;
        out.n = out.used = 0;
        out.truncated = false;
        prices[b].walk([&](U p, U l) {
            auto &v = levels[l];
            U n = std::min(v.count, limit - out.used);
            out.levels[out.n++] = {v.total, p, v.count, out.used, n};
            if (n)
                q.visit(v.state, v.count, n, [&](U, const Item &x) { out.orders[out.used++] = x; });
            if (limit && n < v.count)
                out.truncated = true;
            return out.n < depth; // keep emitting complete level summaries after the global cap
        });
    }
    Id audit() {
        Id h = 0, live = 0;
        for (U b = 0; b < prices.size(); ++b) {
            h = mix(h, b);
            prices[b].walk([&](U p, U l) {
                auto &v = levels[l];
                U n = 0;
                Qty sum = 0;
                require(v.price == p && v.book == b && v.count, "level invariant");
                h = mix(mix(h, p), v.count);
                q.visit(v.state, v.count, v.count + 1, [&](U i, const Item &x) {
                    auto it = loc.find(x.id);
                    require(it != loc.end() && it->second == i && q.owner(i) == l, "order identity");
                    sum += x.qty;
                    ++n;
                    h = mix(mix(h, x.id), x.qty);
                });
                require(n == v.count && sum == v.total, "queue count or sum");
                live += n;
                return true;
            });
        }
        require(live == loc.size(), "unreachable order");
        return h;
    }
};

// Exact conditional publication. Compare only the visible prefix, excluding sequence.
struct Previous {
    vector<Row> rows;
    vector<Item> items;
    bool save(const Snapshot &s) {
        if (rows.size() == s.n && items.size() == s.used &&
            (!s.n || !std::memcmp(rows.data(), s.levels, sizeof(Row) * s.n)) &&
            (!s.used || !std::memcmp(items.data(), s.orders, sizeof(Item) * s.used)))
            return false;
        rows.assign(s.levels, s.levels + s.n);
        items.assign(s.orders, s.orders + s.used);
        return true;
    }
};
static_assert(sizeof(Item) == 16 && sizeof(Row) == 24);
} // namespace l3

// ========== 5. Deterministic market workloads and queue microbenchmarks ==========
namespace l3 {
inline const vector<Scene> markets = {
    {"FX1", 5, 16, 100, 100, 1, 1},        {"FX5", 50, 128, 100, 90, 2, 2},
    {"FUT1", 10, 16, 100, 100, 32, 32},    {"FUT2", 500, 1024, 20, 95, 64, 8},
    {"EQ2", 2000, 100000, 100, 85, 32, 4}, {"EQ6", 200, 50000, 5000, 85, 8, 2},
    {"CR1", 5000, 500000, 10, 80, 32, 4},  {"CR7", 5000, 500000, 10, 50, 32, 4},
    {"OPT4", 20, 4096, 50000, 85, 2, 1},   {"OPT5", 30, 2048, 10000, 80, 4, 2}};
struct PriceRow {
    U p;
    vector<Item> orders;
};
struct Config {
    U events = 20000, warm = 1000, limit = 100, books = 0, batch = 100, gap = 63;
    int churn = -1;
    string position = "random";
    bool shuffle = false, skew = false, demo = false;
    Mode mode = Mode::L3;
};
struct Generator {
    using Book = vector<PriceRow>;
    Trace t;
    Scene &s = t.s;
    vector<Book> books;
    std::mt19937_64 rng;
    Config cfg;
    Id uid = 10000000000ULL;
    U rand(U n) {
        require(n > 0, "empty random range");
        return U(rng() % n);
    }
    Qty qty() { return 2 + rand(9999); }
    Item order() { return {++uid, qty()}; }
    void emit(Op::Kind k, Item x, U price = 0, Id n = 0) {
        require(t.ops.size() < UINT32_MAX, "trace too big");
        t.ops.push_back({k, price, x.id, x.qty, n});
    }
    void commit(U b, U phase = 0, U wave = 0) { t.msgs.push_back({b, U(t.ops.size()), phase, wave}); }
    vector<U> prices() {
        vector<U> a;
        auto part = [&](U lo, U hi, U n) {
            for (U i = 0; i < n; ++i) {
                U x = lo + U(Id(i) * (hi - lo) / n), y = lo + U(Id(i + 1) * (hi - lo) / n);
                a.push_back(x + rand(y - x));
            }
        };
        auto &name = s.name;
        if (name == "FX1") {
            U p = rand(8);
            for (U i = 0; i < 5; ++i)
                a.push_back(p + 2 * i);
        } else if (name == "FX5") {
            for (U i = 0; i < 50; ++i)
                a.push_back(2 * i);
        } else if (name == "FUT2") {
            part(0, 64, 60);
            part(64, 1024, 440);
        } else if (name == "EQ2") {
            part(0, 64, 60);
            part(64, 256, 120);
            part(256, 1024, 300);
            part(1024, 10240, 600);
            part(10240, 100000, 920);
        } else if (name == "EQ6") {
            part(0, 128, 80);
            part(128, 2048, 70);
            part(2048, 50000, 50);
        } else if (name == "CR1") {
            part(0, 256, 128);
            part(256, 16384, 1024);
            part(16384, 500000, 3848);
        } else if (name == "CR7") {
            part(0, 250, 250);
            a.push_back(250 + cfg.gap);
            part(251 + cfg.gap, s.range, 4749);
        } else if (name == "OPT4") {
            part(0, 64, 10);
            while (a.size() < 20) {
                U p = 64 + rand(4032);
                if (std::none_of(a.begin(), a.end(), [&](U x) { return x / 64 == p / 64; }))
                    a.push_back(p);
            }
            std::sort(a.begin(), a.end());
        } else if (name == "OPT5") {
            part(0, 64, 10);
            part(64, 2048, 20);
        } else
            part(0, s.range, s.levels);
        return a;
    }
    Generator(Scene scene, U seed, Config c) : rng(seed), cfg(c) {
        s = scene;
        require(cfg.gap <= 490000, "CR7 gap too large");
        if (cfg.demo)
            s.books = s.name == "OPT5" ? 500 : std::min(3u, s.books);
        if (cfg.books)
            s.books = cfg.books;
        require(s.books && (!(s.name == "OPT5") || s.books % 500 == 0),
                "OPT5 needs multiples of 500 books");
        require(Id(s.books) * s.range < Id(1) << 34, "too many price positions");
        books.resize(s.books);
        for (U b = 0; b < s.books; ++b) {
            auto &book = books[b];
            book.reserve(s.levels + 64);
            auto a = prices();
            for (U i = 0; i < s.levels; ++i) {
                book.push_back({a[i], {}});
                auto &row = book.back();
                U size = i < 10 ? s.front : s.back;
                row.orders.reserve(size);
                for (U j = 0; j < size; ++j) {
                    auto o = order();
                    if (s.name == "FX1")
                        o.qty = std::array<Qty, 5>{1, 2, 5, 10, 20}[i] * 1000000;
                    if (s.name == "FX5")
                        o.qty = 1 + rand(5);
                    row.orders.push_back(o);
                    t.initial.push_back({Op::Add, row.p, o.id, o.qty, 0});
                }
            }
        }
        t.per_book = U(t.initial.size() / s.books);
    }
    U choose_book() {
        if (cfg.skew && s.name == "EQ6" && s.books == 5000)
            return rand(100) < 80 ? rand(250) : 250 + rand(4750);
        if (cfg.skew && s.name == "OPT4" && s.books == 50000) {
            bool is_hot = rand(100) < 80;
            U k = is_hot ? 45 + rand(10) : rand(90);
            if (!is_hot && k >= 45)
                k += 10;
            return rand(250) * 200 + 2 * k + rand(2);
        }
        return rand(s.books);
    }
    U rank(const Book &a) {
        U n = U(a.size()), r = rand(100);
        if (s.name == "FUT1")
            return r < 60 ? 0 : r < 85 ? 1 + rand(2) : 3 + rand(7);
        if (s.name == "EQ2")
            return r < 85 ? rand(10) : r < 95 ? 10 + rand(100) : 110 + rand(n - 110);
        return r < s.hot ? rand(std::min(10u, n)) : 10 + rand(n - 10);
    }
    U position(U n) {
        if (cfg.position == "head")
            return 0;
        if (cfg.position == "tail")
            return n - 1;
        if (cfg.position == "middle")
            return n / 2;
        if (cfg.position == "recent")
            return n - 1 - rand(std::min(n, 4u));
        if (cfg.position == "old")
            return rand(std::min(n, 4u));
        return rand(n);
    }
    static auto find(Book &a, U p) {
        return std::lower_bound(a.begin(), a.end(), p, [](const PriceRow &x, U v) { return x.p < v; });
    }
    std::pair<U, U> zone(U p) {
        if (s.name == "OPT4")
            return {p / 64 * 64, p / 64 * 64 + 64};
        std::array<U, 5> end{s.range, s.range, s.range, s.range, s.range};
        if (s.name == "EQ2")
            end = {64, 256, 1024, 10240, s.range};
        if (s.name == "EQ6")
            end = {128, 2048, s.range, s.range, s.range};
        if (s.name == "CR1")
            end = {256, 16384, s.range, s.range, s.range};
        if (s.name == "FUT2" || s.name == "OPT5")
            end[0] = 64;
        U lo = 0;
        for (U h : end) {
            if (p < h)
                return {lo, h};
            lo = h;
        }
        throw std::runtime_error("price zone");
    }
    U vacant(Book &a, U old, const vector<U> &excluded = {}) {
        auto [lo, hi] = zone(old);
        for (U j = 0; j < 512; ++j) {
            U p = lo + rand(hi - lo);
            auto it = find(a, p);
            if ((it == a.end() || it->p != p) &&
                std::find(excluded.begin(), excluded.end(), p) == excluded.end())
                return p;
        }
        for (U p = lo; p < hi; ++p) {
            auto it = find(a, p);
            if ((it == a.end() || it->p != p) &&
                std::find(excluded.begin(), excluded.end(), p) == excluded.end())
                return p;
        }
        return old;
    }
    void modify(PriceRow &l) {
        auto &x = l.orders[position(U(l.orders.size()))];
        if (x.qty > 1 && rand(4) == 0) {
            Qty f = 1 + rand(U(x.qty - 1));
            emit(Op::Fill, {x.id, f});
            x.qty -= f;
        } else {
            Qty y;
            do {
                y = qty();
            } while (y == x.qty);
            x.qty = y;
            emit(Op::Change, x);
        }
    }
    void pair(PriceRow &l, bool allow_replace) {
        auto &v = l.orders;
        U k = position(U(v.size()));
        auto x = v[k], y = order();
        if (allow_replace && rand(4) == 0)
            emit(Op::Replace, {x.id, y.qty}, l.p, y.id);
        else {
            emit(rand(5) ? Op::Cancel : Op::Fill, x);
            emit(Op::Add, y, l.p);
        }
        v.erase(v.begin() + k);
        v.push_back(y);
    }
    void refill(PriceRow &l, U p) {
        l.p = p;
        for (auto &x : l.orders) {
            x = order();
            emit(Op::Add, x, p);
        }
    }
    void reprice(Book &a, U r) {
        auto p = vacant(a, a[r].p);
        auto l = std::move(a[r]);
        a.erase(a.begin() + r);
        for (auto x : l.orders)
            emit(Op::Cancel, x);
        refill(l, p);
        a.insert(find(a, p), std::move(l));
    }
    void fx1(Book &a) {
        U k = rand(100);
        if (k < 60) {
            U j = rand(5);
            auto &o = a[j].orders[0];
            Qty unit = std::array<Qty, 5>{1, 2, 5, 10, 20}[j] * 1000000;
            Qty next;
            do {
                next = unit / 2 + rand(U(unit + 1));
            } while (next == o.qty);
            o.qty = next;
        } else if (k < 90) {
            bool up = a.front().p == 0 || (a.front().p < 7 && rand(2));
            for (auto &l : a)
                l.p = up ? l.p + 1 : l.p - 1;
        }
        for (auto &l : a)
            emit(Op::Refresh, l.orders[0], l.p);
    }
    void fx5(Book &a) {
        U r = rank(a);
        auto &v = a[r].orders;
        U k = rand(U(v.size()));
        if (rand(3)) {
            auto &x = v[k];
            x.qty = x.qty % 5 + 1;
            emit(Op::Change, x);
        } else {
            U p = a[r].p ^ 1;
            Item x = v[k];
            emit(Op::Cancel, x);
            v.erase(v.begin() + k);
            if (v.empty())
                a.erase(a.begin() + r);
            auto it = find(a, p);
            if (it == a.end() || it->p != p)
                it = a.insert(it, {p, {}});
            it->orders.push_back(x);
            emit(Op::Add, x, p);
        }
    }
    void normal(U step) {
        U b = choose_book();
        auto &a = books[b];
        if (s.name == "FX1")
            fx1(a);
        else if (s.name == "FX5")
            fx5(a);
        else {
            U r = rank(a);
            bool mod = s.name == "FUT1"   ? step % 9 != fut_delete
                       : s.name == "FUT2" ? rand(9) < 8
                       : s.name == "EQ2"  ? rand(4) < 3
                       : s.name == "OPT4" ? rand(7) < 4
                                          : rand(3) < 2;
            if (s.name == "FUT1" && step % 9 == 8)
                fut_delete = rand(9);
            if (cfg.churn >= 0)
                mod = false;
            if (mod)
                modify(a[r]);
            else if (cfg.churn >= 0 ? int(rand(100)) < cfg.churn
                                    : (s.name == "FUT1" || a[r].orders.size() == 1 || rand(5) == 0))
                reprice(a, r);
            else
                pair(a[r], true);
        }
        commit(b);
    }
    U fut_delete = 0;
    // Generate complete per-book streams before slicing, including cuts in D/I pairs.
    void crypto_batches(U units) {
        vector<vector<Op>> streams(s.books);
        U per = (units + s.books * 100 - 1) / (s.books * 100) * 100;
        for (U b = 0; b < s.books; ++b) {
            auto &a = books[b];
            for (U n = 0; n < per; n += 100) {
                std::array<U, 75> picks{};
                std::fill_n(picks.begin(), 25, 1);
                std::shuffle(picks.begin(), picks.end(), rng);
                for (U kind : picks) {
                    U r = rank(a);
                    auto &l = a[r];
                    if (!kind)
                        modify(l);
                    else if (rand(5) == 0) {
                        // Keep front and back populations constant; unrestricted destinations
                        // drain the hot levels after a short warm-up (many more cold ticks).
                        U d = r < 10 ? rand(10) : 10 + rand(U(a.size()) - 10);
                        if (d != r && l.orders.size() > 1) {
                            U k = position(U(l.orders.size()));
                            emit(Op::Cancel, l.orders[k]);
                            l.orders.erase(l.orders.begin() + k);
                            auto x = order();
                            a[d].orders.push_back(x);
                            emit(Op::Add, x, a[d].p);
                        } else
                            pair(l, false);
                    } else
                        pair(l, false);
                }
            }
            auto first = t.ops.end() - per;
            streams[b].assign(first, t.ops.end());
            t.ops.erase(first, t.ops.end());
        }
        for (U start = 0; start < per; start += cfg.batch)
            for (U b = 0; b < s.books; ++b) {
                auto &v = streams[b];
                t.ops.insert(t.ops.end(), v.begin() + start, v.begin() + std::min(per, start + cfg.batch));
                commit(b);
            }
    }
    void shock(U step) {
        U b = step % s.books;
        auto &a = books[b];
        for (U i = 0; i < 100; ++i)
            modify(a[i < 25 ? rand(10) : 500 + rand(4500)]);
        commit(b, 1, step);
        vector<U> ranks;
        while (ranks.size() < 200) {
            U r = 500 + rand(4500);
            if (std::find(ranks.begin(), ranks.end(), r) == ranks.end())
                ranks.push_back(r);
        }
        for (U r : ranks)
            for (auto x : a[r].orders)
                emit(Op::Cancel, x);
        commit(b, 2, step);
        for (U r = 0; r < 250; ++r) {
            for (auto x : a[r].orders)
                emit(Op::Fill, x);
            ranks.push_back(r);
            if (r % 50 == 49)
                commit(b, 3 + r / 50, step);
        }
        std::sort(ranks.rbegin(), ranks.rend());
        U n = 0;
        for (U r : ranks) {
            refill(a[r], a[r].p);
            if (++n % 50 == 0)
                commit(b, 7 + n / 50, step);
        }
    }
    void option_wave(U step) {
        U first = step % (s.books / 500) * 500;
        vector<U> perm(500);
        std::iota(perm.begin(), perm.end(), 0);
        std::shuffle(perm.begin(), perm.end(), rng);
        std::array<bool, 500> hot{};
        for (U i = 0; i < 400; ++i)
            hot[perm[i]] = true;
        vector<vector<Op>> wave(500);
        for (U j = 0; j < 500; ++j) {
            auto &a = books[first + j];
            size_t off = t.ops.size();
            std::array<U, 30> pos;
            std::iota(pos.begin(), pos.end(), 0);
            std::shuffle(pos.begin(), pos.begin() + 10, rng);
            std::shuffle(pos.begin() + 10, pos.end(), rng);
            modify(a[hot[j] ? pos[8] : pos[12]]);
            modify(a[pos[11]]);
            vector<U> fresh;
            for (U i = 0; i < 9; ++i) {
                auto &l = a[i < 8 ? pos[i] : pos[10]];
                fresh.push_back(vacant(a, l.p, fresh));
                for (auto x : l.orders)
                    emit(Op::Cancel, x);
            }
            for (U i = 0; i < 9; ++i)
                refill(a[i < 8 ? pos[i] : pos[10]], fresh[i]);
            std::sort(a.begin(), a.end(), [](auto &x, auto &y) { return x.p < y.p; });
            wave[j].assign(t.ops.begin() + off, t.ops.end());
            t.ops.resize(off);
        }
        if (cfg.shuffle) {
            std::mt19937_64 sr(step + 927);
            std::shuffle(perm.begin(), perm.end(), sr);
        } else
            std::iota(perm.begin(), perm.end(), 0);
        for (U i = 0; i < 500; ++i) {
            U j = perm[i];
            t.ops.insert(t.ops.end(), wave[j].begin(), wave[j].end());
            commit(first + j, i + 1, step);
        }
    }
    // A unit is one message for ordinary scenes, one operation for CR1,
    // and one complete wave for CR7 / OPT5. Never publish a partial wave stage.
    Trace generate() {
        fut_delete = rand(9);
        if (s.name == "CR1") {
            crypto_batches(cfg.warm);
            t.warm = U(t.msgs.size());
            crypto_batches(cfg.events);
        } else {
            U warm = cfg.warm, n = cfg.events;
            if (s.name == "FUT1") {
                warm = (warm + 8) / 9 * 9;
                n = (n + 8) / 9 * 9;
            }
            for (U i = 0; i < warm + n; ++i) {
                if (i == warm)
                    t.warm = U(t.msgs.size());
                if (s.name == "CR7")
                    shock(i);
                else if (s.name == "OPT5")
                    option_wave(i);
                else
                    normal(i);
            }
        }
        Id h = 0;
        for (auto v : {&t.initial, &t.ops})
            for (auto &o : *v) {
                h = mix(mix(mix(mix(mix(h, o.kind), o.price), o.id), o.qty), o.new_id);
            }
        for (auto &msg : t.msgs)
            h = mix(mix(h, msg.book), msg.end);
        t.fingerprint = h;
        return std::move(t);
    }
};
} // namespace l3

// ========== 6. Independent reference book and boundary trace ==========
namespace l3 {
// Independent oracle: ordered prices, a plain FIFO vector of values, no cached totals.
struct Oracle {
    vector<std::map<U, vector<Item>>> a;
    std::unordered_map<Id, std::pair<U, U>> where;
    vector<Id> expected;
    Id final_hash = 0;
    void add(U b, U p, Item o) {
        require(o.qty > 0 && where.emplace(o.id, std::pair{b, p}).second, "oracle duplicate");
        a[b][p].push_back(o);
    }
    void apply(U b, const Op &o) {
        if (o.kind == Op::Add)
            return add(b, o.price, {o.id, o.qty});
        auto [book, p] = where.at(o.id);
        require(book == b, "oracle book");
        auto &v = a[b].at(p);
        auto it = std::find_if(v.begin(), v.end(), [&](Item x) { return x.id == o.id; });
        require(it != v.end(), "oracle missing");
        if (o.kind == Op::Change || (o.kind == Op::Refresh && p == o.price)) {
            it->qty = o.qty;
            return;
        }
        if (o.kind == Op::Fill) {
            it->qty -= o.qty;
            require(it->qty >= 0, "oracle overfill");
            if (it->qty)
                return;
        }
        v.erase(it);
        where.erase(o.id);
        if (v.empty())
            a[b].erase(p);
        if (o.kind == Op::Refresh || o.kind == Op::Replace)
            add(b, o.price, {o.kind == Op::Refresh ? o.id : o.new_id, o.qty});
    }
    Id prefix(U b, Id seq, U limit) {
        Snapshot s;
        s.book = b;
        s.seq = seq;
        s.used = s.n = 0;
        s.truncated = false;
        for (auto &[price, orders] : a[b]) {
            U start = s.used;
            Qty total = 0;
            for (auto x : orders) {
                total += x.qty;
                if (s.used < limit)
                    s.orders[s.used++] = x;
                else if (limit)
                    s.truncated = true;
            }
            s.levels[s.n++] = {total, price, U(orders.size()), start, s.used - start};
            if (s.n == 10)
                break;
        }
        return digest(s);
    }
    Oracle(const Trace &t, U limit) : a(t.s.books) {
        for (U i = 0; i < t.initial.size(); ++i)
            apply(i / t.per_book, t.initial[i]);
        U j = 0;
        for (U k = 0; k < t.msgs.size(); ++k) {
            auto m = t.msgs[k];
            while (j < m.end)
                apply(m.book, t.ops[j++]);
            expected.push_back(prefix(m.book, k + 1, limit));
            if (t.s.name == "CR1") {
                U n = 0, k = 0;
                for (auto &[price, orders] : a[m.book]) {
                    n += U(orders.size());
                    if (++k == 10)
                        break;
                }
                // A batch can cut a cancel/add pair. No order migrates across the hot boundary.
                U target = 10 * t.s.front;
                require(n == target || n + 1 == target, "CR1 hot order count drift");
            }
            if (t.s.name == "CR7") {
                U best = m.phase == 7                   ? 250 + gap(t)
                         : m.phase >= 3 && m.phase <= 6 ? (m.phase - 2) * 50
                                                        : 0;
                if (m.phase <= 7 || m.phase == 16)
                    require(a[m.book].begin()->first == best, "bad CR7 best");
                U n = m.phase == 1   ? 5000
                      : m.phase == 2 ? 4800
                      : m.phase <= 7 ? 4800 - (m.phase - 2) * 50
                                     : 4550 + (m.phase - 7) * 50;
                require(a[m.book].size() == n, "bad CR7 depth");
            } else if (t.s.name != "FX5" && t.s.name != "EDGE" && t.s.name != "CR1")
                require(a[m.book].size() == t.s.levels, "wrong level count");
        }
        for (U b = 0; b < a.size(); ++b) {
            final_hash = mix(final_hash, b);
            for (auto &[p, v] : a[b]) {
                final_hash = mix(mix(final_hash, p), v.size());
                for (auto x : v)
                    final_hash = mix(mix(final_hash, x.id), x.qty);
            }
        }
        decltype(a)().swap(a);
        decltype(where)().swap(where);
    }
    static U gap(const Trace &t) { return t.initial[10 * t.s.front + 240 * t.s.back].price - 250; }
};
inline Trace edge() {
    Trace t;
    t.s = {"EDGE", 14, 8192, 1, 100, 1, 1};
    for (U i = 1; i <= 129; ++i)
        t.initial.push_back({Op::Add, 0, i, 100, 0});
    for (U i = 1; i <= 13; ++i)
        t.initial.push_back({Op::Add, i, 129 + i, 4, 0});
    t.per_book = U(t.initial.size());
    auto step = [&](Op x) {
        t.ops.push_back(x);
        t.msgs.push_back({0, U(t.ops.size()), 0, 0});
    };
    step({Op::Change, 0, 120, 12, 0}); // hidden detail, visible total
    step({Op::Fill, 0, 1, 50, 0});
    step({Op::Replace, 0, 2, 75, 200});
    for (U i = 3; i <= 129; ++i)
        step({Op::Cancel, 0, i, 0, 0});
    step({Op::Fill, 0, 1, 50, 0});
    step({Op::Cancel, 0, 200, 0, 0});
    for (U i = 130; i <= 142; ++i)
        step({Op::Cancel, 0, i, 0, 0});
    for (U p : {4096, 4095, 63, 64, 0, 8191})
        step({Op::Add, p, 300 + p, 17, 0});
    for (U p : {64, 63, 0, 4096, 8191, 4095})
        step({Op::Cancel, 0, 300 + p, 0, 0});
    // 64 + 60, then deletion in the visible portion moves the global boundary.
    for (U i = 0; i < 124; ++i)
        step({Op::Add, U(i >= 64), 1000 + i, 10, 0});
    step({Op::Cancel, 0, 1033, 0, 0});
    step({Op::Replace, 2, 1088, 19, 2100});
    return t;
}
} // namespace l3

// ========== 7. Allocation instrumentation, core affinity and TSC calibration ==========
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sched.h>
#include <unistd.h>
#endif
#include <thread>
#include <charconv>
#include <x86intrin.h>
#include <cpuid.h>
using namespace std;
using l3::Id;
using l3::U;
// Affinity, allocation instrumentation and clock adapted from cgrepo L2.

// L3_PROFILE is a separate program; counter paths never run in timed builds.
#ifdef L3_PROFILE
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
#endif

template <class T> static T number(string_view s, T lo, T hi) {
    T x{};
    auto [p, ec] = from_chars(s.data(), s.data() + s.size(), x);
    if (ec != errc{} || p != s.data() + s.size() || x < lo || x > hi)
        throw invalid_argument("numeric argument out of range: " + string(s));
    return x;
}
static void pin() {
    const char *requested = getenv("L3_CPU");
    int cpu = -1;
#ifdef _WIN32
    DWORD_PTR allowed = 0, system_mask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system_mask) || !allowed)
        throw runtime_error("cannot read CPU affinity");
    if (requested)
        cpu = number<int>(requested, 0, int(sizeof(allowed) * 8 - 1));
    else
        cpu = (allowed & 4) ? 2 : countr_zero(allowed);
    bool pinned =
        (allowed & (DWORD_PTR(1) << cpu)) && SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu);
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
        throw runtime_error("L3_CPU is outside the allowed CPU set");
    CPU_SET(cpu, &cp);
    bool pinned = !sched_setaffinity(0, sizeof(cp), &cp);
#endif
    if (!pinned)
        throw runtime_error("affinity failed, set L3_CPU to an allowed logical CPU");
    cerr << "cpu=" << cpu << " compiler=" << __VERSION__ << '\n';
}

static double ghz = 1;
static inline Id tick() {
    unsigned aux;
    asm volatile("" ::: "memory");
    Id x = __rdtscp(&aux);
    _mm_lfence();
    asm volatile("" ::: "memory");
    return x;
}

[[maybe_unused]] static void timer() {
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
    vector<Id> ns(100000);
    for (auto &x : ns) {
        auto u = tick();
        x = tick() - u;
    }
    sort(ns.begin(), ns.end());
    cerr << "tsc_GHz=" << ghz << " empty_ns p50=" << ns[50000] / ghz << " p99=" << ns[99000] / ghz
         << " p999=" << ns[99900] / ghz << "\n";
}
[[maybe_unused]] static Id part(vector<Id> &v, double f) {
    return v.empty() ? 0 : v[size_t(ceil(f * v.size())) - 1];
}

// ========== 8. Q0 versus Q1: auxiliary L2-only FIFO cost experiment ==========
#ifndef L3_PROFILE
// Optional diagnostic: measure the cost of FIFO maintenance at identical L2 output.
// No Q0 result is ever included in the L3 rankings.
namespace l3 {
template <> class Queues<0> {
    struct Node {
        Item x;
        U level;
    };
    Fixed<Node> pool;

  public:
    using State = Empty;
    void reserve(U n) { pool.reserve(n); }
    U owner(U i) { return pool[i].level; }
    Item &item(U i) { return pool[i].x; }
    U append(State &, U, Item x, U l, Metrics &) {
        U i = pool.take();
        pool[i] = {x, l};
        return i;
    }
    void erase(State &, U, U i, Metrics &) { pool.give(i); }
    template <class Fn> void visit(State &, U, U, Fn) {
        throw std::logic_error("no order traversal on Q0");
    }
};
template <class P, int Q> void measure(const Trace &t, const Oracle &ref, string name, U round) {
    double elapsed = 0;
    for (int pass = 0; pass < 2; ++pass) {
        Engine<P, Q> e(t);
        Snapshot out;
        U j = 0;
        auto step = [&](U k) {
            auto &m = t.msgs[k];
            while (j < m.end)
                e.apply(m.book, t.ops[j++]);
            e.snapshot(out, m.book, k + 1, 0);
            asm volatile("" : : "r"(&out) : "memory");
        };
        if (!pass) {
            for (U k = 0; k < t.msgs.size(); ++k) {
                step(k);
                require(digest(out) == ref.expected[k], "control L2 mismatch");
            }
        } else {
            for (U k = 0; k < t.warm; ++k)
                step(k);
            Id start = tick();
            for (U k = t.warm; k < t.msgs.size(); ++k)
                step(k);
            elapsed = (tick() - start) / ghz / (t.msgs.size() - t.warm);
        }
    }
    cout << t.s.name << ',' << name << Q << ',' << round << ',' << t.fingerprint << ',' << elapsed << '\n';
}
template <class P> void pair_run(const Trace &t, const Oracle &ref, string n, U r) {
    if (r % 2)
        measure<P, 0>(t, ref, n, r);
    measure<P, 1>(t, ref, n, r);
    if (!(r % 2))
        measure<P, 0>(t, ref, n, r);
}
int control() {
    pin();
    timer();
    cout << "scene,id,round,trace,l2_mean_ns\n";
    Config c;
    c.warm = 10000;
    c.events = 100000;
    for (U r = 1; r <= 3; ++r) {
        for (auto scene : markets) {
            if (scene.name != "FX5" && scene.name != "FUT2")
                continue;
            auto t = Generator(scene, 190 + r, c).generate();
            Oracle ref(t, 0);
            pair_run<Sorted>(t, ref, "B", r);
            pair_run<Dense>(t, ref, "E", r);
            pair_run<Packed>(t, ref, "H8-", r);
        }
    }
    return 0;
}
} // namespace l3
#endif

// ========== 9. Verification, independent timing passes, CSV and command line ==========
namespace l3 {
struct Run {
    bool verify = false, check = false;
    string mode = "l3";
    Config c;
};
struct Samples {
    vector<Id> ns, waves, first, half, almost, gap;
    void report() {
        std::sort(ns.begin(), ns.end());
        for (double p : {.5, .99, .999, .9999, 1.})
            cout << ',' << part(ns, p) / ghz;
        cout << ',' << waves.size();
        for (auto a : {&waves, &first, &half, &almost, &gap}) {
            std::sort(a->begin(), a->end());
            for (double p : {.5, .99, 1.})
                cout << ',' << part(*a, p) / ghz / 1000;
        }
    }
};
template <class E> void verify(E &e, const Trace &t, const Oracle &ref, U limit) {
    Snapshot out;
    U j = 0;
    for (U k = 0; k < t.msgs.size(); ++k) {
        auto &m = t.msgs[k];
        while (j < m.end)
            e.apply(m.book, t.ops[j++]);
        e.snapshot(out, m.book, k + 1, limit);
        if (out.n > 10 || out.used > limit || digest(out) != ref.expected[k])
            throw std::runtime_error("snapshot mismatch at " + std::to_string(k + 1));
    }
    require(e.audit() == ref.final_hash, "full book mismatch");
}
template <class Price, int Q> void execute(const Trace &t, const Run &args, const Oracle *ref) {
    using E = Engine<Price, Q>;
    const Config &c = args.c;
    U cap = c.mode == Mode::L2 ? 0 : c.limit;
    if (ref) {
        E e(t);
        verify(e, t, *ref, cap);
    }
    if (args.verify) {
        cout << ",ok," << std::hex << ref->final_hash << std::dec << '\n';
        return;
    }
    [[maybe_unused]] U msg_n = U(t.msgs.size()) - t.warm;
    [[maybe_unused]] U op_n = U(t.ops.size()) - (t.warm ? t.msgs[t.warm - 1].end : 0);
    [[maybe_unused]] bool option = t.s.name == "OPT5", shock = t.s.name == "CR7";
    Samples results;
    Id writes = 0, details = 0, cut = 0;
    [[maybe_unused]] double elapsed = 0;
#ifdef L3_PROFILE
    int passes = 1;
#else
    int passes = 2;
    results.ns.reserve(msg_n);
    for (auto a : {&results.waves, &results.first, &results.half, &results.almost, &results.gap})
        a->reserve(option ? msg_n / 500 : shock ? msg_n / 16 : 0);
#endif
    for (int pass = 0; pass < passes; ++pass) {
#ifdef L3_PROFILE
        auto base = live_bytes;
        peak_bytes = base;
#endif
        E e(t);
        Snapshot out;
        vector<Previous> prev;
        if (c.mode == Mode::Conditional) {
            prev.resize(t.s.books);
            for (U b = 0; b < t.s.books; ++b) {
                e.snapshot(out, b, 0, cap);
                prev[b].save(out);
            }
        }
        U j = 0;
        auto step = [&](U k) {
            const Msg &m = t.msgs[k];
            while (j < m.end)
                e.apply(m.book, t.ops[j++]);
            if (c.mode == Mode::Update)
                return;
            e.snapshot(out, m.book, k + 1, cap);
            if (c.mode == Mode::Conditional && !prev[m.book].save(out))
                return;
            // Expose the entire output buffer to the compiler as an observable write.
            asm volatile("" : : "r"(&out) : "memory");
            writes++;
            details += out.used;
            cut += out.truncated;
        };
        for (U k = 0; k < t.warm; ++k)
            step(k);
        writes = details = cut = 0;
        e.stats = {};
#ifdef L3_PROFILE
        auto start_calls = calls;
        for (U k = t.warm; k < t.msgs.size(); ++k)
            step(k);
        auto peak = peak_bytes - base, retained = live_bytes - base, allocs = calls - start_calls;
        auto m = e.stats;
        cout << ',' << writes << ',' << details << ',' << cut << ',' << peak << ',' << retained << ','
             << allocs << ',' << m.created << ',' << m.dropped << ',' << m.moved << ',' << m.compact << ','
             << m.blocks << ',' << m.freed << ',' << m.up << ',' << m.down << ',' << m.hash_growth;
#else
        if (pass == 0) {
            auto begin = tick();
            for (U k = t.warm; k < t.msgs.size(); ++k)
                step(k);
            elapsed = (tick() - begin) / ghz;
        } else {
            Id start = 0;
            for (U k = t.warm; k < t.msgs.size(); ++k) {
                auto p = t.msgs[k].phase;
                Id a = tick();
                step(k);
                Id b = tick();
                results.ns.push_back(b - a);
                if (!p)
                    continue;
                if (p == 1)
                    start = a;
                if (option) {
                    if (p == 1)
                        results.first.push_back(b - start);
                    if (p == 250)
                        results.half.push_back(b - start);
                    if (p == 495)
                        results.almost.push_back(b - start);
                    if (p == 500)
                        results.waves.push_back(b - start);
                } else if (shock) {
                    if (p == 7)
                        results.gap.push_back(b - a);
                    if (p == 16)
                        results.waves.push_back(b - start);
                }
            }
        }
#endif
        asm volatile("" : : "r"(&e) : "memory");
    }
#ifndef L3_PROFILE
    cout << ',' << writes << ',' << details << ',' << cut << ',' << elapsed / msg_n << ','
         << elapsed / op_n;
    results.report();
#endif
    cout << '\n';
}
using Fn = void (*)(const Trace &, const Run &, const Oracle *);
using Impl = std::pair<string, Fn>;
template <class P> void add_impl(vector<Impl> &v, string n) {
    v.emplace_back(n + "1", execute<P, 1>);
    v.emplace_back(n + "2", execute<P, 2>);
    v.emplace_back(n + "3", execute<P, 3>);
    v.emplace_back(n + "4", execute<P, 4>);
    v.emplace_back(n + "5", execute<P, 5>);
    v.emplace_back(n + "6", execute<P, 6>);
    v.emplace_back(n + "8", execute<P, 8>);
}
template <class T, class Name> vector<T> select_items(const vector<T> &input, string arg, Name name) {
    if (arg == "all")
        return input;
    vector<T> result;
    std::istringstream ss(arg);
    string token;
    while (std::getline(ss, token, ',')) {
        auto it = std::find_if(input.begin(), input.end(), [&](auto &x) { return name(x) == token; });
        if (it == input.end())
            throw std::invalid_argument("unknown selection " + token);
        result.push_back(*it);
    }
    require(!result.empty(), "empty selection");
    return result;
}
void header(const Run &r) {
    cout << "id,scene,round,seed,mode,cap,books,init_orders,warm,messages,operations,trace";
    if (r.verify) {
        cout << ",check,final_hash\n";
        return;
    }
    cout << ",writes,details,truncated";
#ifdef L3_PROFILE
    cout << ",peak_B,retained_B,allocs,creates,drops,moved_B,compact,blocks,freed,up,down,hash_growth";
#else
    cout << ",mean_ns,ns_per_op,p50,p99,p999,p9999,max,waves";
    for (auto tag : {"wave", "opt_1", "opt_250", "opt_495", "cr7_last50"})
        for (auto p : {"p50", "p99", "max"})
            cout << ',' << tag << '_' << p << "_us";
#endif
    cout << '\n';
}
int entry(int argc, char **argv) {
    vector<Impl> impl;
    add_impl<Sorted>(impl, "B");
    add_impl<Dense>(impl, "E");
    add_impl<Packed>(impl, "H8-");
    vector<Scene> scenes = markets;
    string action = argc > 1 ? argv[1] : "help";
    if (action == "control") {
        require(argc == 2, "control takes no options");
#ifdef L3_PROFILE
        throw std::invalid_argument("use the timing binary for control");
#else
        return control();
#endif
    }
    if (action == "--list") {
        cout << "Implementations:";
        for (auto &[id, fn] : impl)
            cout << ' ' << id;
        cout << "\nscene,levels,range,books,hot_pct,front_orders,back_orders\n";
        for (auto &s : markets)
            cout << s.name << ',' << s.levels << ',' << s.range << ',' << s.books << ',' << s.hot << ','
                 << s.front << ',' << s.back << '\n';
        cout << "Extra scenes: EDGE O1 O2 O4 O7 O8 O9 O15 O16 O17 O32 O64 O128 O256 O1024\n";
        return 0;
    }
    if (action == "help" || action == "--help") {
        cout << "l3 --list | control | verify | smoke | matrix | long | time\n"
             << "  matrix: reference budgets, 3 rounds (1 in profile). long: 5 rounds (1 in profile).\n"
             << "  smoke: reduced book counts + oracle. Use time for --events and --warm.\n"
             << "  --full restores full book counts in verify. --demo reduces counts.\n"
             << "  [--ids all|B1,E2,H8-8] [--scenes all|FX1,EQ6,O16,EDGE]\n"
             << "  --events N --warm N --rounds N --seed N --check --demo --books N\n"
             << "  --mode update|l2|l3|conditional --cap 1..500 --batch N --gap N --shuffle --skew\n"
             << "  --position random|head|tail|middle|old|recent --churn 0..100\n";
        return 0;
    }
    Run r;
    Config &c = r.c;
    bool smoke = action == "smoke", extended = action == "long";
    bool matrix = action == "matrix" || extended;
    require(action == "time" || action == "verify" || smoke || matrix, "unknown command; use --help");
    r.verify = action == "verify";
    c.demo = r.verify || smoke;
    r.check = smoke;
#ifndef L3_PROFILE
    if (matrix)
        r.check = true;
#endif
    U rounds = 1, seed = 190;
#ifndef L3_PROFILE
    if (matrix)
        rounds = extended ? 5 : 3;
#endif
    string names = "all", ids = "all";
    bool given = false, heated = false;
    for (int i = 2; i < argc; ++i) {
        string key = argv[i];
        auto arg = [&]() {
            require(++i < argc, "option needs value");
            return string(argv[i]);
        };
        auto n = [&](U lo, U hi) { return number<U>(arg(), lo, hi); };
        if (key == "--scenes")
            names = arg();
        else if (key == "--ids")
            ids = arg();
        else if (key == "--mode")
            r.mode = arg();
        else if (key == "--cap")
            c.limit = n(1, max_out);
        else if (key == "--events") {
            c.events = n(1, 100000000);
            given = true;
        } else if (key == "--warm") {
            c.warm = n(0, 10000000);
            heated = true;
        } else if (key == "--books")
            c.books = n(1, 100000);
        else if (key == "--seed")
            seed = n(0, 4000000000u);
        else if (key == "--rounds")
            rounds = n(1, 1000);
        else if (key == "--batch")
            c.batch = n(1, 1000000);
        else if (key == "--gap")
            c.gap = n(0, 490000);
        else if (key == "--position")
            c.position = arg();
        else if (key == "--churn")
            c.churn = int(n(0, 100));
        else if (key == "--shuffle")
            c.shuffle = true;
        else if (key == "--skew")
            c.skew = true;
        else if (key == "--demo")
            c.demo = true;
        else if (key == "--full")
            c.demo = false;
        else if (key == "--check")
            r.check = true;
        else
            throw std::invalid_argument("unknown option " + key);
    }
    require(!(smoke || matrix) || (!given && !heated), "fixed preset; use time to set --events/--warm");
    if (r.mode == "update")
        c.mode = Mode::Update;
    else if (r.mode == "conditional")
        c.mode = Mode::Conditional;
    else if (r.mode == "l2")
        c.mode = Mode::L2;
    else
        require(r.mode == "l3", "invalid mode");
    require(c.position == "random" || c.position == "head" || c.position == "tail" ||
                c.position == "middle" || c.position == "old" || c.position == "recent",
            "invalid position");
    if (names != "all") {
        scenes.push_back({"EDGE", 14, 8192, 1, 100, 1, 1});
        for (U k : {1, 2, 4, 7, 8, 9, 15, 16, 17, 32, 64, 128, 256, 1024})
            scenes.push_back({"O" + std::to_string(k), 64, 1024, 1, 90, k, k});
    } else if (r.verify)
        scenes.push_back({"EDGE", 14, 8192, 1, 100, 1, 1});
    auto selected = select_items(scenes, names, [](auto &x) { return x.name; });
    auto choices = select_items(impl, ids, [](auto &x) { return x.first; });
    for (const auto &sc : selected) {
        if (sc.name == "OPT5" && c.books)
            require(c.books % 500 == 0, "OPT5 needs multiples of 500 books");
        if (sc.name == "OPT5" || sc.name == "CR7")
            require((!given || c.events <= 10000) && (!heated || c.warm <= 1000),
                    "wave budget too high; --events counts waves; use matrix for mixed units");
    }
    pin();
    cerr << "Abseil="
#if defined(ABSL_LTS_RELEASE_VERSION) && defined(ABSL_LTS_RELEASE_PATCH_LEVEL)
         << ABSL_LTS_RELEASE_VERSION << '.' << ABSL_LTS_RELEASE_PATCH_LEVEL
#else
         << "non-LTS"
#endif
         << " action=" << action << " rounds=" << rounds << " mode=" << r.mode
         << " check=" << (r.verify || r.check) << " cap=" << c.limit << " position=" << c.position
         << " churn=" << c.churn << " batch=" << c.batch << " gap=" << c.gap << " shuffle=" << c.shuffle
         << " skew=" << c.skew << '\n';
#ifndef L3_PROFILE
    if (!r.verify)
        timer();
#endif
    cout << std::fixed << std::setprecision(2);
    header(r);
    auto saved = c;
    for (U round = 1; round <= rounds; ++round) {
        std::mt19937_64 sr(seed + round + 8000);
        std::shuffle(selected.begin(), selected.end(), sr);
        for (auto scene : selected) {
            c = saved;
            bool wave = scene.name == "CR7" || scene.name == "OPT5";
            if (smoke) {
                c.events = wave ? 2 : scene.name == "CR1" ? 3000 : 1000;
                c.warm = wave ? 1 : 100;
            } else if (matrix) {
                // These budgets reproduce the independent per-scene input streams.
                if (scene.name == "CR1") {
                    c.events = 1000000;
                    c.warm = 100000;
                } else if (scene.name == "CR7") {
                    c.events = extended ? 2000 : 60;
                    c.warm = extended ? 100 : 5;
                } else if (scene.name == "OPT5") {
                    c.events = extended ? 1000 : 40;
                    c.warm = extended ? 20 : 4;
                } else {
                    c.events = extended ? 1000000 : 100000;
                    c.warm = extended ? 20000 : 10000;
                }
            } else if (wave) {
                if (!given)
                    c.events = r.verify ? 2 : 20;
                if (!heated)
                    c.warm = r.verify ? 0 : 2;
                require(c.events <= 10000 && c.warm <= 1000, "wave budget too high; --events counts waves");
            } else if (r.verify) {
                if (!given)
                    c.events = 2000;
                if (!heated)
                    c.warm = 0;
            }
            auto t = scene.name == "EDGE" ? edge() : Generator(scene, seed + round, c).generate();
            std::unique_ptr<Oracle> ref;
            if (r.verify || r.check)
                ref = std::make_unique<Oracle>(t, c.mode == Mode::L2 ? 0 : c.limit);
            std::shuffle(choices.begin(), choices.end(), sr);
            for (auto &[id, run] : choices) {
                cerr << round << ' ' << scene.name << ' ' << id << '\n';
                cout << id << ',' << t.s.name << ',' << round << ',' << seed + round << ',' << r.mode << ','
                     << (c.mode == Mode::L2 ? 0 : c.limit) << ',' << t.s.books << ',' << t.initial.size()
                     << ',' << t.warm << ',' << t.msgs.size() - t.warm << ','
                     << t.ops.size() - (t.warm ? t.msgs[t.warm - 1].end : 0) << ',' << std::hex
                     << t.fingerprint << std::dec;
                run(t, r, ref.get());
                cout.flush();
            }
        }
    }
    return 0;
}
} // namespace l3
int main(int argc, char **argv) {
    try {
        return l3::entry(argc, argv);
    } catch (const std::exception &ex) {
        std::cerr << "ERROR: " << ex.what() << '\n';
        return 1;
    }
}

#include <immintrin.h>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
#include <stdexcept>

constexpr char SOH = '\x01';
struct Field {
    uint32_t tag;
    std::string_view value;
    bool operator==(const Field&) const = default;
};
using Fields = std::array<Field, 128>;
constexpr int error = -1;

// Positive uint32 tag; reject missing '=', non-digits and overflow.
// On success p points to the first value byte.
inline bool parse_tag(const char*& p, const char* end, uint32_t& tag) {
    tag = 0;
    bool any = false;
    while (p != end && *p != '=') {
        unsigned d = static_cast<unsigned char>(*p++) - unsigned('0');
        if (d > 9 || tag > (UINT32_MAX - d) / 10) return false;
        tag = tag * 10 + d;
        any = true;
    }
    if (!any || tag == 0 || p == end) return false;
    ++p;
    return true;
}

[[gnu::noinline]] int parse_scalar(std::string_view msg, Fields& out) {
    if (msg.empty()) return error;
    const char* p = msg.data();
    const char* end = p + msg.size();
    size_t n = 0;
    while (p != end) {
        if (n == out.size()) return error;
        uint32_t tag;
        if (!parse_tag(p, end, tag)) return error;
        const char* value = p;
        while (p != end && *p != SOH) ++p;
        if (p == end || p == value) return error;
        out[n++] = {tag, {value, size_t(p - value)}};
        ++p;
    }
    return int(n);
}

inline bool emit_field(const char* begin, const char* delim,
                       Fields& out, size_t& n) {
    if (n == out.size()) return false;
    uint32_t tag;
    if (!parse_tag(begin, delim, tag) || begin == delim) return false;
    out[n++] = {tag, {begin, size_t(delim - begin)}};
    return true;
}

[[gnu::noinline]] int parse_simd(std::string_view msg, Fields& out) {
    if (msg.empty()) return error;
    const char* p = msg.data();
    const char* end = p + msg.size();
    const char* field = p;
    const __m256i sep = _mm256_set1_epi8(SOH);
    size_t n = 0;
    while (end - p >= 32) {
        const __m256i bytes = _mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(p));
        uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(bytes, sep)));
        while (mask != 0) {
            const char* delim = p + std::countr_zero(mask);
            if (!emit_field(field, delim, out, n)) return error;
            field = delim + 1;
            mask &= mask - 1;
        }
        p += 32;
    }
    // Safe scalar tail, including fields crossing vector-block boundaries.
    for (; p != end; ++p) {
        if (*p == SOH) {
            if (!emit_field(field, p, out, n)) return error;
            field = p + 1;
        }
    }
    return field == end ? int(n) : error;
}

// Third baseline: libc memchr for delimiter search; may itself use SIMD.
[[gnu::noinline]] int parse_memchr(std::string_view msg, Fields& out) {
    if (msg.empty()) return error;
    const char* p = msg.data();
    const char* end = p + msg.size();
    size_t n = 0;
    while (p != end) {
        if (n == out.size()) return error;
        uint32_t tag;
        if (!parse_tag(p, end, tag)) return error;
        const char* delim = static_cast<const char*>(std::memchr(p, SOH, size_t(end-p)));
        if (!delim || delim == p) return error;
        out[n++] = {tag, {p, size_t(delim-p)}};
        p = delim + 1;
    }
    return int(n);
}

std::string make_fix(std::string body) {
    std::replace(body.begin(), body.end(), '|', SOH);
    std::string msg = "8=FIX.4.4\x01" "9=" + std::to_string(body.size()) + SOH + body;
    unsigned checksum = 0;
    for (unsigned char c : msg) checksum += c;
    char tail[16];
    std::snprintf(tail, sizeof(tail), "10=%03u%c", checksum % 256, SOH);
    return msg + tail;
}

void check(std::string_view msg) {
    Fields a{}, b{}, c{};
    int x = parse_scalar(msg, a), y = parse_simd(msg, b), z = parse_memchr(msg,c);
    if (x != y || x != z || (x >= 0 && (!std::equal(a.begin(), a.begin()+x, b.begin()) || !std::equal(a.begin(), a.begin()+x, c.begin()))))
        throw std::runtime_error("parser mismatch");
}
void expect(std::string_view msg, int n) {
    check(msg);
    Fields out{};
    if (parse_scalar(msg,out) != n) throw std::runtime_error("unexpected parse result");
}

using Parser = int(*)(std::string_view, Fields&);
volatile uint64_t sink;
double run(Parser parser, const std::vector<std::string>& data, size_t iters) {
    Fields out{};
    uint64_t sum = 0;
    auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < iters; ++i) {
        const auto& msg = data[i % data.size()];
        int n = parser(msg, out);
        // Consume the result; no allocation, timing or I/O in the loop.
        sum += unsigned(n) + out[unsigned(n)/2].tag + out[unsigned(n)-1].value.size();
        asm volatile("" : : "g"(out.data()) : "memory");
    }
    auto stop = std::chrono::steady_clock::now();
    sink = sum;
    return std::chrono::duration<double,std::nano>(stop-start).count() / iters;
}

void bench(const char* name, const std::vector<std::string>& data) {
    for (const auto& msg : data) check(msg);
    Fields out{};
    int fields = parse_scalar(data[0],out);
    if (fields <= 0) throw std::runtime_error("bad benchmark input");
    size_t bytes = 0;
    for (const auto& m : data) bytes += m.size();
    Parser parsers[] = {parse_scalar, parse_simd, parse_memchr};
    std::array<std::vector<double>,3> results;
    for (auto p : parsers) run(p,data,20000);
    for (int r=0; r<7; ++r)
        for (int j=0; j<3; ++j) {
            int k=(r+j)%3;
            results[k].push_back(run(parsers[k],data,300000));
        }
    std::printf("%s: mean bytes=%.1f fields=%d\n", name,double(bytes)/data.size(),fields);
    const char* names[] = {"scalar","AVX2","memchr"};
    for(int k=0;k<3;++k) {
        auto& v=results[k]; std::sort(v.begin(),v.end());
        std::printf("  %-7s median %7.2f ns/msg [min %.2f max %.2f] speedup %.2fx\n",names[k],v[3],v.front(),v.back(),results[0][3]/v[3]);
    }
}

int main() {
    expect("", error); expect("1=x",error); expect("1=\x01",error);
    expect("=x\x01",error); expect("a=x\x01",error); expect("0=x\x01",error);
    expect("4294967296=x\x01",error); expect("4294967295=x\x01",1);
    expect("1=x=y\x01",1); expect("1=x\x01\x01",error);
    expect("1=x\x01" "2=y\x01",2);
    for (int len=1;len<100;++len) {
        std::string s="123="+std::string(len,'A')+SOH+"2=x"+SOH;
        expect(s,2); s.pop_back(); expect(s,error);
    }
    std::string many;
    for(int i=0;i<128;++i) many += "1=x\x01";
    expect(many,128); expect(many+"1=x\x01",error);
    // Example FIX.4.4 NewOrderSingle-like message. Syntactic parser only.
    std::vector<std::string> normal, dense, longval;
    for (int i=0;i<64;++i) {
        std::string body = "35=D|49=CLIENT|56=BROKER|34="+std::to_string(1000+i)+
            "|52=20261208-05:33:00.123|11=ORDER"+std::to_string(1000+i)+
            "|55=EUR/USD|54=1|38=1000000|40=2|44=1.08425|59=0|60=20261208-05:33:00.123|";
        normal.push_back(make_fix(body));
        std::string extra;
        for (int j=0;j<36;++j) extra += std::to_string(5000+j)+"="+std::to_string((i+j)%10)+"|";
        dense.push_back(make_fix(body+extra));
        longval.push_back(make_fix(body+"58="+std::string(384,char('A'+i%26))+"|"));
    }
    // Verify a concrete decoded value, not just agreement between parsers.
    Fields out{};
    if (parse_simd(normal[0],out)!=16 || out[2].tag!=35 || out[2].value!="D" || out[9].tag!=54 || out[9].value!="1")
        throw std::runtime_error("unexpected FIX field");
    std::puts("Correctness tests passed.");
    bench("Normal order",normal);
    bench("Dense short fields",dense);
    bench("Long text value",longval);
}

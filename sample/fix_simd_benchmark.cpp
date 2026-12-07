#include <immintrin.h>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iomanip>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <array>
#include <cstdlib>
using namespace std;
using namespace std::chrono;

enum class Mode { Scalar, AVX2, Memchr };
// The same scan kernels are used in both delimiter-only and field-parsing tests.
template<Mode M, class F>
inline bool scan(string_view msg, F&& on_end) {
    const char* data = msg.data();
    size_t pos = 0, len = msg.size();
    if constexpr (M == Mode::AVX2) {
        const auto soh = _mm256_set1_epi8(1);
        for (; len-pos >= 32; pos += 32) {
            auto bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data+pos));
            uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, soh)));
            while (mask) {
                if (!on_end(pos + std::countr_zero(mask))) return false;
                mask &= mask - 1;
            }
        }
    } else if constexpr (M == Mode::Memchr) {
        while (pos < len) {
            auto p = static_cast<const char*>(memchr(data+pos, 1, len-pos));
            if (!p) break;
            size_t end = p-data;
            if (!on_end(end)) return false;
            pos = end+1;
        }
        return true;
    }
    for (; pos < len; ++pos) if (data[pos] == 1 && !on_end(pos)) return false;
    return true;
}

template<Mode M>
[[gnu::noinline]] uint64_t parse(string_view msg) {
    size_t start = 0;
    uint64_t acc = 0;
    auto field = [&](size_t end) {
        uint32_t tag = 0;
        const char* last = msg.data()+end;
        auto [p, ec] = from_chars(msg.data()+start, last, tag);
        if (ec != errc{} || p == last || *p != '=') return false;
        string_view v(p+1, last-p-1);
        // Minimal observable, allocation-free handler; no business conversion.
        acc += tag + v.size() + (v.empty() ? 0 : static_cast<unsigned char>(v.front()));
        start = end+1;
        return true;
    };
    if (!scan<M>(msg, field) || start != msg.size()) return UINT64_MAX;
    return acc;
}

template<Mode M>
[[gnu::noinline]] uint64_t scan_only(string_view msg) {
    uint64_t acc=0;
    scan<M>(msg, [&](size_t end){ acc += end+1; return true; });
    return acc;
}

string fix(string s) { replace(s.begin(), s.end(), '|', '\x01'); return s; }
string make_msg(unsigned i, unsigned level) {
    if (!level) return fix("8=FIX.4.4|35=D|49=BANK|56=CLIENT|11=12345|55=EURUSD|54=1|38=1000000|44=1.0856|");
    string body = "35=D|49=BANK|56=CLIENT|34="+to_string(100000+i)+"|52=20261205-03:46:38.123|11="+to_string(100000000+i)+"|55=EURUSD|54=1|38=1000000|40=2|44=1.0856|59=0|60=20261205-03:46:38.123|";
    if (level>=2) body += "1=ACCOUNT001|21=1|15=USD|100=XNAS|167=FOR|48=EURUSD|22=8|207=XNAS|63=0|64=20261207|109=CLIENT001|110=100000|58="+string(30,'X')+"|";
    if (level>=3) body += "77=O|47=A|18=1|111=200000|126=20261205-04:46:38.123|432=20261205|200=202612|202=1.0856|205=7|99=1.0800|120=USD|121=N|114=N|376=COMPLIANCE01|553=USER01|11="+string(100,'Y')+"|";
    body=fix(body);
    string msg=fix("8=FIX.4.4|9="+to_string(body.size())+"|")+body;
    unsigned checksum=0; for(unsigned char c:msg) checksum+=c;
    char tmp[16]; snprintf(tmp,sizeof(tmp),"10=%03u\x01",checksum%256);
    return msg+tmp;
}
using Fn=uint64_t(*)(string_view);
static volatile uint64_t sink;
[[gnu::noinline]] double bench(Fn fn, const vector<string>& corpus, size_t iters) {
    uint64_t total=0;
    auto t0=steady_clock::now();
    for(size_t i=0;i<iters;++i) {
        auto &s=corpus[i & (corpus.size()-1)];
        total += fn(s);
    }
    auto t1=steady_clock::now();
    sink=total;
    return duration<double,nano>(t1-t0).count()/iters;
}
int main(){
    cout<<fixed<<setprecision(2);
    const array<Fn,3> full={parse<Mode::Scalar>,parse<Mode::AVX2>,parse<Mode::Memchr>};
    const array<Fn,3> scans={scan_only<Mode::Scalar>,scan_only<Mode::AVX2>,scan_only<Mode::Memchr>};
    for(unsigned level=0;level<4;++level){
        vector<string> corpus; for(unsigned i=0;i<64;++i) corpus.push_back(make_msg(i,level));
        for(auto &s:corpus){
            for(auto fn:full) if(fn(s)!=full[0](s)||fn(s)==UINT64_MAX) abort();
            for(auto fn:scans) if(fn(s)!=scans[0](s)) abort();
        }
        cout<<"bytes="<<corpus[0].size()<<" fields="<<count(corpus[0].begin(),corpus[0].end(),'\x01')<<'\n';
        for(unsigned kind=0;kind<2;++kind){
            auto fns=kind?scans:full;
            array<vector<double>,3> results;
            size_t iters=kind?300000:150000;
            for(auto fn:fns) bench(fn,corpus,20000);
            for(unsigned r=0;r<9;++r){
                for(unsigned j=0;j<3;++j){unsigned k=(j+r)%3;results[k].push_back(bench(fns[k],corpus,iters));}
            }
            cout<<(kind?"scan":"full");
            for(auto &v:results){sort(v.begin(),v.end());cout<<"  "<<v[4]<<" ["<<v.front()<<", "<<v.back()<<"]";}
            cout<<"  speedup="<<results[0][4]/results[1][4]<<'\n';
        }
    }
}

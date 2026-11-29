#include "fp_screen.hpp"
#include "exact.hpp"
#include <iostream>

using namespace mv;
int main() {
#if defined(__x86_64__)
    if (!vectorized_kernel()) return 2;
    uint32_t state=817239u;
    auto next=[&](){state^=state<<13;state^=state>>17;state^=state<<5;return state;};
    uint64_t pairs=0,fp_skipped=0;
    for (size_t n:{1,7,8,9,15,16,31,32,33,63,64,65,127,128,129,257}) {
        std::vector<Vec> vectors(139,Vec(n));Vec q(n);
        for (size_t i=0;i<n;++i) q[i]=static_cast<float>(int(next()%100)-40)/64.f;
        for (size_t r=0;r<vectors.size();++r) {
            const int exp=r<64?-6:(r<128?-7:-5);
            for (auto &x:vectors[r]) x=std::ldexp(static_cast<float>(int(next()%201)-100),exp);
        }
        vectors[2]=vectors[1];
        auto address=[&](size_t r){return reinterpret_cast<const char *>(vectors[r].data());};
        ScanRange range,qr;qr.observe(reinterpret_cast<const char *>(q.data()),n);
        for (size_t r=0;r<vectors.size();++r) range.observe(address(r),n);
        std::vector<double> ds;std::vector<Words> words;
        for (size_t r=0;r<vectors.size();++r) {
            const double old=squared_distance(address(r),q.data(),n);
            ds.push_back(old);words.push_back(exact_squared(vectors[r],q));
        }
        if (n>=8 && !float_scan_allowed(range,qr,n)) return 5;
        for (size_t r=0;r<vectors.size();++r) for (size_t g=0;g<ds.size();++g) {
            const auto a=approximate_squared(address(r),q.data(),n);
            const double t=std::nextafter(ds[g]*float_screen_factor(n),INFINITY);
            if (std::isfinite(a) && double(a)>t) {
                if (compare_words(words[r],words[g])<=0) return 6;
                ++fp_skipped;
            }
            ++pairs;
        }
        if (n>=8) {
            auto csr=_mm_getcsr(); _mm_setcsr(csr|(1u<<15)|(1u<<6));
            if (float_scan_allowed(range,qr,n)) return 7;
            _mm_setcsr(csr);
        }
    }
    for (float x:{std::numeric_limits<float>::max(), std::numeric_limits<float>::denorm_min()}) {
        ScanRange r;r.observe(reinterpret_cast<const char *>(&x),1);
        if(float_scan_allowed(r,r,129))return 12;
    }
    if (!fp_skipped) return 13;
    std::cout<<"{\"passed\":true,\"fp_pairs\":"<<pairs<<",\"exact_verified_rejections\":"<<fp_skipped<<"}\n";
    return 0;
#else
    return 2;
#endif
}

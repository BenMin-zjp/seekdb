#pragma once
#include "model.hpp"
#include <bit>
#include <cfenv>

namespace mv {

inline uint32_t float_bits_at(const char *p) {
    uint32_t bits; std::memcpy(&bits,p,sizeof(bits)); return bits;
}

struct ScanRange {
    uint32_t minimum=0x7f800000u,maximum=0;
    void observe(const char *p,size_t n) {
        uint32_t lo=minimum,hi=maximum;
        for (size_t j=0;j<n;++j) {
            uint32_t mag=float_bits_at(p+4*j)&0x7fffffffu;
            if (mag) lo=std::min(lo,mag);
            hi=std::max(hi,mag);
        }
        minimum=lo;maximum=hi;
    }
    bool normal_squares() const {
        // Every nonzero coordinate lies on a grid at least 2^-63 wide.
        return minimum>=(87u<<23) && maximum<0x7f800000u;
    }
};

#if defined(__x86_64__)
inline bool float_scan_allowed(const ScanRange &rows,const ScanRange &query,size_t n) {
    if (!rows.normal_squares() || !query.normal_squares() || n<8 ||
        (n+8.0)*0x1p-24>=0.5 || std::fegetround()!=FE_TONEAREST ||
        (_mm_getcsr() & ((1u<<15)|(1u<<6)))) return false;
    const double max_difference=static_cast<double>(std::bit_cast<float>(rows.maximum))
                               +static_cast<double>(std::bit_cast<float>(query.maximum));
    return n*max_difference*max_difference < 0.5*std::numeric_limits<float>::max();
}
inline double float_screen_factor(size_t n) {
    // n+8 covers subtraction, square and reduction. Leave room for double
    // rounding of the retained heap radius, including the exact tie comparator.
    const double den=1.0-(n+8.0)*0x1p-24;
    return std::nextafter((1.0+(16.0+4.0*n)*std::numeric_limits<double>::epsilon())/den,
                          std::numeric_limits<double>::infinity());
}
__attribute__((target("avx2")))
inline float approximate_squared(const char *a,const float *q,size_t n) {
    __m256 first=_mm256_setzero_ps(),second=first;size_t i=0;
    for (;n-i>=16;i+=16) {
        __m256 x,y; std::memcpy(&x,a+4*i,32);std::memcpy(&y,a+4*(i+8),32);
        x=_mm256_sub_ps(x,_mm256_loadu_ps(q+i));y=_mm256_sub_ps(y,_mm256_loadu_ps(q+i+8));
        first=_mm256_add_ps(first,_mm256_mul_ps(x,x));second=_mm256_add_ps(second,_mm256_mul_ps(y,y));
    }
    if (n-i>=8) {
        __m256 x;std::memcpy(&x,a+4*i,32);x=_mm256_sub_ps(x,_mm256_loadu_ps(q+i));
        first=_mm256_add_ps(first,_mm256_mul_ps(x,x));i+=8;
    }
    first=_mm256_add_ps(first,second);
    __m128 sum=_mm_add_ps(_mm256_castps256_ps128(first),_mm256_extractf128_ps(first,1));
    sum=_mm_hadd_ps(sum,sum);sum=_mm_hadd_ps(sum,sum);
    float total=_mm_cvtss_f32(sum);
    for (;i<n;++i) {float raw;std::memcpy(&raw,a+i*4,4);float difference=raw-q[i];total+=difference*difference;}
    return total;
}
#endif

} // namespace mv

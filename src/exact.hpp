#pragma once
#include "model.hpp"
#include <array>
#include <bit>
namespace mv {
// All finite binary32 values are integers times 2^-149. Accumulating
// a*a + b*b - 2*a*b in those units gives exact comparisons without a runtime library.
using Words = std::array<uint64_t,10>;
inline void add_word(Words &v, size_t i, uint64_t n) {
    while (n) {
        auto before=v[i]; v[i]+=n; n=v[i]<before; ++i;
    }
}
inline void add_shift(Words &v, uint64_t n, unsigned shift) {
    const auto i=shift/64, b=shift%64;
    add_word(v,i,n<<b);
    if (b) add_word(v,i+1,n>>(64-b));
}
struct Dyadic {
    uint64_t mantissa;
    unsigned shift;
    bool negative;
    explicit Dyadic(float x) {
        uint32_t u=std::bit_cast<uint32_t>(x);
        auto e=(u>>23)&255;
        mantissa=(u&0x7fffffU) | (e?0x800000U:0);
        shift=e?e-1:0;
        negative=u>>31;
    }
};
inline Words exact_squared(const Vec &a,const Vec &b) {
    Words pos{},neg{};
    for (size_t i=0;i<a.size();++i) {
        Dyadic x(a[i]),y(b[i]);
        add_shift(pos,x.mantissa*x.mantissa,2*x.shift);
        add_shift(pos,y.mantissa*y.mantissa,2*y.shift);
        add_shift(x.negative==y.negative?neg:pos,2*x.mantissa*y.mantissa,x.shift+y.shift);
    }
    uint64_t borrow=0;
    for (size_t i=0;i<pos.size();++i) {
        uint64_t v=pos[i], n=neg[i];
        pos[i]=v-n-borrow;
        borrow=(v<n)||(v==n && borrow);
    }
    return pos;
}
inline int compare_words(const Words &a,const Words &b) {
    for (size_t i=a.size();i--;) if (a[i]!=b[i]) return a[i]<b[i]?-1:1;
    return 0;
}
} // namespace mv

#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace mv {
inline size_t vector_field_bytes(size_t dim, bool packed20) {
    return packed20 ? dim * 2 + (dim + 1) / 2 : dim * sizeof(float);
}

inline bool can_pack_vector20(const std::vector<float> &v) {
    constexpr uint32_t low = 0xfff;
    if (!v.empty() && (std::bit_cast<uint32_t>(v.front()) & low)) return false;
    uint32_t bits = 0;
    for (float f : v) bits |= std::bit_cast<uint32_t>(f);
    return (bits & low) == 0;
}

// Two consecutive twenty-bit words share their middle byte. The last odd word
// occupies three bytes, with a zero high nibble in its third byte.
inline void append_vector20(std::string &out, const std::vector<float> &v) {
    const size_t start = out.size();
    out.resize(start + vector_field_bytes(v.size(),true));
    auto *p = reinterpret_cast<unsigned char *>(out.data() + start);
    size_t i = 0;
    for (; i + 1 < v.size(); i += 2, p += 5) {
        const uint32_t a=std::bit_cast<uint32_t>(v[i]) >> 12;
        const uint32_t b=std::bit_cast<uint32_t>(v[i+1]) >> 12;
        p[0]=static_cast<unsigned char>(a);
        p[1]=static_cast<unsigned char>(a >> 8);
        p[2]=static_cast<unsigned char>((a >> 16) | (b << 4));
        p[3]=static_cast<unsigned char>(b >> 4);
        p[4]=static_cast<unsigned char>(b >> 12);
    }
    if (i < v.size()) {
        const uint32_t a=std::bit_cast<uint32_t>(v[i]) >> 12;
        p[0]=static_cast<unsigned char>(a);
        p[1]=static_cast<unsigned char>(a >> 8);
        p[2]=static_cast<unsigned char>(a >> 16);
    }
}

inline void decode_vector20(const char *encoded, size_t dim, float *out) {
    const auto *p=reinterpret_cast<const unsigned char *>(encoded);
    size_t i=0;
    for (; i + 1 < dim; i += 2, p += 5) {
        const uint32_t a=p[0] | (p[1] << 8) | ((p[2] & 15u) << 16);
        const uint32_t b=(p[2] >> 4) | (p[3] << 4) | (p[4] << 12);
        out[i]=std::bit_cast<float>(a << 12);
        out[i+1]=std::bit_cast<float>(b << 12);
    }
    if (i < dim) {
        const uint32_t a=p[0] | (p[1] << 8) | ((p[2] & 15u) << 16);
        out[i]=std::bit_cast<float>(a << 12);
    }
}

inline void load_vector(const char *encoded, size_t dim, bool packed20, float *out) {
    if (packed20) decode_vector20(encoded,dim,out);
    else std::memcpy(out,encoded,dim*sizeof(float));
}
} // namespace mv

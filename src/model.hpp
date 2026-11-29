#pragma once
#include "json.hpp"
#include "vector20.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#if defined(__x86_64__)
#include <immintrin.h>
#endif
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mv {
using Json = nlohmann::json;
using Key = int64_t;
using Vec = std::vector<float>;
using Value = std::variant<Key, std::string, Vec>;
using Row = std::vector<Value>;

struct SqlError : std::runtime_error {
    std::string code;
    SqlError(std::string c, std::string message) : std::runtime_error(message), code(std::move(c)) {}
};
[[noreturn]] inline void fail(std::string code, std::string message) {
    throw SqlError(std::move(code), std::move(message));
}
inline std::string lower(std::string s) {
    for (char &c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}
enum class Type : uint8_t { integer, text, vector };
struct Column { std::string name; Type type; uint32_t width = 0; };
struct Ref { uint64_t pos; uint32_t size; bool packed20=false; };
struct Table {
    std::string name;
    uint32_t id = 0, pk = 0;
    int vector_col = -1;
    bool saw_packed20 = false;
    std::vector<Column> cols;
    std::map<Key, Ref> rows;
    std::string index_name;
    unsigned col(const std::string &name) const {
        std::string wanted = lower(name);
        for (unsigned i = 0; i < cols.size(); ++i)
            if (lower(cols[i].name) == wanted) return i;
        fail("unknown_column", "unknown column: " + name);
    }
};

template<class T> void append_binary(std::string &out, T v) {
    out.append(reinterpret_cast<const char *>(&v), sizeof(v));
}
inline void append_string(std::string &out, std::string_view s) {
    if (s.size() > UINT32_MAX) fail("value_too_long", "value exceeds record format");
    append_binary<uint32_t>(out, s.size());
    out.append(s);
}
struct Reader {
    std::string_view remaining;
    std::string_view take(size_t n) {
        if (remaining.size() < n) throw std::runtime_error("incomplete record");
        auto s = remaining.substr(0, n);
        remaining.remove_prefix(n);
        return s;
    }
    template<class T> T get() {
        T v;
        std::memcpy(&v, take(sizeof(v)).data(), sizeof(v));
        return v;
    }
    std::string str() { return std::string(take(get<uint32_t>())); }
};
inline Key integer(std::string_view s) {
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
        if (s.empty() || s.front()<'0' || s.front()>'9') fail("invalid_integer","invalid integer sign");
    }
    Key v = 0;
    auto [at, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || at != s.data() + s.size())
        fail("invalid_integer", "expected signed 64-bit integer");
    return v;
}
inline int scalar_compare(const Value &a, const Value &b) {
    if (a.index() != b.index() || a.index() == 2) fail("type_mismatch", "expected comparable scalar values");
    if (auto x = std::get_if<Key>(&a)) {
        Key y = std::get<Key>(b);
        return (*x > y) - (*x < y);
    }
    return std::get<std::string>(a).compare(std::get<std::string>(b));
}
// Journal vectors can follow variable-length text and start at any byte offset.
inline double scalar_distance(const char *a, const float *b, size_t n) {
    double sum = 0;
    for (size_t i = 0; i < n; ++i) {
        float value;
        std::memcpy(&value,a+i*sizeof(float),sizeof(value));
        const double d = static_cast<double>(value) - static_cast<double>(b[i]);
        sum += d * d;
    }
    return sum;
}
#if defined(__x86_64__)
__attribute__((target("avx2"))) inline double avx_distance(const char *a,const float *b,size_t n) {
    __m256d even=_mm256_setzero_pd(),odd=_mm256_setzero_pd();
    size_t i=0;
    for (;i+8<=n;i+=8) {
        __m128 first,second;
        std::memcpy(&first,a+i*sizeof(float),sizeof(first));
        std::memcpy(&second,a+(i+4)*sizeof(float),sizeof(second));
        const auto x=_mm256_sub_pd(_mm256_cvtps_pd(first),
                                    _mm256_cvtps_pd(_mm_loadu_ps(b+i)));
        const auto y=_mm256_sub_pd(_mm256_cvtps_pd(second),
                                    _mm256_cvtps_pd(_mm_loadu_ps(b+i+4)));
        even=_mm256_add_pd(even,_mm256_mul_pd(x,x));
        odd=_mm256_add_pd(odd,_mm256_mul_pd(y,y));
    }
    double lanes[4];
    _mm256_storeu_pd(lanes,_mm256_add_pd(even,odd));
    double sum=(lanes[0]+lanes[1])+(lanes[2]+lanes[3]);
    return sum+scalar_distance(a+i*sizeof(float),b+i,n-i);
}
#endif
inline bool vectorized_kernel() {
#if defined(__x86_64__)
    static const bool value=[] {
        const char *s=std::getenv("MV_SCALAR");
        return (!s || std::string_view(s)!="1") && __builtin_cpu_supports("avx2");
    }();
    return value;
#else
    return false;
#endif
}
inline double squared_distance(const void *coordinates,const float *b,size_t n) {
    const auto *a=static_cast<const char *>(coordinates);
#if defined(__x86_64__)
    if (vectorized_kernel() && n>=8) return avx_distance(a,b,n);
#endif
    return scalar_distance(a,b,n);
}
inline Json json_value(const Value &v) {
    return std::visit([](const auto &x) -> Json { return x; }, v);
}
inline std::string_view packed_field(const Table &t,std::string_view body,unsigned col,bool packed20) {
    const auto vector_bytes=vector_field_bytes(t.cols[col].width,packed20);
    if (col+1==t.cols.size() && t.cols[col].type==Type::vector && body.size()>=vector_bytes)
        return body.substr(body.size()-vector_bytes);
    Reader reader{body};
    for (unsigned i=0;i<t.cols.size();++i) {
        if (i==t.pk) continue;
        size_t count=sizeof(Key);
        if (t.cols[i].type==Type::text) count=reader.get<uint32_t>();
        else if (t.cols[i].type==Type::vector) count=vector_field_bytes(t.cols[i].width,packed20);
        auto bytes=reader.take(count);
        if (i==col) return bytes;
    }
    throw std::logic_error("missing packed column");
}
inline std::string pack_row(const Table &t, const Row &row, bool packed20) {
    std::string out;
    for (unsigned i = 0; i < t.cols.size(); ++i) {
        if (i == t.pk) continue;
        switch (t.cols[i].type) {
        case Type::integer: append_binary(out, std::get<Key>(row[i])); break;
        case Type::text: append_string(out, std::get<std::string>(row[i])); break;
        case Type::vector: {
            const auto &vec = std::get<Vec>(row[i]);
            if (packed20) append_vector20(out,vec);
            else out.append(reinterpret_cast<const char *>(vec.data()), vec.size() * sizeof(float));
            break;
        }
        }
    }
    return out;
}
inline Row unpack_row(const Table &t, Key pk, std::string_view data, bool packed20) {
    Reader r{data};
    Row row;
    row.reserve(t.cols.size());
    for (unsigned i = 0; i < t.cols.size(); ++i) {
        const auto &c = t.cols[i];
        if (i == t.pk) row.emplace_back(pk);
        else if (c.type == Type::integer) row.emplace_back(r.get<Key>());
        else if (c.type == Type::text) row.emplace_back(r.str());
        else {
            auto bytes = r.take(vector_field_bytes(c.width,packed20));
            Vec v(c.width);
            load_vector(bytes.data(), c.width, packed20, v.data());
            row.emplace_back(std::move(v));
        }
    }
    return row;
}
} // namespace mv

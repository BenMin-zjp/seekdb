#pragma once
#include "model.hpp"
#include <bit>

namespace mv {

struct PlainExecute {
    Key id=0;
    std::string_view sql;
};

// Recognize a subset of JSON. The caller passes every other packet unchanged to
// the general parser, including escaped strings, extra keys and non-integer ids.
class RequestCursor {
    std::string_view rest_;
    void whitespace() {
        while (!rest_.empty()) {
            const char c=rest_.front();
            if (c!=' ' && c!='\t' && c!='\r' && c!='\n') break;
            rest_.remove_prefix(1);
        }
    }
    bool consume(char c) {
        whitespace();
        if (rest_.empty() || rest_.front()!=c) return false;
        rest_.remove_prefix(1);
        return true;
    }
    static size_t ascii_prefix(std::string_view text) {
        size_t i=0;
#if defined(__x86_64__)
        for (;text.size()-i>=16;i+=16) {
            __m128i bytes;
            std::memcpy(&bytes,text.data()+i,sizeof(bytes));
            // Signed bytes above ASCII and all control characters match the low range.
            auto special=_mm_or_si128(_mm_cmplt_epi8(bytes,_mm_set1_epi8(' ')),
                         _mm_or_si128(_mm_cmpeq_epi8(bytes,_mm_set1_epi8('"')),
                                      _mm_cmpeq_epi8(bytes,_mm_set1_epi8('\\'))));
            auto mask=static_cast<unsigned>(_mm_movemask_epi8(special));
            if (mask) return i+std::countr_zero(mask);
        }
#endif
        while (i<text.size()) {
            unsigned char c=text[i];
            if (c<' ' || c>=128 || c=='"' || c=='\\') break;
            ++i;
        }
        return i;
    }
    bool string(std::string_view &value) {
        if (!consume('"')) return false;
        size_t len=ascii_prefix(rest_);
        if (len==rest_.size() || rest_[len]!='"') return false;
        value=rest_.substr(0,len);
        rest_.remove_prefix(len+1);
        return true;
    }
    bool number(Key &id) {
        whitespace();
        if (rest_.empty()) return false;
        size_t start=rest_.front()=='-'?1:0;
        if (start==rest_.size() || rest_[start]<'0' || rest_[start]>'9') return false;
        if (rest_[start]=='0' && rest_.size()>start+1 && rest_[start+1]>='0' && rest_[start+1]<='9') return false;
        auto [end,error]=std::from_chars(rest_.data(),rest_.data()+rest_.size(),id);
        if (error!=std::errc{}) return false;
        rest_.remove_prefix(static_cast<size_t>(end-rest_.data()));
        return true;
    }
public:
    explicit RequestCursor(std::string_view text):rest_(text) {}
    bool execute(PlainExecute &request) {
        if (!consume('{')) return false;
        unsigned seen=0;
        do {
            std::string_view key,value;
            if (!string(key) || !consume(':')) return false;
            unsigned which;
            if (key=="id") {
                which=1;
                if (!number(request.id)) return false;
            } else {
                if (!string(value)) return false;
                if (key=="op" && value=="execute") which=2;
                else if (key=="sql") { which=4; request.sql=value; }
                else if (key=="search_mode" && (value=="exact" || value=="ann")) which=8;
                else return false;
            }
            if (seen&which) return false;
            seen|=which;
        } while (consume(','));
        if ((seen&7)!=7 || !consume('}')) return false;
        whitespace();
        return rest_.empty();
    }
};
} // namespace mv

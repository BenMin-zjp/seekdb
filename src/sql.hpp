#pragma once
#include "model.hpp"
#include <cctype>
#include <cstdlib>
#include <set>
namespace mv {
enum class TokenKind { name, number, string, symbol, end };
struct Token { TokenKind kind; std::string value; };
class Tokens {
    std::string_view src_;
    size_t p_ = 0;
    Token cur_{};
    static bool space(char c) { return std::isspace(static_cast<unsigned char>(c)); }
    void next() {
        while (p_ < src_.size() && space(src_[p_])) ++p_;
        if (p_ == src_.size()) { cur_ = {TokenKind::end,{}}; return; }
        size_t start = p_;
        char c = src_[p_++];
        if (c == '\'' || c == '"' || c == 96) {
            static const bool fast=[] {
                const char *s=std::getenv("MV_SLOW_QUOTE");
                return !s || std::string_view(s)!="1";
            }();
            if (fast) {
                auto stop=src_.find(c,p_);
                if (stop==std::string_view::npos) fail("syntax_error","unterminated quoted token");
                if (stop+1==src_.size() || src_[stop+1]!=c) {
                    cur_={c==96?TokenKind::name:TokenKind::string,std::string(src_.substr(p_,stop-p_))};
                    p_=stop+1; return;
                }
            }
            std::string value;
            while (p_ < src_.size()) {
                char ch = src_[p_++];
                if (ch == c) {
                    if (p_ < src_.size() && src_[p_] == c) { ++p_; value += c; }
                    else { cur_ = {c == 96 ? TokenKind::name : TokenKind::string, std::move(value)}; return; }
                } else value += ch;
            }
            fail("syntax_error","unterminated quoted token");
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 128) {
            while (p_ < src_.size()) {
                unsigned char t = src_[p_];
                if (!std::isalnum(t) && t != '_' && t < 128) break;
                ++p_;
            }
            cur_ = {TokenKind::name, std::string(src_.substr(start,p_-start))}; return;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '+' || c == '.') {
            while (p_ < src_.size() && std::string_view("0123456789.eE+-").find(src_[p_]) != std::string_view::npos) ++p_;
            cur_ = {TokenKind::number, std::string(src_.substr(start,p_-start))}; return;
        }
        if ((c == '<' || c == '>' || c == '!') && p_ < src_.size() && src_[p_] == '=') ++p_;
        cur_ = {TokenKind::symbol,std::string(src_.substr(start,p_-start))};
    }
public:
    explicit Tokens(std::string_view s) : src_(s) { next(); }
    bool is(std::string_view s) const {
        if (cur_.kind == TokenKind::name) return lower(cur_.value) == s;
        return cur_.kind == TokenKind::symbol && cur_.value == s;
    }
    bool eat(std::string_view s) { if (!is(s)) return false; next(); return true; }
    void need(std::string_view s) { if (!eat(s)) fail("syntax_error","expected " + std::string(s)); }
    Token pop() { auto t = std::move(cur_); next(); return t; }
    std::string name() {
        if (cur_.kind != TokenKind::name) fail("syntax_error","expected identifier");
        return pop().value;
    }
    Key number() {
        if (cur_.kind != TokenKind::number) fail("type_mismatch","expected integer");
        return integer(pop().value);
    }
    uint32_t width() {
        need("("); Key w = number(); need(")");
        if (w <= 0 || static_cast<uint64_t>(w) > UINT32_MAX) fail("invalid_dimension","invalid column width");
        return w;
    }
    void finish() {
        eat(";");
        if (cur_.kind != TokenKind::end) fail("unsupported_sql","unexpected trailing SQL");
    }
    Token literal() {
        if (eat("[")) {
            std::string body = "[";
            if (!eat("]")) {
                do {
                    if (cur_.kind != TokenKind::number && cur_.kind != TokenKind::name)
                        fail("invalid_vector","expected numeric component");
                    body += pop().value; body += ',';
                } while (eat(","));
                need("]"); body.pop_back();
            }
            body += ']';
            return {TokenKind::string,std::move(body)};
        }
        if (cur_.kind != TokenKind::number && cur_.kind != TokenKind::string)
            fail("type_mismatch","expected scalar or vector literal");
        return pop();
    }
};

inline Vec parse_vector(const std::string &s, uint32_t width) {
    const char *p = s.data(), *end = p + s.size();
    auto skip = [&] { while (p < end && std::isspace(static_cast<unsigned char>(*p))) ++p; };
    skip();
    if (p == end || *p++ != '[') fail("invalid_vector","expected vector array");
    Vec v;
    v.reserve(std::min<size_t>(width,s.size()/2+1));
    skip();
    if (p < end && *p != ']') {
        for (;;) {
            skip();
            const char *begin = p;
            if (p < end && *p == '+') {
                ++p;
                if (p==end || *p=='+' || *p=='-') fail("invalid_vector","invalid numeric sign");
            }
            float f = 0;
            auto [tail, ec] = std::from_chars(p,end,f,std::chars_format::general);
            if (ec == std::errc::result_out_of_range) {
                char *last = nullptr; f = std::strtof(begin,&last); tail = last;
            } else if (ec != std::errc()) fail("invalid_vector","invalid vector number");
            if (tail <= p || !std::isfinite(f)) fail("invalid_vector","nonfinite float32");
            v.push_back(f); p = tail; skip();
            if (p == end || *p != ',') break;
            ++p;
        }
    }
    if (p == end || *p++ != ']') fail("invalid_vector","expected closing bracket");
    skip();
    if (p != end) fail("invalid_vector","trailing vector input");
    if (v.size() != width) fail("dimension_mismatch","incorrect vector dimension");
    return v;
}

inline Value convert(const Column &c, const Token &lit) {
    if (c.type == Type::integer) {
        if (lit.kind != TokenKind::number) fail("type_mismatch","expected BIGINT");
        return integer(lit.value);
    }
    if (lit.kind != TokenKind::string) fail("type_mismatch","expected quoted value");
    if (c.type == Type::vector) return parse_vector(lit.value,c.width);
    size_t chars = 0;
    for (unsigned char b : lit.value) if ((b & 0xc0) != 0x80) ++chars;
    if (chars > c.width) fail("value_too_long","VARCHAR character limit exceeded");
    return lit.value;
}
struct Predicate {
    unsigned col;
    std::string op;
    Value value;
    bool test(const Row &row) const {
        int n = scalar_compare(row[col],value);
        if (op == "=") return !n;
        if (op == "<") return n < 0;
        if (op == "<=") return n <= 0;
        if (op == ">") return n > 0;
        return n >= 0;
    }
};
inline std::vector<Predicate> conditions(Tokens &in, const Table &t) {
    std::vector<Predicate> ps;
    if (in.eat("where")) {
        do {
            unsigned c = t.col(in.name());
            if (t.cols[c].type == Type::vector) fail("type_mismatch","vector predicate unsupported");
            auto op = in.pop();
            if (op.kind != TokenKind::symbol || (op.value != "=" && op.value != "<" && op.value != "<=" &&
                    op.value != ">" && op.value != ">=")) fail("unsupported_sql","unsupported comparison");
            ps.push_back({c,op.value,convert(t.cols[c],in.literal())});
        } while (in.eat("and"));
    }
    return ps;
}
inline bool matches(const Row &row,const std::vector<Predicate> &pred) {
    return std::all_of(pred.begin(),pred.end(),[&](const auto &p){return p.test(row);});
}

struct Expr {
    std::string name, label;
    std::optional<Token> literal;
    unsigned col = 0;
    Vec query;
    bool distance() const { return literal.has_value(); }
    void bind(const Table &t) {
        col = t.col(name);
        if (distance()) {
            if (t.cols[col].type != Type::vector) fail("type_mismatch","L2_DISTANCE expects VECTOR");
            query = std::get<Vec>(convert(t.cols[col],*literal));
        }
    }
    double squared(const Row &r) const {
        const auto &v = std::get<Vec>(r[col]);
        return squared_distance(v.data(),query.data(),query.size());
    }
};
inline Expr expression(Tokens &in) {
    std::string n = in.name();
    Expr e{};
    if (lower(n) == "l2_distance" && in.eat("(")) {
        e.name = in.name(); in.need(","); e.literal = in.literal(); in.need(")");
        e.label = "L2_DISTANCE(" + e.name + ", '" + e.literal->value + "')";
    } else { e.name=n; e.label=n; }
    return e;
}
inline std::pair<std::vector<Column>,uint32_t> schema(Tokens &in) {
    in.need("(");
    std::vector<Column> cols;
    std::set<std::string> names;
    std::string primary;
    bool have_vec = false;
    do {
        if (in.eat("primary")) {
            in.need("key"); in.need("(");
            if (!primary.empty()) fail("invalid_schema","multiple primary keys");
            primary = lower(in.name()); in.need(")");
        } else {
            Column c{in.name(),Type::integer,0};
            if (!names.insert(lower(c.name)).second) fail("invalid_schema","duplicate column");
            if (in.eat("bigint")) {}
            else if (in.eat("varchar")) { c.type=Type::text; c.width=in.width(); }
            else if (in.eat("vector")) {
                if (have_vec) fail("invalid_schema","at most one vector column");
                have_vec = true; c.type=Type::vector; c.width=in.width();
            } else fail("unsupported_sql","unsupported type");
            if (in.eat("primary")) {
                in.need("key"); if (!primary.empty()) fail("invalid_schema","multiple primary keys");
                primary=lower(c.name);
            }
            cols.push_back(std::move(c));
        }
    } while (in.eat(","));
    in.need(")");
    for (unsigned i=0; i<cols.size(); ++i)
        if (lower(cols[i].name)==primary && cols[i].type==Type::integer) return {std::move(cols),i};
    fail("invalid_schema","one BIGINT primary key required");
}
} // namespace mv

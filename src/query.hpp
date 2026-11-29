#pragma once
#include "store.hpp"
#include "sql.hpp"
#include "exact.hpp"
#include <cstdlib>
#include <numeric>

namespace mv {
inline bool enabled(const char *name) {
    const char *s=std::getenv(name);
    return s && std::string_view(s)=="1";
}
struct Order { Expr expr; bool desc; };
struct Select {
    std::vector<Expr> projection;
    std::vector<Order> order;
    std::vector<Predicate> where;
    size_t limit=std::numeric_limits<size_t>::max();
};
inline Json project(const Row &r, const std::vector<Expr> &p) {
    Json line = Json::array();
    for (const auto &e : p)
        line.push_back(e.distance() ? Json(std::sqrt(e.squared(r))) : json_value(r[e.col]));
    return line;
}
// A bounded snapshot for one table. The primary-key-to-disk directory remains
// authoritative. Any write or rollback discards the snapshot before its next use.
class Search {
    Store &db_;
    const bool no_flat_ = enabled("MV_NO_FLAT"), no_heap_ = enabled("MV_FULL_SORT"),
               no_postings_ = enabled("MV_NO_POSTINGS");
    size_t budget_ = 8u << 20;
    struct Flat {
        Table *owner=nullptr;
        std::vector<Key> keys;
        Vec vectors;
        int grouped=-1;
        std::map<Value, std::vector<uint32_t>> groups;
    } flat_;
    bool prepare(Table &t) {
        if (no_flat_ || t.vector_col < 0) return false;
        if (flat_.owner == &t) return true;
        size_t dim=t.cols[t.vector_col].width;
        if (t.rows.size() > budget_/(dim*sizeof(float)+sizeof(Key))) return false;
        flat_={};
        flat_.keys.reserve(t.rows.size());
        flat_.vectors.reserve(t.rows.size()*dim);
        for (auto [key,ref] : t.rows) {
            auto r=db_.row(t,key,ref);
            const auto &v=std::get<Vec>(r[t.vector_col]);
            flat_.keys.push_back(key);
            flat_.vectors.insert(flat_.vectors.end(),v.begin(),v.end());
        }
        flat_.owner=&t;
        return true;
    }
    bool postings(Table &t,unsigned col) {
        if (no_postings_) return false;
        if (flat_.grouped==static_cast<int>(col)) return true;
        flat_.groups.clear(); flat_.grouped=-1;
        size_t bytes=flat_.keys.size()*sizeof(Key)+flat_.vectors.size()*sizeof(float);
        for (uint32_t i=0;i<flat_.keys.size();++i) {
            auto key=flat_.keys[i];
            auto r=db_.row(t,key,t.rows.at(key));
            auto [it,created]=flat_.groups.try_emplace(r[col]);
            if (created) {
                auto str=std::get_if<std::string>(&r[col]);
                bytes+=128+(str?str->size():0);
            }
            auto &ids=it->second;
            auto cap=ids.capacity();
            ids.push_back(i);
            bytes+=(ids.capacity()-cap)*sizeof(uint32_t);
            if (bytes>budget_) { flat_.groups.clear(); return false; }
        }
        flat_.grouped=static_cast<int>(col);
        return true;
    }
    template<class Callback> static void scan(const Table &t, const std::vector<Predicate> &ps, Callback visit) {
        for (const auto &p:ps) {
            if (p.col==t.pk && p.op=="=") {
                auto i=t.rows.find(std::get<Key>(p.value));
                if (i!=t.rows.end()) visit(i->first,i->second);
                return;
            }
        }
        for (auto [key,ref]:t.rows) if (!visit(key,ref)) break;
    }
    int compare_distance(const Table &t,const Expr &e,double a,Key ka,double b,Key kb) {
        if (ka==kb || (!a && !b)) return 0;
        // Bound both subtraction/squaring and sequential summation errors.
        double tolerance=std::max(a,b)*(8+2*double(e.query.size()))*std::numeric_limits<double>::epsilon();
        if (std::abs(a-b)>tolerance) return a<b?-1:1;
        auto va=db_.row(t,ka,t.rows.at(ka)), vb=db_.row(t,kb,t.rows.at(kb));
        return compare_words(exact_squared(std::get<Vec>(va[e.col]),e.query),
                             exact_squared(std::get<Vec>(vb[e.col]),e.query));
    }
    Json nearest(Table &t,const Select &q) {
        using Hit=std::pair<double,Key>;
        std::vector<Hit> hits;
        const auto &e=q.order.front().expr;
        auto less=[&](const Hit &a,const Hit &b) {
            int n=compare_distance(t,e,a.first,a.second,b.first,b.second);
            return n ? n<0 : a.second<b.second;
        };
        auto record=[&](Key k,double d) {
            Hit h{d,k};
            if (no_heap_) { hits.push_back(h); return; }
            if (hits.size()<q.limit) { hits.push_back(h); std::push_heap(hits.begin(),hits.end(),less); }
            else if (less(h,hits.front())) {
                std::pop_heap(hits.begin(),hits.end(),less); hits.back()=h;
                std::push_heap(hits.begin(),hits.end(),less);
            }
        };
        const auto dim=e.query.size();
        const bool eligible=q.where.empty() || (q.where.size()==1 && q.where[0].op=="=");
        bool found_fast=false;
        if (eligible && prepare(t)) {
            auto visit=[&](size_t i) {
                record(flat_.keys[i],squared_distance(flat_.vectors.data()+i*dim,e.query.data(),dim));
            };
            if (q.where.empty()) {
                for (size_t i=0;i<flat_.keys.size();++i) visit(i);
                found_fast=true;
            } else if (postings(t,q.where[0].col)) {
                auto it=flat_.groups.find(q.where[0].value);
                if (it!=flat_.groups.end()) for (auto i:it->second) visit(i);
                found_fast=true;
            }
        }
        if (!found_fast) scan(t,q.where,[&](Key key,Ref ref) {
            auto row=db_.row(t,key,ref);
            if (matches(row,q.where)) record(key,e.squared(row));
            return true;
        });
        std::sort(hits.begin(),hits.end(),less);
        if (hits.size()>q.limit) hits.resize(q.limit);
        Json rows=Json::array();
        for (auto [_,key]:hits) rows.push_back(project(db_.row(t,key,t.rows.at(key)),q.projection));
        return rows;
    }
public:
    explicit Search(Store &db) : db_(db) {
        if (const char *s=std::getenv("MV_CACHE_BYTES")) {
            Key n=integer(s); if (n>=0) budget_=static_cast<size_t>(n);
        }
        for (const auto &t:db_.tables()) if (!t->index_name.empty()) prepare(*t);
    }
    void reset() { flat_={}; }
    void build(Table &t) { prepare(t); }
    Json run(Table &t,const Select &q) {
        Json cols=Json::array(),rows=Json::array();
        for (const auto &e:q.projection) cols.push_back(e.label);
        if (!q.limit) return {{"columns",cols},{"rows",rows}};
        if (q.order.size()==1 && !q.order[0].desc && q.order[0].expr.distance() &&
            q.limit!=std::numeric_limits<size_t>::max()) {
            rows=nearest(t,q);
        } else if (q.order.empty()) {
            scan(t,q.where,[&](Key key,Ref ref) {
                auto r=db_.row(t,key,ref);
                if (matches(r,q.where)) rows.push_back(project(r,q.projection));
                return rows.size()<q.limit;
            });
        } else {
            // Sort a disk-sized VARCHAR column using bounded prefixes. Equal long
            // prefixes are resolved against the original records on demand.
            using SortValue=std::variant<Key,std::string,double>;
            constexpr size_t prefix_bytes=48;
            struct Item { Key key; Ref ref; std::vector<SortValue> values; };
            std::vector<Item> buffer;
            auto less=[&](const Item &a,const Item &b) {
                for (size_t j=0;j<q.order.size();++j) {
                    if (q.order[j].expr.distance()) {
                        int n=compare_distance(t,q.order[j].expr,std::get<double>(a.values[j]),a.key,
                                               std::get<double>(b.values[j]),b.key);
                        if (n) return q.order[j].desc?n>0:n<0;
                        continue;
                    }
                    if (const auto *s=std::get_if<std::string>(&a.values[j]); s && *s==std::get<std::string>(b.values[j]) && s->size()==prefix_bytes) {
                        auto col=q.order[j].expr.col;
                        auto ra=db_.row(t,a.key,a.ref), rb=db_.row(t,b.key,b.ref);
                        int cmp=scalar_compare(ra[col],rb[col]);
                        if (cmp) return q.order[j].desc?cmp>0:cmp<0;
                        continue;
                    }
                    if (a.values[j]==b.values[j]) continue;
                    return q.order[j].desc ? a.values[j]>b.values[j] : a.values[j]<b.values[j];
                }
                return a.key<b.key;
            };
            scan(t,q.where,[&](Key key,Ref ref) {
                auto row=db_.row(t,key,ref);
                if (!matches(row,q.where)) return true;
                Item x{key,ref,{}};
                for (const auto &o:q.order) {
                    if (o.expr.distance()) x.values.emplace_back(o.expr.squared(row));
                    else if (auto v=std::get_if<Key>(&row[o.expr.col])) x.values.emplace_back(*v);
                    else x.values.emplace_back(std::get<std::string>(row[o.expr.col]).substr(0,prefix_bytes));
                }
                if (q.limit==std::numeric_limits<size_t>::max()) buffer.push_back(std::move(x));
                else if (buffer.size()<q.limit) {
                    buffer.push_back(std::move(x)); std::push_heap(buffer.begin(),buffer.end(),less);
                } else if (less(x,buffer.front())) {
                    std::pop_heap(buffer.begin(),buffer.end(),less); buffer.back()=std::move(x);
                    std::push_heap(buffer.begin(),buffer.end(),less);
                }
                return true;
            });
            std::sort(buffer.begin(),buffer.end(),less);
            for (const auto &x:buffer) rows.push_back(project(db_.row(t,x.key,x.ref),q.projection));
        }
        return {{"columns",std::move(cols)},{"rows",std::move(rows)}};
    }
};
} // namespace mv

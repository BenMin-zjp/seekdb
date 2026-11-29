#pragma once
#include "store.hpp"
#include "sql.hpp"
#include "exact.hpp"
#include "fp_screen.hpp"
#include <cstdio>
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
               no_postings_ = enabled("MV_NO_POSTINGS"), no_mapping_=enabled("MV_NO_MAPPING"),
               no_reuse_=enabled("MV_NO_PROJECT_REUSE");
    const bool float_screen_=!enabled("MV_NO_FP_SCREEN");
    const bool verify_=enabled("MV_CERT_VERIFY_ALL"), stats_=verify_ || enabled("MV_CERT_STATS");
    uint64_t shortlisted_=0,rejected_=0,checked_=0;
    const bool wal_stats_=enabled("MV_WAL_STATS");
    uint64_t copied20_=0,copied_raw_=0,mapped20_=0,mapped_raw_=0,mapped_decodes_=0;
    size_t budget_ = 8u << 20;
    struct Flat {
        Table *owner=nullptr;
        std::vector<Key> keys;
        Vec vectors;
        JournalMap mapping;
        std::vector<uint32_t> offsets;
        std::vector<uint8_t> packed20;
        Vec decode_buffer;
        int grouped=-1;
        ScanRange range;
        std::map<Value, std::vector<uint32_t>> groups;
    } flat_;
    const char *address(size_t i,size_t dim) {
        if (!flat_.mapping) return reinterpret_cast<const char *>(flat_.vectors.data()+i*dim);
        const char *source=flat_.mapping.get()+flat_.offsets[i];
        if (flat_.packed20.empty() || !flat_.packed20[i]) return source;
        if (wal_stats_) ++mapped_decodes_;
        decode_vector20(source,dim,flat_.decode_buffer.data());
        return reinterpret_cast<const char *>(flat_.decode_buffer.data());
    }
    bool prepare(Table &t) {
        if (no_flat_ || t.vector_col < 0) return false;
        if (flat_.owner == &t) return true;
        size_t dim=t.cols[t.vector_col].width;
        const size_t count=t.rows.size();
        if (count>UINT32_MAX) return false;
        flat_={};
        const bool packed=t.saw_packed20 && std::any_of(t.rows.begin(),t.rows.end(),
            [](const auto &entry) { return entry.second.packed20; });
        const bool fits_copy=count<=budget_/(dim*sizeof(float)+sizeof(Key));
        // Expand a compact table once when its canonical snapshot fits. It replaces
        // the journal mapping, so the same coordinates never occupy two snapshots.
        if (!no_mapping_ && !(packed && fits_copy)) {
            const size_t per_row=sizeof(Key)+sizeof(uint32_t)+(packed ? sizeof(uint8_t) : 0);
            const size_t scratch=packed ? dim*sizeof(float) : 0;
            if (scratch<=budget_ && count<=(budget_-scratch)/per_row)
                flat_.mapping=db_.map_prefix(budget_-scratch-count*per_row);
        }
        if (flat_.mapping) {
            flat_.offsets.reserve(count);
            if (packed) {
                flat_.packed20.reserve(count);
                flat_.decode_buffer.resize(dim);
            }
        } else {
            if (!fits_copy) return false;
            flat_.vectors.resize(count*dim);
        }
        flat_.keys.reserve(count);
        for (auto [key,ref] : t.rows) {
            flat_.keys.push_back(key);
            auto bytes=db_.field(t,ref,t.vector_col,flat_.mapping);
            if (wal_stats_) {
                if (flat_.mapping) ++(ref.packed20 ? mapped20_ : mapped_raw_);
                else ++(ref.packed20 ? copied20_ : copied_raw_);
            }
            if (flat_.mapping) {
                flat_.offsets.push_back(static_cast<uint32_t>(bytes.data()-flat_.mapping.get()));
                if (packed) flat_.packed20.push_back(ref.packed20);
            } else {
                float *dest=flat_.vectors.data()+(flat_.keys.size()-1)*dim;
                load_vector(bytes.data(),dim,ref.packed20,dest);
            }
        }
#if defined(__x86_64__)
        if (float_screen_ && vectorized_kernel()) {
            for (size_t i=0;i<count;++i) flat_.range.observe(address(i,dim),dim);
        }
#endif
        flat_.owner=&t;
        return true;
    }
    bool postings(Table &t,unsigned col) {
        if (no_postings_) return false;
        if (flat_.grouped==static_cast<int>(col)) return true;
        flat_.groups.clear(); flat_.grouped=-1;
        size_t bytes=flat_.keys.size()*sizeof(Key)+flat_.vectors.size()*sizeof(float)
                     +flat_.offsets.size()*sizeof(uint32_t)+flat_.mapping.get_deleter().length
                     +flat_.packed20.size()+flat_.decode_buffer.size()*sizeof(float);
        for (uint32_t i=0;i<flat_.keys.size();++i) {
            auto key=flat_.keys[i];
            Value value=key;
            if (col!=t.pk) {
                auto bytes=db_.field(t,t.rows.at(key),col,flat_.mapping);
                if (t.cols[col].type==Type::integer) value=Reader{bytes}.get<Key>();
                else value=std::string(bytes);
            }
            auto [it,created]=flat_.groups.try_emplace(std::move(value));
            if (created) {
                auto str=std::get_if<std::string>(&it->first);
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
#if defined(__x86_64__)
            bool screened=false;
            double factor=1.0,last=-1.0,threshold=0.0;
            std::optional<Key> exact_guard; Words guard_words{};Vec verify_values;
            if (float_screen_ && !no_heap_ && vectorized_kernel()) {
                ScanRange query_range;query_range.observe(reinterpret_cast<const char *>(e.query.data()),dim);
                screened=float_scan_allowed(flat_.range,query_range,dim);
                if (screened) factor=float_screen_factor(dim);
            }
#endif
            auto visit=[&](size_t i) {
                const char *row=address(i,dim);
#if defined(__x86_64__)
                if (screened && hits.size()==q.limit) {
                    const double radius=hits.front().first;
                    if (last!=radius) {
                        last=radius;threshold=std::nextafter(radius*factor,std::numeric_limits<double>::infinity());
                    }
                    const float approx=approximate_squared(row,e.query.data(),dim);
                    if (stats_) ++shortlisted_;
                    if (std::isfinite(approx) && double(approx)>threshold) {
                        if (stats_) ++rejected_;
                        if (verify_) {
                            const Key guard=hits.front().second;
                            if (!exact_guard || *exact_guard!=guard) {
                                auto full=db_.row(t,guard,t.rows.at(guard));
                                guard_words=exact_squared(std::get<Vec>(full[e.col]),e.query);exact_guard=guard;
                            }
                            verify_values.resize(dim);std::memcpy(verify_values.data(),row,dim*sizeof(float));
                            if (compare_words(exact_squared(verify_values,e.query),guard_words)<=0)
                                fail("internal_error","unjustified FP32 rejection");
                            ++checked_;
                        }
                        return;
                    }
                }
#endif
                record(flat_.keys[i],squared_distance(row,e.query.data(),dim));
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
        std::vector<bool> reuse;
        for (const auto &p:q.projection) reuse.push_back(!no_reuse_ && p.distance() && p.col==e.col && p.query==e.query);
        for (auto [distance,key]:hits) {
            if (no_reuse_) { rows.push_back(project(db_.row(t,key,t.rows.at(key)),q.projection)); continue; }
            Json line=Json::array();
            std::optional<Row> row;
            for (size_t i=0;i<q.projection.size();++i) {
                const auto &p=q.projection[i];
                if (reuse[i]) line.push_back(std::sqrt(distance));
                else if (!p.distance() && p.col==t.pk) line.push_back(key);
                else {
                    if (!row) row=db_.row(t,key,t.rows.at(key));
                    line.push_back(p.distance()?Json(std::sqrt(p.squared(*row))):json_value((*row)[p.col]));
                }
            }
            rows.push_back(std::move(line));
        }
        return rows;
    }
public:
    explicit Search(Store &db) : db_(db) {
        if (const char *s=std::getenv("MV_CACHE_BYTES")) {
            Key n=integer(s); if (n>=0) budget_=static_cast<size_t>(n);
        }
        for (const auto &t:db_.tables()) if (!t->index_name.empty()) prepare(*t);
    }
    ~Search() {
        if (wal_stats_)
            std::fprintf(stderr,"MV_WAL_SNAPSHOT %llu %llu %llu %llu %llu\n",
                static_cast<unsigned long long>(copied20_),static_cast<unsigned long long>(copied_raw_),
                static_cast<unsigned long long>(mapped20_),static_cast<unsigned long long>(mapped_raw_),
                static_cast<unsigned long long>(mapped_decodes_));
        if (stats_ && shortlisted_)
            std::fprintf(stderr,"MV_FP_STATS %llu %llu %llu\n",static_cast<unsigned long long>(shortlisted_),
                         static_cast<unsigned long long>(rejected_),static_cast<unsigned long long>(checked_));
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

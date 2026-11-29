#include "query.hpp"
#include "request.hpp"
#include <iostream>
namespace mv {
class Engine {
    Store store_;
    Search search_;
    bool tx_=false;
    void apply(const std::vector<Change> &changes) {
        if (!changes.empty()) { search_.reset(); store_.apply(changes,tx_); }
    }
    Json create(Tokens &in) {
        if (in.eat("table")) {
            auto name=in.name(); auto [cols,pk]=schema(in); in.finish();
            apply({store_.define(name,pk,cols)});
        } else {
            in.need("vector"); in.need("index"); auto name=in.name(); in.need("on");
            auto &t=store_.table(in.name()); in.need("("); unsigned c=t.col(in.name()); in.need(")"); in.finish();
            if (t.cols[c].type!=Type::vector) fail("type_mismatch","index requires VECTOR");
            for (const auto &p:store_.tables())
                if (lower(p->index_name)==lower(name)) fail("index_exists","duplicate index name");
            if (!t.index_name.empty()) fail("index_exists","column already has an index");
            apply({{Op::index,t.id,0,name}}); search_.build(t);
        }
        return Json::object();
    }
    Json insert(Tokens &in) {
        in.need("into"); auto &t=store_.table(in.name());
        std::vector<unsigned> order;
        if (in.eat("(")) {
            do { order.push_back(t.col(in.name())); } while (in.eat(","));
            in.need(")");
            if (order.size()!=t.cols.size() || std::set<unsigned>(order.begin(),order.end()).size()!=order.size())
                fail("invalid_columns","every column must be present exactly once");
        } else {
            order.resize(t.cols.size()); std::iota(order.begin(),order.end(),0);
        }
        in.need("values");
        std::vector<Change> changes;
        std::set<Key> seen;
        do {
            in.need("("); Row row(t.cols.size());
            for (size_t j=0;j<order.size();++j) {
                if (j) in.need(",");
                auto c=order[j]; row[c]=convert(t.cols[c],in.literal());
            }
            in.need(")"); Key key=std::get<Key>(row[t.pk]);
            if (t.rows.count(key) || !seen.insert(key).second) fail("duplicate_key","duplicate primary key");
            changes.push_back({Op::put,t.id,key,pack_row(t,row)});
        } while (in.eat(","));
        in.finish(); apply(changes);
        return {{"affected_rows",changes.size()}};
    }
    Json modify(Tokens &in,bool update) {
        if (!update) in.need("from");
        auto &t=store_.table(in.name());
        std::map<unsigned,Value> values;
        if (update) {
            in.need("set");
            do {
                auto c=t.col(in.name()); in.need("=");
                if (c==t.pk) fail("unsupported_sql","primary key updates are unsupported");
                if (!values.emplace(c,convert(t.cols[c],in.literal())).second)
                    fail("invalid_columns","duplicate assignment");
            } while (in.eat(","));
        }
        auto where=conditions(in,t); in.finish();
        std::vector<Change> changes;
        size_t pending_bytes=0, affected=0;
        auto flush=[&] {
            if (!changes.empty()) {
                store_.apply(changes,true); changes.clear(); pending_bytes=0;
            }
        };
        auto visit=[&](Key key,Ref ref) {
            auto row=store_.row(t,key,ref);
            if (!matches(row,where)) return;
            for (const auto &[c,v]:values) row[c]=v;
            changes.push_back({update?Op::put:Op::erase,t.id,key,update?pack_row(t,row):std::string()});
            ++affected; pending_bytes+=changes.back().body.size()+sizeof(Change);
            if (pending_bytes>=256*1024) flush();
        };
        auto pk=std::find_if(where.begin(),where.end(),[&](const Predicate &p){return p.col==t.pk && p.op=="=";});
        auto checkpoint=store_.mark();
        search_.reset();
        try {
            if (pk!=where.end()) {
                auto i=t.rows.find(std::get<Key>(pk->value)); if (i!=t.rows.end()) visit(i->first,i->second);
            } else {
                for (auto it=t.rows.begin(); it!=t.rows.end();) {
                    auto [key,ref]=*it++; visit(key,ref);
                }
            }
            flush(); if (!tx_) store_.commit();
        } catch (const SqlError &) { store_.restore(checkpoint); throw; }
        return {{"affected_rows",affected}};
    }
    Json select(Tokens &in) {
        Select q;
        const bool star=in.eat("*");
        if (!star) {
            do {
                auto e=expression(in);
                if (in.eat("as")) e.label=in.name();
                q.projection.push_back(std::move(e));
            } while (in.eat(","));
        }
        in.need("from"); auto &t=store_.table(in.name());
        if (star) for (const auto &c:t.cols) { Expr e{}; e.name=e.label=c.name; q.projection.push_back(std::move(e)); }
        for (auto &e:q.projection) e.bind(t);
        q.where=conditions(in,t);
        if (in.eat("order")) {
            in.need("by");
            do {
                auto e=expression(in);
                if (!e.distance()) {
                    auto alias=std::find_if(q.projection.begin(),q.projection.end(),[&](const Expr &p){
                        return lower(p.label)==lower(e.name);
                    });
                    if (alias!=q.projection.end()) e=*alias;
                }
                e.bind(t);
                if (!e.distance() && t.cols[e.col].type==Type::vector) fail("type_mismatch","vector ordering requires distance");
                bool desc=in.eat("desc"); if (!desc) in.eat("asc");
                q.order.push_back({std::move(e),desc});
            } while (in.eat(","));
        }
        if (in.eat("limit")) {
            auto n=in.number(); if (n<0) fail("invalid_limit","negative LIMIT");
            q.limit=static_cast<size_t>(n);
        }
        in.finish(); return search_.run(t,q);
    }
public:
    explicit Engine(const std::string &dir) : store_(dir),search_(store_) {}
    void close() { if (tx_) { store_.rollback(); search_.reset(); tx_=false; } }
    Json execute(std::string_view sql) {
        Tokens in(sql);
        if (in.eat("select")) return select(in);
        if (in.eat("insert")) return insert(in);
        if (in.eat("create")) return create(in);
        if (in.eat("update")) return modify(in,true);
        if (in.eat("delete")) return modify(in,false);
        if (in.eat("begin")) {
            in.finish(); if (tx_) fail("transaction_active","nested transaction");
            tx_=true;
        } else if (in.eat("commit")) {
            in.finish(); if (!tx_) fail("no_transaction","no active transaction");
            store_.commit(); tx_=false;
        } else if (in.eat("rollback")) {
            in.finish(); if (!tx_) fail("no_transaction","no active transaction");
            close();
        } else fail("unsupported_sql","unsupported SQL statement");
        return Json::object();
    }
};
} // namespace mv

int main(int argc,char **argv) {
    using namespace mv;
    std::ios::sync_with_stdio(false); std::cin.tie(nullptr);
    if (argc==2 && std::string_view(argv[1])=="--kernel") {
        std::cout << (vectorized_kernel()?"avx2":"scalar") << '\n'; return 0;
    }
    if (argc!=1 && (argc!=3 || std::string_view(argv[1])!="--data-dir")) return 2;
    try {
        Engine engine(argc==3?argv[2]:"/data");
        std::cout << "{\"type\":\"ready\"}\n" << std::flush;
        std::string line;
        const bool plain_requests=!enabled("MV_GENERAL_JSON");
        size_t minimum_plain_bytes=0;
        if (const char *setting=std::getenv("MV_PLAIN_MIN_BYTES")) {
            std::string_view text=setting;
            size_t bytes=0;
            auto [last,error]=std::from_chars(text.data(),text.data()+text.size(),bytes);
            if (error==std::errc{} && last==text.data()+text.size()) minimum_plain_bytes=bytes;
        }
        while (std::getline(std::cin,line)) {
            Json id=nullptr, result;
            bool done=false;
            try {
                PlainExecute request;
                if (plain_requests && line.size()>=minimum_plain_bytes && RequestCursor(line).execute(request)) {
                    id=request.id;
                    result=engine.execute(request.sql);
                } else {
                    if (line.find('\0')!=std::string::npos) fail("invalid_request","unescaped NUL in JSON packet");
                    auto input=Json::parse(line); id=input.at("id");
                    auto op=input.at("op").get<std::string>();
                    if (op=="shutdown") { engine.close(); result=Json::object(); done=true; }
                    else if (op=="execute") {
                        auto mode=input.value("search_mode","exact");
                        if (mode!="exact" && mode!="ann") fail("invalid_mode","unknown search mode");
                        result=engine.execute(input.at("sql").get_ref<const std::string &>());
                    } else fail("invalid_request","unknown operation");
                }
                result["ok"]=true;
            } catch (const SqlError &e) {
                result={{"ok",false},{"error",{{"code",e.code},{"message",e.what()}}}};
            } catch (const Json::exception &e) {
                result={{"ok",false},{"error",{{"code","invalid_request"},{"message",e.what()}}}};
            }
            result["id"]=id;
            std::cout << result.dump(-1,' ',false,Json::error_handler_t::replace) << '\n' << std::flush;
            if (done) return 0;
        }
        engine.close();
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
    return 0;
}

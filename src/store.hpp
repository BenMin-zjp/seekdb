#pragma once
#include "model.hpp"
#include <array>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <span>
#include <system_error>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>

namespace mv {
enum class Op : uint8_t { create = 1, put, erase, index, put20 };
struct Change { Op op; uint32_t table; Key key; std::string body; };
struct UnmapJournal {
    size_t length=0;
    void operator()(const char *data) const noexcept { munmap(const_cast<char *>(data),length); }
};
using JournalMap=std::unique_ptr<const char,UnmapJournal>;
class Store {
    static constexpr uint64_t footer = 0x31676f4c4244564dULL;
    static constexpr size_t record_header = 17;
    static constexpr size_t frame_header = 8;
    const bool pack_writes_ = [] {
        const char *s=std::getenv("MV_PACKED_WAL");
        return !s || std::string_view(s)=="1";
    }();
    int fd_ = -1;
    uint64_t end_ = 0, start_ = 0;
    bool pending_ = false;
    std::vector<std::unique_ptr<Table>> tables_;
    std::map<std::string, Table *> names_;
    struct Undo { Op op; uint32_t table; Key key; std::optional<Ref> before; };
    std::vector<Undo> undo_;
    std::array<char, 65536> window_{};
    uint64_t window_pos_ = 0;
    size_t window_size_ = 0;
    std::string scratch_;

    [[noreturn]] static void io_error(const char *what) {
        throw std::system_error(errno, std::generic_category(), what);
    }
    void write_at(uint64_t pos, std::string_view s) {
        while (!s.empty()) {
            ssize_t n = pwrite(fd_, s.data(), s.size(), pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) io_error("pwrite");
            pos += n;
            s.remove_prefix(n);
        }
    }
    void read_at(uint64_t pos, char *p, size_t len) const {
        while (len) {
            ssize_t n = pread(fd_, p, len, pos);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) io_error("pread");
            if (!n) throw std::runtime_error("unexpected end of journal");
            p += n; len -= n; pos += n;
        }
    }
    std::string_view view(uint64_t pos, size_t size) {
        if (!size) return {};
        if (size > window_.size()) {
            scratch_.resize(size);
            read_at(pos, scratch_.data(), size);
            return scratch_;
        }
        if (pos < window_pos_ || pos + size > window_pos_ + window_size_) {
            window_pos_ = pos;
            window_size_ = std::min<uint64_t>(window_.size(), end_ - pos);
            read_at(pos, window_.data(), window_size_);
        }
        return {window_.data() + (pos - window_pos_), size};
    }
    void truncate_at(uint64_t n) {
        if (ftruncate(fd_, n) < 0) io_error("ftruncate");
        end_ = n; window_size_ = 0;
    }
    void install(Op op, uint32_t tid, Key key, Ref body, bool remember) {
        if (op == Op::create) {
            Reader r{view(body.pos, body.size)};
            auto t = std::make_unique<Table>();
            t->id = tid; t->name = r.str(); t->pk = r.get<uint32_t>();
            uint32_t n = r.get<uint32_t>();
            for (uint32_t i = 0; i < n; ++i) {
                Column c{r.str(), static_cast<Type>(r.get<uint8_t>()), r.get<uint32_t>()};
                if (c.type == Type::vector) t->vector_col = i;
                t->cols.push_back(std::move(c));
            }
            if (tid != tables_.size()) throw std::runtime_error("invalid journal table id");
            names_.emplace(lower(t->name), t.get());
            tables_.push_back(std::move(t));
        } else {
            auto &t = *tables_.at(tid);
            if (op == Op::index) t.index_name = std::string(view(body.pos, body.size));
            else {
                auto it = t.rows.find(key);
                if (remember) undo_.push_back({op, tid, key, it == t.rows.end() ? std::nullopt : std::optional(it->second)});
                if (op == Op::put || op == Op::put20) {
                    body.packed20 = (op == Op::put20);
                    t.saw_packed20 |= body.packed20;
                    t.rows.insert_or_assign(key, body);
                }
                else if (op == Op::erase) t.rows.erase(key);
                else throw std::runtime_error("invalid journal operation");
                return;
            }
        }
        if (remember) undo_.push_back({op, tid, key, {}});
    }
    void replay() {
        uint64_t frame = 0;
        while (end_ - frame >= 2 * frame_header) {
            Reader start{view(frame, frame_header)};
            uint64_t size = start.get<uint64_t>();
            if (!size || size > end_ - frame - 2 * frame_header) break;
            uint64_t last = frame + frame_header + size;
            Reader tail{view(last, frame_header)};
            if (tail.get<uint64_t>() != (size ^ footer)) break;
            uint64_t p = frame + frame_header;
            while (p < last) {
                if (last-p < record_header) throw std::runtime_error("invalid journal record header");
                Reader h{view(p, record_header)};
                auto op = static_cast<Op>(h.get<uint8_t>());
                auto tid = h.get<uint32_t>(); auto key = h.get<Key>(); auto len = h.get<uint32_t>();
                p += record_header;
                if (len > last-p) throw std::runtime_error("invalid journal record length");
                install(op, tid, key, {p,len}, false);
                p += len;
            }
            frame = last + frame_header;
        }
        if (frame != end_) truncate_at(frame);
    }
public:
    struct Mark { uint64_t end, start; size_t undo_count; bool pending; };
    explicit Store(const std::filesystem::path &dir) {
        std::filesystem::create_directories(dir);
        fd_ = open((dir/"records.mv").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ < 0) io_error("open journal");
        struct stat st{};
        if (fstat(fd_, &st) != 0) io_error("fstat");
        end_ = st.st_size; replay();
    }
    ~Store() { if (fd_ >= 0) close(fd_); }
    Table &table(const std::string &name) {
        auto i = names_.find(lower(name));
        if (i == names_.end()) fail("unknown_table","unknown table: " + name);
        return *i->second;
    }
    bool exists(const std::string &name) const { return names_.count(lower(name)); }
    const auto &tables() const { return tables_; }
    Row row(const Table &table, Key key, Ref r) { return unpack_row(table, key, view(r.pos, r.size),r.packed20); }
    JournalMap map_prefix(size_t limit) const {
        if (!end_ || end_>limit || end_>UINT32_MAX) return {};
        auto memory=mmap(nullptr,end_,PROT_READ,MAP_SHARED,fd_,0);
        if (memory==MAP_FAILED) return {};
        return JournalMap(static_cast<const char *>(memory),UnmapJournal{size_t(end_)});
    }
    std::string_view field(const Table &t,Ref r,unsigned col,const JournalMap &mapping) {
        if (!mapping) return packed_field(t,view(r.pos,r.size),col,r.packed20);
        if (r.pos>mapping.get_deleter().length || r.size>mapping.get_deleter().length-r.pos)
            throw std::runtime_error("record outside mapped journal");
        return packed_field(t,{mapping.get()+r.pos,r.size},col,r.packed20);
    }

    Change put(const Table &t, Key key, const Row &row) const {
        const bool compact = pack_writes_ && t.vector_col >= 0 &&
                             can_pack_vector20(std::get<Vec>(row[t.vector_col]));
        return {compact ? Op::put20 : Op::put,t.id,key,pack_row(t,row,compact)};
    }
    Change define(const std::string &name, uint32_t pk, const std::vector<Column> &cols) const {
        if (exists(name)) fail("table_exists","table already exists");
        std::string body; append_string(body,name); append_binary(body,pk);
        append_binary<uint32_t>(body, cols.size());
        for (const auto &col : cols) {
            append_string(body,col.name); append_binary<uint8_t>(body,static_cast<uint8_t>(col.type));
            append_binary(body,col.width);
        }
        return {Op::create,static_cast<uint32_t>(tables_.size()),0,std::move(body)};
    }
    void apply(const std::vector<Change> &changes, bool explicit_tx) {
        if (changes.empty()) return;
        std::string bytes;
        std::vector<Ref> refs;
        refs.reserve(changes.size());
        uint64_t base = end_ + (pending_ ? 0 : frame_header);
        for (const auto &c : changes) {
            if (c.body.size() > UINT32_MAX) fail("value_too_long","record too long");
            append_binary<uint8_t>(bytes,static_cast<uint8_t>(c.op));
            append_binary(bytes,c.table); append_binary(bytes,c.key);
            append_binary<uint32_t>(bytes,c.body.size());
            refs.push_back({base+bytes.size(),static_cast<uint32_t>(c.body.size())});
            bytes += c.body;
        }
        if (!pending_) {
            std::string h(frame_header, '\0');
            start_ = end_; write_at(end_,h); end_ += h.size(); pending_ = true;
        }
        write_at(end_, bytes); end_ += bytes.size();
        for (size_t i = 0; i < changes.size(); ++i) {
            const auto &c = changes[i];
            install(c.op, c.table, c.key, refs[i], explicit_tx);
        }
        if (!explicit_tx) commit();
    }
    void commit() {
        if (!pending_) return;
        const uint64_t size = end_ - start_ - frame_header;
        std::string tag, header;
        append_binary(tag,size ^ footer); append_binary(header,size);
        write_at(end_,tag); end_ += tag.size();
        write_at(start_,header);
        if (fdatasync(fd_) < 0) io_error("fdatasync");
        pending_ = false; undo_.clear();
    }
    Mark mark() const { return {end_,start_,undo_.size(),pending_}; }
    void restore(Mark m) {
        while (undo_.size()>m.undo_count) {
            const auto i=undo_.back(); undo_.pop_back();
            auto &t = *tables_.at(i.table);
            if (i.op == Op::create) { names_.erase(lower(t.name)); tables_.pop_back(); }
            else if (i.op == Op::index) t.index_name.clear();
            else if (i.before) t.rows.insert_or_assign(i.key,*i.before);
            else t.rows.erase(i.key);
        }
        if (end_!=m.end) truncate_at(m.end);
        start_=m.start; pending_=m.pending;
    }
    void rollback() {
        if (pending_) restore({start_,start_,0,false});
    }
};
} // namespace mv

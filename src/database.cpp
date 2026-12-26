#include "jet4/database.h"
#include "jet4/allocator.h"
#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/validator.h"
#include "jet4/page.h"
#include "jet4/row.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/usage_map.h"
#include "jet4/endian.h"
#include <algorithm>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#endif
#include <cstring>
#include <fstream>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <vector>

namespace jet4 {

// Impl defined in header

static void init_page(Page& pg, std::uint32_t n, std::uint8_t type) {
    pg.number = n;
    pg.data.fill(0);
    pg.data[0] = type;
    pg.data[1] = 0x01;
    if (type == 0x01) {
        write_u16_le(pg.data.data() + 2, 4082);
        pg.data[12] = 0; pg.data[13] = 0;
    }
}

// Append a row to a usage-map *declaration* page.  Jet stores the declaration
// rows (inline maps or reference-map pointers) on dedicated data pages whose
// TDEF pointer is zero.  Never write these rows onto a table's data page: the
// slot array there describes real rows, and appending a map row corrupts it
// (this was the cause of the "bad row bounds" / "row start before slot array"
// corruption on pages that happened to be full).
static std::uint16_t actual_free_space(const Page& pg) {
    std::uint16_t nr = pg.num_rows();
    std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * nr);
    if (nr == 0) return static_cast<std::uint16_t>(PAGE_SIZE - slot_end);
    std::uint16_t last = pg.slot_offset(static_cast<std::size_t>(nr - 1));
    if (last > PAGE_SIZE || last < slot_end) return 0;
    return static_cast<std::uint16_t>(last - slot_end);
}

static std::pair<std::uint8_t,std::uint32_t> alloc_map_row(Database::Impl& impl,
                                                           const std::vector<std::uint8_t>& body) {
    // Find an existing usage-map declaration page with room for another row.
    for (auto& pg : impl.pages) {
        if (pg.number < 2) continue;
        if (!is_usage_map_declaration_page(pg)) continue;
        std::uint16_t nr = pg.num_rows();
        if (nr >= 255) continue;
        if (body.size() + 2 > actual_free_space(pg)) continue;
        std::uint16_t new_start = (nr == 0) ? PAGE_SIZE
            : static_cast<std::uint16_t>(pg.slot_offset(static_cast<std::size_t>(nr - 1)));
        if (new_start < body.size() + 2) continue;
        new_start = static_cast<std::uint16_t>(new_start - body.size());
        if (new_start < 14 + 2 * (nr + 1)) continue;
        std::memcpy(pg.data.data() + new_start, body.data(), body.size());
        write_u16_le(pg.data.data() + 14 + 2 * nr, new_start);
        write_u16_le(pg.data.data() + 12, static_cast<std::uint16_t>(nr + 1));
        write_u16_le(pg.data.data() + 2, static_cast<std::uint16_t>(new_start - (14 + 2 * (nr + 1))));
        return { static_cast<std::uint8_t>(nr), pg.number };
    }
    // Allocate a fresh usage-map declaration page (tdef_page == 0).
    std::uint32_t n = alloc_page(impl.pages);
    Page& pg = impl.pages[n];
    pg.data[0] = 0x01;
    pg.data[1] = 0x01;
    write_u16_le(pg.data.data() + 2, 4082);
    write_u32_le(pg.data.data() + 4, 0); // usage-map page, no table definition
    pg.data[12] = 0;
    pg.data[13] = 0;
    if (body.size() + 2 > actual_free_space(pg)) return {0, 0};
    std::uint16_t new_start = static_cast<std::uint16_t>(PAGE_SIZE - body.size());
    std::memcpy(pg.data.data() + new_start, body.data(), body.size());
    write_u16_le(pg.data.data() + 14, new_start);
    write_u16_le(pg.data.data() + 12, 1);
    write_u16_le(pg.data.data() + 2, static_cast<std::uint16_t>(new_start - 16));
    return {0, n};
}

namespace {

// Read-only LRU page cache.  This is what makes paged mode bounded: only
// cache_pages * 4 KiB of the file is resident, regardless of database size.
// POSIX builds read via pread(2) on a kept fd (no shared file position, so
// concurrent readers cannot disturb each other); Windows builds keep the
// mutex-guarded ifstream path.
class PageCache {
public:
    PageCache(const std::string& path, std::size_t capacity)
        : capacity_(capacity ? capacity : 64) {
#ifndef _WIN32
        fd_ = ::open(path.c_str(), O_RDONLY);
        if (fd_ < 0) return;
        struct stat st {};
        if (::fstat(fd_, &st) != 0) { ::close(fd_); fd_ = -1; return; }
        const auto bytes = static_cast<std::uint64_t>(st.st_size);
#else
        file_.open(path, std::ios::binary);
        if (!file_) return;
        file_.seekg(0, std::ios::end);
        const auto sz = file_.tellg();
        if (sz < 0) return;
        const auto bytes = static_cast<std::uint64_t>(sz);
#endif
        if (bytes > 2ULL * 1024 * 1024 * 1024) return; // Jet4 ceiling; also bounds u32 page count
        if (bytes % PAGE_SIZE != 0) return;
        valid_size_ = true;
        page_count_ = static_cast<std::uint32_t>(bytes / PAGE_SIZE);
    }

    ~PageCache() {
#ifndef _WIN32
        if (fd_ >= 0) ::close(fd_);
#endif
    }
    PageCache(const PageCache&) = delete;
    PageCache& operator=(const PageCache&) = delete;

    bool ok() const {
#ifndef _WIN32
        return fd_ >= 0;
#else
        return file_.is_open();
#endif
    }
    bool valid_size() const { return valid_size_; }
    std::uint32_t page_count() const { return page_count_; }

    Page get(std::uint32_t n) {
        std::lock_guard<std::mutex> lock(mu_);
        Page p;
        p.number = n;
        p.data.fill(0);
        auto it = map_.find(n);
        if (it != map_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second.it);
            return it->second.page;
        }
        if (n >= page_count_) return p;
#ifndef _WIN32
        if (fd_ < 0) return p;
        const off_t off = static_cast<off_t>(n) * static_cast<off_t>(PAGE_SIZE);
        std::size_t got = 0;
        while (got < PAGE_SIZE) {
            const ssize_t r = ::pread(fd_, p.data.data() + got, PAGE_SIZE - got,
                                      off + static_cast<off_t>(got));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { p.data.fill(0); return p; }
            got += static_cast<std::size_t>(r);
        }
#else
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(static_cast<std::uint64_t>(n) * PAGE_SIZE));
        file_.read(reinterpret_cast<char*>(p.data.data()), PAGE_SIZE);
        if (file_.gcount() != static_cast<std::streamsize>(PAGE_SIZE)) {
            p.data.fill(0);
            return p;
        }
#endif
        lru_.push_front(n);
        map_.emplace(n, Entry{p, lru_.begin()});
        while (map_.size() > capacity_) {
            const std::uint32_t victim = lru_.back();
            lru_.pop_back();
            map_.erase(victim);
        }
        return p;
    }

private:
    struct Entry {
        Page page;
        std::list<std::uint32_t>::iterator it;
    };

#ifndef _WIN32
    int fd_ = -1;
#else
    std::ifstream file_;
#endif
    std::size_t capacity_;
    std::uint32_t page_count_ = 0;
    bool valid_size_ = false;
    std::mutex mu_;
    std::list<std::uint32_t> lru_; // front = most recently used
    std::unordered_map<std::uint32_t, Entry> map_;
};

} // anon

namespace {

int catalog_column_index(const TableDef& msdef, const std::string& name) {
    for (const auto& c : msdef.columns) {
        if (c.name == name) return c.column_number;
    }
    return -1;
}

void set_named(std::vector<Value>& vals, const TableDef& msdef, const std::string& name,
               Value value) {
    const int idx = catalog_column_index(msdef, name);
    if (idx >= 0 && static_cast<std::size_t>(idx) < vals.size()) {
        vals[static_cast<std::size_t>(idx)] = std::move(value);
    }
}

Value bytes_or_null(const Bytes& b) {
    if (b.empty()) return Value{std::monostate{}};
    return Value{b};
}

Value text_or_null(const std::string& s) {
    if (s.empty()) return Value{std::monostate{}};
    return Value{s};
}

std::vector<Value> catalog_values(const TableDef& msdef, std::int32_t id,
                                  const std::string& name, const CatalogMeta& meta) {
    std::vector<Value> vals(msdef.columns.size(), std::monostate{});
    set_named(vals, msdef, "Id", static_cast<std::int32_t>(id));
    set_named(vals, msdef, "ParentId", static_cast<std::int32_t>(meta.parent_id));
    set_named(vals, msdef, "Name", name);
    set_named(vals, msdef, "Type", static_cast<std::int16_t>(meta.type));
    set_named(vals, msdef, "DateCreate", DateTime{meta.date_create});
    set_named(vals, msdef, "DateUpdate", DateTime{meta.date_update});
    set_named(vals, msdef, "Owner", bytes_or_null(meta.owner));
    set_named(vals, msdef, "Flags", static_cast<std::int32_t>(meta.flags));
    set_named(vals, msdef, "Database", text_or_null(meta.database));
    set_named(vals, msdef, "Connect", text_or_null(meta.connect));
    set_named(vals, msdef, "ForeignName", text_or_null(meta.foreign_name));
    set_named(vals, msdef, "RmtInfoShort", bytes_or_null(meta.rmt_short));
    set_named(vals, msdef, "RmtInfoLong", bytes_or_null(meta.rmt_long));
    set_named(vals, msdef, "Lv", bytes_or_null(meta.lv));
    set_named(vals, msdef, "LvProp", bytes_or_null(meta.lv_prop));
    set_named(vals, msdef, "LvModule", bytes_or_null(meta.lv_module));
    set_named(vals, msdef, "LvExtra", bytes_or_null(meta.lv_extra));
    return vals;
}

// Append one row to a system table (MSysObjects, MSysACEs, ...),
// maintaining its indexes and TDEF counters.  This is the raw page-level
// append used where Table::insert is not available (create_table runs
// both inside and outside an explicit transaction).
Result<std::pair<std::uint32_t, std::uint16_t>> append_system_row(
    Database::Impl& impl, std::uint32_t tdef_page, const std::vector<Value>& vals,
    const char* table_label) {
    auto t = Table::open(tdef_page, impl.read_page, impl.page_count);
    if (!t.ok()) return t.status();
    TableDef msdef = t.value().def;

    auto enc = RowCodec::encode(msdef, vals, impl.pages);
    if (!enc.ok()) return enc.status();

    auto actual_free_space = [](const Page& pg) -> std::uint16_t {
        const std::uint16_t nr = pg.num_rows();
        const std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * nr);
        if (nr == 0) return static_cast<std::uint16_t>(PAGE_SIZE - slot_end);
        const std::uint16_t last = pg.slot_offset(static_cast<std::size_t>(nr - 1));
        if (last > PAGE_SIZE || last < slot_end) return 0;
        return static_cast<std::uint16_t>(last - slot_end);
    };

    std::uint32_t target_page = 0;
    for (std::uint32_t pno = 2; pno < impl.pages.size(); ++pno) {
        const Page& pg = impl.pages[pno];
        if (pg.type() != 0x01 || pg.tdef_page() != tdef_page) continue;
        if (pg.num_rows() >= 255) continue;
        if (actual_free_space(pg) >= enc.value().size() + 2) { target_page = pno; break; }
    }
    if (target_page == 0) {
        target_page = alloc_page(impl.pages);
        if (target_page == 0) return Status(ErrorCode::DatabaseFull, "no catalog page");
        Page& pg = impl.pages[target_page];
        pg.data[0] = 0x01; pg.data[1] = 0x01;
        write_u16_le(pg.data.data() + 2, 4082);
        write_u32_le(pg.data.data() + 4, tdef_page);
        pg.data[12] = 0; pg.data[13] = 0;
    }
    std::uint8_t catalog_row = 0;
    {
        Page& pg = impl.pages[target_page];
        const std::uint16_t nr = pg.num_rows();
        catalog_row = static_cast<std::uint8_t>(nr);
        const std::uint16_t prev = (nr == 0) ? PAGE_SIZE
            : static_cast<std::uint16_t>(pg.slot_offset(static_cast<std::size_t>(nr - 1)));
        if (prev < enc.value().size() + 2) {
            return Status(ErrorCode::DatabaseFull, "catalog page full");
        }
        const std::uint16_t new_start = static_cast<std::uint16_t>(prev - enc.value().size());
        if (new_start < 14 + 2 * (nr + 1)) {
            return Status(ErrorCode::DatabaseFull, "catalog page full");
        }
        std::memcpy(pg.data.data() + new_start, enc.value().data(), enc.value().size());
        write_u16_le(pg.data.data() + 14 + 2 * nr, new_start);
        write_u16_le(pg.data.data() + 12, static_cast<std::uint16_t>(nr + 1));
        write_u16_le(pg.data.data() + 2,
                     static_cast<std::uint16_t>(new_start - (14 + 2 * (nr + 1))));
        auto mst = usage_map_set(impl.pages, msdef.owned_page, msdef.owned_row, target_page, true);
        if (!mst.ok()) return mst;
        mst = usage_map_set(impl.pages, msdef.free_page, msdef.free_row, target_page, true);
        if (!mst.ok()) return mst;
    }

    for (auto& idx : msdef.indexes) {
        auto k = encode_index_key(msdef, idx, vals);
        if (!k.ok()) return k.status();
        auto st = index_insert_entry(msdef, idx, impl.pages, k.value(), target_page,
                                     catalog_row, idx.unique, idx.ignore_nulls,
                                     index_entry_is_null(msdef, idx, vals));
        if (!st.ok()) return st.status();
    }
    msdef.row_count += 1;
    if (!patch_tdef(impl.pages, msdef)) {
        return Status(ErrorCode::InternalError,
                      std::string("failed to patch ") + table_label + " TDEF");
    }
    return std::make_pair(target_page, static_cast<std::uint16_t>(catalog_row));
}

Result<std::pair<std::uint32_t, std::uint16_t>> append_catalog_row(
    Database::Impl& impl, const std::vector<Value>& vals) {
    return append_system_row(impl, 2, vals, "MSysObjects");
}

// Access-control entries for a newly created table (Jackcess
// DatabaseImpl.addNewTable -> addToAccessControlEntries).  Without ACE
// rows Jet/DAO denies all access to the table ("Record(s) cannot be
// read; no read permission", error 3112) even though tolerant readers
// list it normally - Bahi-Khata hits exactly this for report Temp*
// tables.  Native Access gives every table the same ACE set: the
// inheritable SIDs of the Tables container with full ACM and
// FInheritable cleared.  Clone an existing user table's rows verbatim
// when one exists (exact native pattern for this file and its
// workgroup SIDs); otherwise fall back to the container's inheritable
// SIDs with full access (Jackcess), and finally to the hard-coded
// default Admin SID when the container carries none.
Status add_table_aces(Database::Impl& impl, std::int32_t new_id,
                      const CatalogMeta& meta) {
    if (meta.type != 1) return Status::Ok();
    auto cat = Table::open(2, impl.read_page, impl.page_count);
    if (!cat.ok()) return Status::Ok();
    auto cat_rows = cat.value().scan_rows();
    if (!cat_rows.ok()) return Status::Ok();
    const TableDef& catdef = cat.value().def;
    const int c_id = catalog_column_index(catdef, "Id");
    const int c_parent = catalog_column_index(catdef, "ParentId");
    const int c_name = catalog_column_index(catdef, "Name");
    const int c_type = catalog_column_index(catdef, "Type");
    const int c_flags = catalog_column_index(catdef, "Flags");
    auto cell = [](const Row& r, int idx) -> const Value* {
        if (idx < 0 || static_cast<std::size_t>(idx) >= r.values.size()) return nullptr;
        return &r.values[static_cast<std::size_t>(idx)];
    };
    std::uint32_t aces_page = 0;
    std::vector<std::int32_t> sibling_ids;
    for (const auto& r : cat_rows.value()) {
        const Value* idv = cell(r, c_id);
        const Value* typev = cell(r, c_type);
        if (idv == nullptr || typev == nullptr ||
            !std::holds_alternative<std::int32_t>(*idv) ||
            !std::holds_alternative<std::int16_t>(*typev)) continue;
        const std::int32_t oid = std::get<std::int32_t>(*idv);
        if (std::get<std::int16_t>(*typev) != 1) continue;
        const Value* namev = cell(r, c_name);
        if (namev != nullptr && std::holds_alternative<std::string>(*namev) &&
            [&]{ std::string n = std::get<std::string>(*namev);
                   for (char& ch : n) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                   return n == "msysaces"; }()) {
            aces_page = static_cast<std::uint32_t>(oid);
        }
        const Value* parentv = cell(r, c_parent);
        const Value* flagsv = cell(r, c_flags);
        if (oid != new_id && parentv != nullptr && flagsv != nullptr &&
            std::holds_alternative<std::int32_t>(*parentv) &&
            std::holds_alternative<std::int32_t>(*flagsv) &&
            std::get<std::int32_t>(*parentv) == meta.parent_id &&
            (static_cast<std::uint32_t>(std::get<std::int32_t>(*flagsv)) &
             0x80000002u) == 0) {
            sibling_ids.push_back(oid);
        }
    }
    if (aces_page == 0) return Status::Ok();
    auto aces = Table::open(aces_page, impl.read_page, impl.page_count);
    if (!aces.ok()) return Status::Ok();
    auto arows = aces.value().scan_rows();
    if (!arows.ok()) return Status::Ok();
    const TableDef& adef = aces.value().def;
    const int a_oid = catalog_column_index(adef, "ObjectId");
    const int a_sid = catalog_column_index(adef, "SID");
    const int a_acm = catalog_column_index(adef, "ACM");
    const int a_inh = catalog_column_index(adef, "FInheritable");
    if (a_oid < 0 || a_sid < 0 || a_acm < 0 || a_inh < 0) return Status::Ok();

    struct AceTemplate { Bytes sid; std::int32_t acm; };
    std::vector<AceTemplate> chosen;
    auto ace_fields = [&](const Row& r, std::int32_t& oid, AceTemplate& out) {
        const Value* ov = cell(r, a_oid);
        const Value* sv = cell(r, a_sid);
        const Value* av = cell(r, a_acm);
        if (ov == nullptr || sv == nullptr || av == nullptr ||
            !std::holds_alternative<std::int32_t>(*ov) ||
            !std::holds_alternative<Bytes>(*sv) ||
            !std::holds_alternative<std::int32_t>(*av)) return false;
        oid = std::get<std::int32_t>(*ov);
        out.sid = std::get<Bytes>(*sv);
        out.acm = std::get<std::int32_t>(*av);
        return true;
    };
    for (std::int32_t sib : sibling_ids) {
        for (const auto& r : arows.value()) {
            std::int32_t oid = 0;
            AceTemplate at;
            if (ace_fields(r, oid, at) && oid == sib) chosen.push_back(at);
        }
        if (!chosen.empty()) break;
    }
    if (chosen.empty()) {
        constexpr std::int32_t kFullAcm = 1048575; // Jackcess SYS_FULL_ACCESS_ACM
        for (const auto& r : arows.value()) {
            std::int32_t oid = 0;
            AceTemplate at;
            if (!ace_fields(r, oid, at) || oid != meta.parent_id) continue;
            const Value* inh = cell(r, a_inh);
            const bool inheritable =
                (inh != nullptr && std::holds_alternative<bool>(*inh) &&
                 std::get<bool>(*inh)) ||
                (inh != nullptr && std::holds_alternative<std::uint8_t>(*inh) &&
                 std::get<std::uint8_t>(*inh) != 0);
            if (!inheritable) continue;
            bool dup = false;
            for (const auto& c : chosen) dup = dup || c.sid == at.sid;
            if (!dup) chosen.push_back({at.sid, kFullAcm});
        }
        if (chosen.empty()) chosen.push_back({Bytes{0xA6, 0x33}, kFullAcm});
    }
    for (const auto& at : chosen) {
        std::vector<Value> vals(adef.columns.size(), std::monostate{});
        set_named(vals, adef, "ObjectId", new_id);
        set_named(vals, adef, "SID", at.sid);
        set_named(vals, adef, "ACM", at.acm);
        set_named(vals, adef, "FInheritable", false);
        auto appended = append_system_row(impl, aces_page, vals, "MSysACEs");
        if (!appended.ok()) return appended.status();
    }
    return Status::Ok();
}

std::string ascii_lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Project one MSysObjects row into a CatalogObject.  Reading by column name
// keeps this stable if a Jet variant ever reorders the catalog columns.
CatalogObject catalog_object_from_row(const Row& r, const TableDef& def) {
    CatalogObject o;
    o.row_page = r.page_number;
    o.row_slot = r.slot_index;
    auto text = [](const Value& v) -> std::string {
        if (const auto* p = std::get_if<std::string>(&v)) return *p;
        return {};
    };
    auto blob = [](const Value& v) -> Bytes {
        if (const auto* p = std::get_if<Bytes>(&v)) return *p;
        return {};
    };
    for (const auto& col : def.columns) {
        if (static_cast<std::size_t>(col.column_number) >= r.values.size()) continue;
        const Value& v = r.values[static_cast<std::size_t>(col.column_number)];
        if (std::holds_alternative<std::monostate>(v)) continue;
        if (col.name == "Id") {
            if (const auto* p = std::get_if<std::int32_t>(&v)) o.id = *p;
        } else if (col.name == "ParentId") {
            if (const auto* p = std::get_if<std::int32_t>(&v)) o.parent_id = *p;
        } else if (col.name == "Name") {
            o.name = text(v);
        } else if (col.name == "Type") {
            if (const auto* p = std::get_if<std::int16_t>(&v)) o.type = *p;
        } else if (col.name == "DateCreate") {
            if (const auto* p = std::get_if<DateTime>(&v)) o.date_create = p->ole;
        } else if (col.name == "DateUpdate") {
            if (const auto* p = std::get_if<DateTime>(&v)) o.date_update = p->ole;
        } else if (col.name == "Owner") {
            o.owner = blob(v);
        } else if (col.name == "Flags") {
            if (const auto* p = std::get_if<std::int32_t>(&v)) o.flags = static_cast<std::uint32_t>(*p);
        } else if (col.name == "Database") {
            o.database = text(v);
        } else if (col.name == "Connect") {
            o.connect = text(v);
        } else if (col.name == "ForeignName") {
            o.foreign_name = text(v);
        } else if (col.name == "RmtInfoShort") {
            o.rmt_short = blob(v);
        } else if (col.name == "RmtInfoLong") {
            o.rmt_long = blob(v);
        } else if (col.name == "Lv") {
            o.lv = blob(v);
        } else if (col.name == "LvProp") {
            o.lv_prop = blob(v);
        } else if (col.name == "LvModule") {
            o.lv_module = blob(v);
        } else if (col.name == "LvExtra") {
            o.lv_extra = blob(v);
        }
    }
    return o;
}

} // anon

Result<Database> Database::create(const std::string& path, const std::string& template_path) {
    try {
    auto data = File::read_all(template_path);
    if (!data.ok()) return data.status();
    const Bytes& buf = data.value();
    if (buf.size() % PAGE_SIZE != 0) return Status(ErrorCode::CorruptFile, "template not page-aligned");
    auto impl = std::make_shared<Impl>();
    std::size_t pc = buf.size() / PAGE_SIZE;
    if (pc == 0) return Status(ErrorCode::CorruptFile, "empty database file");
    impl->pages.resize(pc);
    for (size_t i = 0; i < impl->pages.size(); ++i) {
        impl->pages[i].number = (std::uint32_t)i;
        std::memcpy(impl->pages[i].data.data(), buf.data() + i * PAGE_SIZE, PAGE_SIZE);
    }
    impl->header = read_header(impl->pages[0].data.data());
    if (impl->header.encoding_key != 0)
        return Status(ErrorCode::EncryptedDatabase, "encrypted templates are not supported");
    {
        auto lr = File::lock(path + ".lock", true);
        if (!lr.ok()) return lr.status();
        impl->lock_ = std::make_shared<FileLock>(lr.value());
    }
    impl->path = path;
    impl->page_count = static_cast<std::uint32_t>(pc);
    impl->read_page = [impl](std::uint32_t n) {
        if (n >= impl->pages.size()) {
            Page p; p.number = n; p.data.fill(0); return p;
        }
        return impl->pages[n];
    };
    // populate table cache
    {
        auto cat = Table::open(2, impl->read_page, impl->page_count);
        if (cat.ok()) {
            auto rows = cat.value().scan_rows();
            if (rows.ok()) {
                for (const auto& r : rows.value()) {
                    std::string n;
                    if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) n = std::get<std::string>(r.values[2]);
                    if (!n.empty() && r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) {
                        impl->table_tdef_pages[n] = (std::uint32_t)std::get<std::int32_t>(r.values[0]);
                    }
                }
            }
        }
    }
    Database db(impl);
    return db;

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

Result<Database> Database::open(const std::string& path) {
    return open(path, OpenOptions{});
}

Result<Database> Database::open(const std::string& path, const OpenOptions& options) {
    try {
    auto impl = std::make_shared<Impl>();
    impl->read_only = options.read_only;

    if (options.paged) {
        if (!options.read_only) {
            return Status(ErrorCode::InvalidArgument,
                          "paged mode requires read_only (writers use whole-file mode)");
        }
        auto cache = std::make_shared<PageCache>(path, options.cache_pages);
        if (!cache->ok()) return Status(ErrorCode::IoError, "cannot open file: " + path);
        if (!cache->valid_size()) return Status(ErrorCode::CorruptFile, "file not page-aligned");
        if (cache->page_count() < 2) return Status(ErrorCode::CorruptFile, "file smaller than 2 pages");
        impl->paged = true;
        impl->page_count = cache->page_count();
        impl->page_cache = cache;
        impl->read_page = [cache](std::uint32_t n) { return cache->get(n); };
        const Page p0 = impl->read_page(0);
        if (std::memcmp(p0.data.data() + 4, "Standard Jet DB", 15) != 0)
            return Status(ErrorCode::NotAJetDatabase, "missing Standard Jet DB signature");
        impl->header = read_header(p0.data.data());
        if (impl->header.encoding_key != 0)
            return Status(ErrorCode::EncryptedDatabase, "encrypted databases are not supported");
    } else {
        auto data = File::read_all(path);
        if (!data.ok()) return data.status();
        const Bytes& buf = data.value();
        if (buf.size() % PAGE_SIZE != 0) return Status(ErrorCode::CorruptFile, "file not page-aligned");
        if (buf.size() < 2 * PAGE_SIZE) return Status(ErrorCode::CorruptFile, "file smaller than 2 pages");
        if (std::memcmp(buf.data() + 4, "Standard Jet DB", 15) != 0)
            return Status(ErrorCode::NotAJetDatabase, "missing Standard Jet DB signature");
        std::size_t pc = buf.size() / PAGE_SIZE;
        if (pc == 0) return Status(ErrorCode::CorruptFile, "empty database file");
        impl->pages.resize(pc);
        for (size_t i = 0; i < impl->pages.size(); ++i) {
            impl->pages[i].number = (std::uint32_t)i;
            std::memcpy(impl->pages[i].data.data(), buf.data() + i * PAGE_SIZE, PAGE_SIZE);
        }
        impl->header = read_header(impl->pages[0].data.data());
        if (impl->header.encoding_key != 0)
            return Status(ErrorCode::EncryptedDatabase, "encrypted databases are not supported");
        impl->page_count = static_cast<std::uint32_t>(pc);
        impl->read_page = [impl](std::uint32_t n) {
            if (n >= impl->pages.size()) {
                Page p; p.number = n; p.data.fill(0); return p;
            }
            return impl->pages[n];
        };
    }

    impl->path = path;
    if (options.lock_file) {
        auto lr = File::lock(path + ".lock", !options.read_only);
        if (!lr.ok()) return lr.status();
        impl->lock_ = std::make_shared<FileLock>(lr.value());
    }
    // populate table cache
    {
        auto cat = Table::open(2, impl->read_page, impl->page_count);
        if (!cat.ok())
            return Status(ErrorCode::CorruptFile,
                          "cannot read MSysObjects: " + cat.status().message());
        auto rows = cat.value().scan_rows();
        if (!rows.ok())
            return Status(ErrorCode::CorruptFile,
                          "cannot scan MSysObjects: " + rows.status().message());
        for (const auto& r : rows.value()) {
            std::string n;
            if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) n = std::get<std::string>(r.values[2]);
            if (!n.empty() && r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) {
                impl->table_tdef_pages[n] = (std::uint32_t)std::get<std::int32_t>(r.values[0]);
            }
        }
    }
    return Database(impl);

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

std::vector<Page>& Database::pages() { return impl_->pages; }
const DbHeader& Database::header() const { return impl_->header; }

Result<Table> Database::create_table(const TableDef& td) {
    CatalogMeta meta;
    // Direct callers (tests, tools) expect the definition's autonumber counter
    // to survive.  Compact/repair pass it explicitly in CatalogMeta.
    meta.last_autonumber = td.last_autonumber;
    return create_table(td, meta);
}

Result<Table> Database::create_table(const TableDef& td_in, const CatalogMeta& meta) {
    if (impl_->read_only) return Status(ErrorCode::ReadOnly, "database opened read-only");

    TableDef td = td_in;
    // A table definition coming from another database carries map pointers,
    // row counts and LVAL references from that database.  None of them are
    // meaningful here: rebuild every pointer into this file.
    td.lval_refs.clear();
    td.row_count = 0;
    td.last_autonumber = meta.last_autonumber;
    td.num_pages = 1;

    // Allocate index roots (empty leaf pages).  The tdef pointer is patched
    // once the TDEF root page number is known.
    for (auto& idx : td.indexes) {
        std::uint32_t root = alloc_page(impl_->pages);
        impl_->pages[root].data.fill(0);
        impl_->pages[root].data[0] = 0x04;
        impl_->pages[root].data[1] = 0x01;
        write_u16_le(impl_->pages[root].data.data() + 2, 3616);
        write_u32_le(impl_->pages[root].data.data() + 4, 0);
        write_u16_le(impl_->pages[root].data.data() + 24, 0);
        impl_->pages[root].data[26] = 0;
        idx.root_page = root;
        idx.owned_page = 0;
        idx.owned_row = 0;
        idx.unique_entry_count = 0; // fresh empty index
    }

    // Every usage map gets a declaration row (inline, anchored at page 0) on
    // a dedicated usage-map page (data page with tdef == 0).
    auto new_inline_map = [&]() {
        std::vector<std::uint8_t> body(69, 0);
        body[0] = 0x00; // MAP_TYPE_INLINE
        return alloc_map_row(*impl_, body);
    };

    auto owned_ref = new_inline_map();
    auto free_ref = new_inline_map();
    if (owned_ref.second == 0 || free_ref.second == 0) {
        return Status(ErrorCode::DatabaseFull, "no usage-map page");
    }
    td.owned_row = owned_ref.first;
    td.owned_page = owned_ref.second;
    td.free_row = free_ref.first;
    td.free_page = free_ref.second;

    for (auto& idx : td.indexes) {
        auto ref = new_inline_map();
        if (ref.second == 0) return Status(ErrorCode::DatabaseFull, "no usage-map page");
        idx.owned_row = ref.first;
        idx.owned_page = ref.second;
        // The index owns its root page from the start.
        auto st = usage_map_set(impl_->pages, idx.owned_page, idx.owned_row, idx.root_page, true);
        if (!st.ok()) return st;
    }

    // LVAL maps: exactly two per MEMO/OLE column, in column order.
    for (const auto& col : td.columns) {
        if (col.type != 0x0C && col.type != 0x0B) continue;
        LvalRef lr;
        lr.column_number = col.column_number;
        auto r1 = new_inline_map();
        auto r2 = new_inline_map();
        if (r1.second == 0 || r2.second == 0) {
            return Status(ErrorCode::DatabaseFull, "no usage-map page");
        }
        lr.owned_row = r1.first;
        lr.owned_page = r1.second;
        lr.free_row = r2.first;
        lr.free_page = r2.second;
        td.lval_refs.push_back(lr);
    }

    // allocate TDEF root page
    std::uint32_t tdef_root = alloc_page(impl_->pages);
    td.tdef_page = tdef_root;

    // patch index root tdef_page
    for (auto& idx : td.indexes) {
        write_u32_le(impl_->pages[idx.root_page].data.data() + 4, tdef_root);
    }

    // serialize TDEF
    auto pages_td = serialize_tdef(td, tdef_root);
    // map serialized pages to allocated pages
    if (pages_td.size() == 1) {
        impl_->pages[tdef_root].data = pages_td[0].data;
    } else {
        // first page -> tdef_root
        impl_->pages[tdef_root].data = pages_td[0].data;
        // patch next pointer to first continuation allocated
        std::uint32_t first_cont = alloc_page(impl_->pages);
        if (first_cont == 0) return Status(ErrorCode::DatabaseFull, "no page for TDEF continuation");
        // we need allocate all continuations first
        std::vector<std::uint32_t> cont_pages;
        cont_pages.push_back(first_cont);
        for (size_t i = 2; i < pages_td.size(); ++i) {
            std::uint32_t p = alloc_page(impl_->pages);
            if (p == 0) return Status(ErrorCode::DatabaseFull, "no page for TDEF continuation");
            cont_pages.push_back(p);
        }
        // copy data
        impl_->pages[tdef_root].data = pages_td[0].data;
        write_u32_le(impl_->pages[tdef_root].data.data() + 4, cont_pages[0]);
        for (size_t i = 0; i < cont_pages.size(); ++i) {
            std::uint32_t pgno = cont_pages[i];
            impl_->pages[pgno].data = pages_td[i + 1].data;
            std::uint32_t next = (i + 1 < cont_pages.size()) ? cont_pages[i + 1] : 0;
            write_u32_le(impl_->pages[pgno].data.data() + 4, next);
        }
    }

    // Insert the catalog row into MSysObjects.  `meta` carries the original
    // dates/owner/flags/property blobs when this table is being recreated by a
    // compact or repair.
    {
        auto t = Table::open(2, impl_->read_page, impl_->page_count);
        if (!t.ok()) return t.status();
        const TableDef& msdef = t.value().def;
        std::vector<Value> vals = catalog_values(msdef, (std::int32_t)tdef_root, td.name, meta);
        auto appended = append_catalog_row(*impl_, vals);
        if (!appended.ok()) return appended.status();
        auto ast = add_table_aces(*impl_, (std::int32_t)tdef_root, meta);
        if (!ast.ok()) return ast;
    }

    // Rewrite header (also forces reserved offset 124 to zero, as native)
    write_header(impl_->pages[0].data.data(), impl_->header);
    impl_->catalog_valid = false;

    Table t;
    t.def = td;
    t.read_page = impl_->read_page;
    t.db_ = impl_;
    t.page_count = static_cast<std::uint32_t>(impl_->pages.size());
    t.read_only = impl_->read_only;
    // Parse the freshly written definition so that offsets used by the
    // in-place TDEF patcher (and any normalised fields) are available to the
    // caller immediately, without reopening the database.
    {
        auto parsed = Table::open(tdef_root, impl_->read_page, t.page_count);
        if (parsed.ok()) t.def = parsed.value().def;
    }
    if (!meta.lv_prop.empty()) {
        auto maps = decode_property_maps(meta.lv_prop);
        if (maps.ok()) {
            t.properties = std::move(maps.value());
            t.has_properties = true;
        }
    }
    impl_->autonumber_high_water[tdef_root] = t.def.last_autonumber;
    impl_->table_tdef_pages[td.name] = tdef_root;
    return t;
}

Result<Transaction> Database::begin() {
    try {
    if (impl_->read_only || impl_->paged)
        return Status(ErrorCode::ReadOnly, "database opened read-only");
    if (impl_->in_transaction) return Status(ErrorCode::TransactionAlreadyActive, "transaction already active");
    impl_->in_transaction = true;
    Transaction tx(impl_);
    tx.snapshot_ = impl_->pages; // copy
    return tx;

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}
bool Database::in_transaction() const { return impl_->in_transaction; }
bool Database::read_only() const { return impl_->read_only; }
bool Database::paged() const { return impl_->paged; }
std::uint32_t Database::page_count() const { return impl_->page_count; }
namespace {

// The single commit implementation: validate the whole in-memory image,
// then atomically replace the file.  Transaction state is only cleared by
// callers after this succeeds, so a failed write keeps rollback possible.
Status commit_pages(Database::Impl& impl) {
    auto val = Validator::validate([&](std::uint32_t n) {
        if (n >= impl.pages.size()) { Page pg; pg.number = n; pg.data.fill(0); return pg; }
        return impl.pages[n];
    }, impl.pages.size(), Check::Full);
    if (!val.ok()) {
        if (const char* dbg = std::getenv("JET4_DEBUG_VALIDATE")) {
            if (dbg[0] && dbg[0] != '0') {
                for (const auto& issue : val.issues) {
                    if (issue.severity == Severity::Error || issue.severity == Severity::Fatal)
                        std::fprintf(stderr, "[jet4-commit-validate] %s page=%u table=%s %s\n",
                                     issue.code.c_str(), issue.page, issue.table.c_str(),
                                     issue.detail.c_str());
                }
            }
        }
        return Status(ErrorCode::ValidationFailed, "commit validation failed");
    }
    Bytes out;
    out.resize(impl.pages.size() * PAGE_SIZE);
    for (size_t i = 0; i < impl.pages.size(); ++i)
        std::memcpy(out.data() + i * PAGE_SIZE, impl.pages[i].data.data(), PAGE_SIZE);
    return File::write_all_atomic(impl.path, out);
}

} // namespace

Status Database::commit() {
    auto st = commit_pages(*impl_);
    if (st.ok()) impl_->in_transaction = false;
    return st;
}

Transaction::Transaction(std::shared_ptr<Database::Impl> impl) : impl_(std::move(impl)) {}
Status Transaction::commit() {
    if (!active_) return Status(ErrorCode::TransactionAlreadyCommitted, "already committed");
    auto st = commit_pages(*impl_);
    if (!st.ok()) return st; // still active: caller may rollback or retry
    active_ = false;
    impl_->in_transaction = false;
    snapshot_.clear();
    return Status::Ok();
}
Status Transaction::rollback() {
    if (!active_) return Status(ErrorCode::TransactionAlreadyCommitted, "already committed");
    if (!snapshot_.empty()) {
        impl_->pages = snapshot_;
        impl_->header = read_header(impl_->pages[0].data.data());
        impl_->page_count = static_cast<std::uint32_t>(impl_->pages.size());
    } else {
        // No snapshot (should not happen via begin()): reread is only valid
        // when the file still has exactly the in-memory size.  Anything else
        // is reported, never silently swallowed leaving mutated pages live.
        auto data = File::read_all(impl_->path);
        if (!data.ok() || data.value().size() != impl_->pages.size() * PAGE_SIZE) {
            return Status(ErrorCode::CorruptFile, "rollback snapshot unavailable");
        }
        for (size_t i = 0; i < impl_->pages.size(); ++i)
            std::memcpy(impl_->pages[i].data.data(),
                        data.value().data() + i * PAGE_SIZE, PAGE_SIZE);
        impl_->header = read_header(impl_->pages[0].data.data());
    }
    active_ = false;
    impl_->in_transaction = false;
    impl_->catalog_valid = false;
    impl_->last_data_page.clear();
    snapshot_.clear();
    return Status::Ok();
}

Result<Table> Database::table(const std::string& name) {
    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    const std::string key = ascii_lower(name);
    for (const auto& obj : cat.value()) {
        if (!obj.is_table()) continue;
        if (ascii_lower(obj.name) != key) continue;
        auto t = Table::open(static_cast<std::uint32_t>(obj.id), impl_->read_page,
                             impl_->page_count);
        if (!t.ok()) return t.status();
        t.value().db_ = impl_;
        t.value().read_only = impl_->read_only;
        if (!obj.lv_prop.empty()) {
            auto maps = decode_property_maps(obj.lv_prop);
            if (maps.ok()) {
                t.value().properties = std::move(maps.value());
                t.value().has_properties = true;
            }
        }
        return t;
    }
    return Status(ErrorCode::NotFound, "table not found: " + name);
}

// ---------------------------------------------------------------------------
// Schema / catalog API
// ---------------------------------------------------------------------------

Result<std::vector<CatalogObject>> Database::catalog() {
    if (!impl_->catalog_valid) {
        auto cat = Table::open(2, impl_->read_page, impl_->page_count);
        if (!cat.ok()) return cat.status();
        auto rows = cat.value().scan_rows();
        if (!rows.ok()) return rows.status();
        std::vector<CatalogObject> objects;
        objects.reserve(rows.value().size());
        for (const auto& r : rows.value()) {
            objects.push_back(catalog_object_from_row(r, cat.value().def));
        }
        impl_->catalog = std::move(objects);
        impl_->catalog_valid = true;
    }
    return impl_->catalog;
}

void Database::invalidate_catalog() {
    impl_->catalog.clear();
    impl_->catalog_valid = false;
    impl_->table_tdef_pages.clear();
}

Result<std::vector<TableInfo>> Database::tables() {
    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    std::vector<TableInfo> out;
    for (const auto& obj : cat.value()) {
        if (!obj.is_table() || obj.is_system()) continue;
        auto t = Table::open(static_cast<std::uint32_t>(obj.id), impl_->read_page,
                             impl_->page_count);
        if (!t.ok()) return t.status();
        TableInfo info;
        info.object = obj;
        info.def = t.value().def;
        auto maps = decode_property_maps(obj.lv_prop);
        if (!maps.ok()) return maps.status();
        info.properties = std::move(maps.value());
        out.push_back(std::move(info));
    }
    return out;
}

Result<std::optional<TableInfo>> Database::table_info(const std::string& name) {
    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    const std::string key = ascii_lower(name);
    for (const auto& obj : cat.value()) {
        if (!obj.is_table() || ascii_lower(obj.name) != key) continue;
        auto t = Table::open(static_cast<std::uint32_t>(obj.id), impl_->read_page,
                             impl_->page_count);
        if (!t.ok()) return t.status();
        TableInfo info;
        info.object = obj;
        info.def = t.value().def;
        auto maps = decode_property_maps(obj.lv_prop);
        if (!maps.ok()) return maps.status();
        info.properties = std::move(maps.value());
        return std::optional<TableInfo>(std::move(info));
    }
    return std::optional<TableInfo>(std::nullopt);
}

Result<PropertyMaps> Database::properties(const CatalogObject& object) {
    return decode_property_maps(object.lv_prop);
}

Result<std::vector<Relationship>> Database::relationships() {
    auto rel_table = table("MSysRelationships");
    if (!rel_table.ok()) {
        // A compacted/templated database may simply have no relationship
        // system table; treat that as "no relationships" rather than an error.
        if (rel_table.status().code() == ErrorCode::NotFound) {
            return std::vector<Relationship>{};
        }
        return rel_table.status();
    }
    auto rows = rel_table.value().scan_rows();
    if (!rows.ok()) return rows.status();

    const TableDef& def = rel_table.value().def;
    struct Pending {
        Relationship rel;
        std::map<std::uint32_t, RelationshipColumn> by_index;
    };
    std::vector<Pending> pending;
    auto find_pending = [&](const std::string& name) -> Pending* {
        for (auto& p : pending) {
            if (p.rel.name == name) return &p;
        }
        return nullptr;
    };

    for (const auto& r : rows.value()) {
        auto field_string = [&](const char* col) -> std::string {
            for (const auto& c : def.columns) {
                if (c.name != col ||
                    static_cast<std::size_t>(c.column_number) >= r.values.size()) {
                    continue;
                }
                const Value& v = r.values[static_cast<std::size_t>(c.column_number)];
                if (const auto* p = std::get_if<std::string>(&v)) return *p;
                return {};
            }
            return {};
        };
        auto field_u32 = [&](const char* col) -> std::uint32_t {
            for (const auto& c : def.columns) {
                if (c.name != col ||
                    static_cast<std::size_t>(c.column_number) >= r.values.size()) {
                    continue;
                }
                const Value& v = r.values[static_cast<std::size_t>(c.column_number)];
                if (const auto* p = std::get_if<std::int32_t>(&v))
                    return static_cast<std::uint32_t>(*p);
                if (const auto* p = std::get_if<std::int16_t>(&v))
                    return static_cast<std::uint32_t>(*p);
                return 0;
            }
            return 0;
        };

        const std::string name = field_string("szRelationship");
        Pending* pending_rel = find_pending(name);
        if (pending_rel == nullptr) {
            pending.emplace_back();
            pending_rel = &pending.back();
            pending_rel->rel.name = name;
            pending_rel->rel.flags = field_u32("grbit");
            pending_rel->rel.to_table = field_string("szObject");
            pending_rel->rel.from_table = field_string("szReferencedObject");
        }
        RelationshipColumn rc;
        rc.to_column = field_string("szColumn");
        rc.from_column = field_string("szReferencedColumn");
        pending_rel->by_index[field_u32("icolumn")] = std::move(rc);
    }

    std::vector<Relationship> out;
    out.reserve(pending.size());
    for (auto& p : pending) {
        p.rel.columns.reserve(p.by_index.size());
        for (auto& entry : p.by_index) p.rel.columns.push_back(std::move(entry.second));
        out.push_back(std::move(p.rel));
    }
    return out;
}

Status Database::reindex(const std::string& table, const std::string& index) {
    auto t = this->table(table);
    if (!t.ok()) return t.status();
    return t.value().reindex(index);
}

Status Database::add_catalog_object(const CatalogObject& object) {
    if (impl_->read_only) return Status(ErrorCode::ReadOnly, "database opened read-only");
    if (object.is_table()) {
        return Status(ErrorCode::InvalidArgument,
                      "add_catalog_object is for non-table objects; use create_table");
    }
    auto t = Table::open(2, impl_->read_page, impl_->page_count);
    if (!t.ok()) return t.status();
    const TableDef& msdef = t.value().def;
    std::vector<Value> vals = catalog_values(msdef, object.id, object.name,
                                             catalog_meta_from_object(object));
    auto appended = append_catalog_row(*impl_, vals);
    if (!appended.ok()) return appended.status();
    impl_->catalog_valid = false;
    return Status::Ok();
}

Status Database::update_catalog_object(const CatalogObject& object) {
    if (impl_->read_only) return Status(ErrorCode::ReadOnly, "database opened read-only");
    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    const CatalogObject* existing = nullptr;
    for (const auto& obj : cat.value()) {
        if (obj.id == object.id && obj.type == object.type) {
            existing = &obj;
            break;
        }
    }
    if (existing == nullptr) {
        return Status(ErrorCode::NotFound, "catalog object not found: " + object.name);
    }
    auto t = Table::open(2, impl_->read_page, impl_->page_count);
    if (!t.ok()) return t.status();
    t.value().db_ = impl_;
    t.value().read_only = impl_->read_only;
    const TableDef& msdef = t.value().def;
    std::vector<Value> vals = catalog_values(msdef, object.id, object.name,
                                             catalog_meta_from_object(object));
    auto st = t.value().update(RowId{existing->row_page, existing->row_slot}, vals);
    if (!st.ok()) return st;
    impl_->catalog_valid = false;
    return Status::Ok();
}

} // namespace jet4
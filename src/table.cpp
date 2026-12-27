#include "jet4/table.h"
#include "jet4/database.h"
#include "jet4/usage_map.h"
#include "jet4/allocator.h"
#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/endian.h"
#include "jet4/page.h"
#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>
#include <cstdio>
#include <cstdlib>

namespace jet4 {

Result<Table> Table::open(std::uint32_t tdef_page, const std::function<Page(std::uint32_t)>& rp,
                        std::uint32_t page_count) {
    auto td = parse_tdef(tdef_page, rp);
    if (!td.ok()) return td.status();
    Table t;
    t.def = td.value();
    t.read_page = rp;
    t.page_count = page_count;
    return t;
}

std::vector<std::uint32_t> collect_owned(const TableDef& def, const std::function<Page(std::uint32_t)>& rp) {
    std::vector<std::uint32_t> out;
    // read owned map
    std::uint8_t row = def.owned_row;
    std::uint32_t page = def.owned_page;
    if (page == 0) return out;
    Page pg = rp(page);
    auto mres = read_usage_map(pg, row, false);
    if (!mres.ok()) return out;
    const UsageMap& m = mres.value();
    if (!m.is_reference) {
        for (std::size_t i = 0; i < m.bitmap.size(); ++i) {
            std::uint8_t b = m.bitmap[i];
            for (int j = 0; j < 8; ++j) {
                if ((b >> j) & 1) {
                    out.push_back(m.start_page + (std::uint32_t)(i * 8 + j));
                }
            }
        }
    } else {
        for (std::size_t k = 0; k < m.map_pages.size(); ++k) {
            std::uint32_t mp = m.map_pages[k];
            if (mp == 0) continue;
            Page mpg = rp(mp);
            for (int i = 4; i < 4096; ++i) {
                std::uint8_t b = mpg.data[i];
                for (int j = 0; j < 8; ++j) {
                    if ((b >> j) & 1) {
                        out.push_back((std::uint32_t)(k * 32736 + (i - 4) * 8 + j));
                    }
                }
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::uint32_t> Table::data_pages() const {
    return collect_owned(def, read_page);
}

int Table::column_index(const std::string& name) const {
    for (std::size_t i = 0; i < def.columns.size(); ++i) {
        if (def.columns[i].name == name) return static_cast<int>(def.columns[i].column_number);
    }
    return -1;
}

const Value& RowView::value(std::size_t column_number) const {
    static const Value kNull = std::monostate{};
    if (column_number >= row_->values.size()) return kNull;
    return row_->values[column_number];
}

const Value* RowView::find(const std::string& name) const {
    for (const auto& col : def_->columns) {
        if (col.name != name) continue;
        const std::size_t cn = static_cast<std::size_t>(col.column_number);
        if (cn >= row_->values.size()) return nullptr;
        return &row_->values[cn];
    }
    return nullptr;
}

bool RowView::is_null(const std::string& name) const {
    const Value* v = find(name);
    return !v || std::holds_alternative<std::monostate>(*v);
}

namespace {

bool page_is_all_zero(const Page& pg) {
    for (std::uint8_t b : pg.data) {
        if (b != 0) return false;
    }
    return true;
}

bool is_bounds_error(const Status& st) {
    const std::string& m = st.message();
    return m.find("before slot array") != std::string::npos ||
           m.find("bad row bounds") != std::string::npos ||
           m.find("bad overflow row bounds") != std::string::npos ||
           m.find("overflow header too short") != std::string::npos ||
           m.find("overflow target row out of range") != std::string::npos ||
           m.find("overflow target is not a data page") != std::string::npos;
}

Status with_row_context(const Status& st, const TableDef& def,
                        std::uint32_t page, std::uint16_t row) {
    ErrorContext ctx;
    ctx.table = def.name;
    ctx.page = page;
    ctx.row = row;
    ctx.detail = st.message();
    return Status(st.code(), st.message(), ctx);
}

// Page count for salvage when the caller did not supply one.  read_page
// returns an all-zero page past EOF (and page 0 is the header), so two
// consecutive all-zero pages safely delimit the file.
std::uint32_t probe_page_count(const Table& t) {
    constexpr std::uint32_t kMaxProbe = 1u << 24;
    std::uint32_t p = 3;
    while (p < kMaxProbe) {
        if (page_is_all_zero(t.read_page(p)) && page_is_all_zero(t.read_page(p + 1))) break;
        ++p;
    }
    return p;
}

} // anon

TableCursor::TableCursor(Table table, ScanOptions opts)
    : table_(std::move(table)), opts_(opts),
      salvage_done_(!opts.salvage_stale_maps) {
    if (!opts_.projection.empty()) {
        std::size_t need = 0;
        for (const auto& c : table_.def.columns)
            need = std::max(need, static_cast<std::size_t>(c.column_number) + 1);
        project_mask_.assign(need, 0);
        for (std::uint16_t cn : opts_.projection)
            if (cn < project_mask_.size()) project_mask_[cn] = 1;
    }
}

void TableCursor::reset() {
    report_ = ScanReport{};
    pages_.clear();
    seen_pages_.clear();
    lval_pages_.clear();
    lval_values_.clear();
    page_index_ = 0;
    slot_index_ = 0;
    page_ = Page{};
    current_page_ = 0;
    have_page_ = false;
    started_ = false;
    salvage_done_ = !opts_.salvage_stale_maps;
    done_ = false;
}

void TableCursor::close() {
    done_ = true;
    pages_.clear();
    seen_pages_.clear();
    page_index_ = 0;
    slot_index_ = 0;
    have_page_ = false;
}

void TableCursor::plan_salvage() {
    salvage_done_ = true;

    const std::uint32_t limit = table_.page_count ? table_.page_count : probe_page_count(table_);
    if (limit <= 1) return;

    std::vector<std::uint32_t> salvaged;
    for (std::uint32_t p = 1; p < limit; ++p) {
        if (seen_pages_.count(p)) continue;
        Page pg = table_.read_page(p);
        if (pg.type() != 0x01) continue;
        if (pg.tdef_page() != table_.def.tdef_page) continue;
        salvaged.push_back(p);
        seen_pages_.insert(p);
    }
    if (salvaged.empty()) return;

    // Append the salvaged pages to any not-yet-consumed owned pages.  In the
    // normal path the owned list is already exhausted; appending keeps the
    // cursor state machine simple.
    pages_.insert(pages_.end(), salvaged.begin(), salvaged.end());
    report_.salvage_pages += salvaged.size();
}

Result<bool> TableCursor::next(Row& out) {
    if (done_) return false;

    if (!started_) {
        started_ = true;
        pages_ = table_.data_pages();
        seen_pages_.insert(pages_.begin(), pages_.end());
    }

    while (true) {
        if (page_index_ >= pages_.size()) {
            if (!salvage_done_) {
                const bool starved =
                    (opts_.include_deleted ? report_.deleted_rows == 0
                                           : report_.live_rows == 0) ||
                    report_.owner_mismatch > 0;
                // Only rescue a *stale* map.  A table whose TDEF row count is
                // zero is legitimately empty; its old data pages may still
                // contain matching rows (Jet detaches pages without wiping
                // them), and Jackcess reports zero rows for it.  Salvaging
                // those pages would resurrect ghost rows and break parity.
                if (starved && table_.def.row_count > 0) {
                    plan_salvage();
                    if (page_index_ < pages_.size()) continue;
                }
                salvage_done_ = true;
            }
            done_ = true;
            return false;
        }

        if (!have_page_) {
            current_page_ = pages_[page_index_];
            page_ = table_.read_page(current_page_);
            have_page_ = true;
            slot_index_ = 0;
            if (page_.type() != 0x01 || page_.tdef_page() != table_.def.tdef_page) {
                ++report_.owner_mismatch;
                have_page_ = false;
                ++page_index_;
                continue;
            }
            constexpr std::uint16_t kMaxSlots =
                static_cast<std::uint16_t>((PAGE_SIZE - 14) / 2);
            if (page_.num_rows() > kMaxSlots) {
                ++report_.invalid_slots;
                report_.note_error(with_row_context(
                    Status(ErrorCode::CorruptFile, "row count exceeds page capacity"),
                    table_.def, current_page_, 0));
                have_page_ = false;
                ++page_index_;
                continue;
            }
        }

        if (slot_index_ >= page_.num_rows()) {
            have_page_ = false;
            ++page_index_;
            continue;
        }

        const std::uint16_t idx = slot_index_++;
        const std::uint16_t slot = page_.slot_raw(idx);
        if (slot == 0) {
            ++report_.empty_slots;
            continue;
        }

        const bool deleted = (slot & Page::DELETED_ROW_MASK) != 0;
        if (deleted) ++report_.deleted_rows;

        DecodeOptions d;
        d.ignore_deleted = deleted;
        d.follow_overflow = deleted ? false : opts_.follow_overflow_chains;
        d.max_overflow_hops = opts_.max_overflow_hops;
        d.lval_pages = opts_.include_lval_refs ? &lval_pages_ : nullptr;
        d.lval_values = opts_.include_lval_values ? &lval_values_ : nullptr;
        d.project_mask = project_mask_.empty() ? nullptr : &project_mask_;
        std::size_t hops = 0;
        d.overflow_hops = &hops;

        // LVAL refs/values must only survive for rows actually returned:
        // snapshot sizes so discarded (deleted) or failed decodes below can
        // truncate whatever they collected.
        const std::size_t lval_pages_before = lval_pages_.size();
        const std::size_t lval_values_before = lval_values_.size();
        auto discard_lval_collected = [&]() {
            lval_pages_.resize(lval_pages_before);
            lval_values_.resize(lval_values_before);
        };

        auto r = RowCodec::decode(table_.def, page_, idx, table_.read_page, d);
        if (!r.ok()) {
            discard_lval_collected();
            const Status st = r.status();
            if (deleted) {
                ++report_.decode_failed;
            } else if (hops > 0 || st.code() == ErrorCode::OverflowCycle ||
                       st.code() == ErrorCode::OverflowTooLong) {
                ++report_.overflow_broken;
                ++report_.live_decode_failed;
            } else if (is_bounds_error(st)) {
                ++report_.invalid_slots;
                ++report_.live_decode_failed;
            } else {
                ++report_.decode_failed;
                ++report_.live_decode_failed;
            }
            report_.note_error(with_row_context(st, table_.def, current_page_, idx));
            continue;
        }

        if (deleted) {
            if (!opts_.include_deleted) {
                discard_lval_collected();
                continue;
            }
            out = r.unwrap();
            out.page_number = current_page_;
            out.slot_index = idx;
            out.deleted = true;
            return true;
        }

        if (hops > 0) ++report_.overflow_followed;
        ++report_.live_rows;
        out = r.unwrap();
        out.page_number = current_page_;
        out.slot_index = idx;
        out.deleted = false;
        return true;
    }
}

Result<std::vector<Row>> Table::scan(const ScanOptions& options, ScanReport* report,
                                     std::vector<LvalPage>* lval_pages) const {
    std::vector<Row> rows;
    TableCursor cur(*this, options);
    Row row;
    while (true) {
        auto n = cur.next(row);
        if (!n.ok()) return n.status();
        if (!n.value()) break;
        rows.push_back(std::move(row));
    }
    if (report) *report = cur.report();
    if (lval_pages) *lval_pages = cur.lval_pages();
    return rows;
}

Result<std::vector<Row>> Table::scan_rows() const {
    return scan(ScanOptions{});
}

Result<std::vector<Row>> Table::scan_deleted_rows(ScanReport* report) const {
    ScanOptions opts;
    opts.include_deleted = true;
    ScanReport local;
    auto all = scan(opts, &local, nullptr);
    if (!all.ok()) {
        if (report) *report = local;
        return all.status();
    }
    std::vector<Row> deleted;
    for (auto& r : all.value()) {
        if (r.deleted) deleted.push_back(std::move(r));
    }
    if (report) *report = local;
    return deleted;
}

TableCursor Table::cursor(ScanOptions options) const {
    return TableCursor(*this, options);
}

namespace {

// Actual unused bytes on a data page, derived from the slot array rather than
// trusting the free-space header (which older builds could leave stale).
std::uint16_t page_free_space(const Page& pg) {
    std::uint16_t nr = pg.num_rows();
    std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * nr);
    if (nr == 0) return static_cast<std::uint16_t>(PAGE_SIZE - slot_end);
    std::uint16_t last = pg.slot_offset(static_cast<std::size_t>(nr - 1));
    if (last > PAGE_SIZE || last < slot_end) return 0;
    return static_cast<std::uint16_t>(last - slot_end);
}

bool append_row_to_page(Page& pg, const Bytes& body) {
    std::uint16_t nr = pg.num_rows();
    if (nr >= 255) return false;
    std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * (nr + 1));
    std::uint16_t prev = (nr == 0) ? PAGE_SIZE
        : static_cast<std::uint16_t>(pg.slot_offset(static_cast<std::size_t>(nr - 1)));
    if (prev > PAGE_SIZE || prev < body.size() + 2) return false;
    std::uint16_t new_start = static_cast<std::uint16_t>(prev - body.size());
    if (new_start < slot_end) return false;
    std::memcpy(pg.data.data() + new_start, body.data(), body.size());
    write_u16_le(pg.data.data() + 14 + 2 * nr, new_start);
    write_u16_le(pg.data.data() + 12, static_cast<std::uint16_t>(nr + 1));
    write_u16_le(pg.data.data() + 2, static_cast<std::uint16_t>(new_start - slot_end));
    return true;
}

void init_data_page(Page& pg, std::uint32_t tdef_page_no) {
    pg.data.fill(0);
    pg.data[0] = 0x01;
    pg.data[1] = 0x01;
    write_u16_le(pg.data.data() + 2, 4082);
    write_u32_le(pg.data.data() + 4, tdef_page_no);
    pg.data[12] = 0;
    pg.data[13] = 0;
}

// Mark/unmark a page in one of a table's usage maps.  Map rows are always on
// usage-map declaration pages, never on the table's data pages.  Failures
// propagate: silently dropping a map update corrupts page ownership.
Status map_set(TableDef& def, const LvalRef* lr, std::vector<Page>& pages,
               std::uint32_t page_no, bool used, bool free_map) {
    if (lr) {
        std::uint32_t mp = free_map ? lr->free_page : lr->owned_page;
        std::uint8_t mr = free_map ? lr->free_row : lr->owned_row;
        return usage_map_set(pages, mp, mr, page_no, used);
    }
    std::uint32_t mp = free_map ? def.free_page : def.owned_page;
    std::uint8_t mr = free_map ? def.free_row : def.owned_row;
    return usage_map_set(pages, mp, mr, page_no, used);
}

// Release every LVAL page allocated by one RowCodec::encode call (fresh
// pages in [before, pages.size()) are zeroed and unmarked; rows packed
// onto pre-existing pages are removed slot-exactly, in reverse order).
// Used when an insert/update fails after encoding so no owned-but-
// unreferenced LVAL pages leak into the transaction.
Status release_encoded_lvals(TableDef& def, std::vector<Page>& pages,
                             std::vector<EncodeOptions::AllocatedLval>& allocated,
                             std::vector<EncodeOptions::PackedLval>& packed) {
    Status first;
    for (auto it = packed.rbegin(); it != packed.rend(); ++it) {
        if (it->page < 2 || it->page >= pages.size()) continue;
        Page& pg = pages[it->page];
        if (pg.type() != 0x01 || it->row >= pg.num_rows()) continue;
        if (it->row == pg.num_rows() - 1) {
            const std::uint16_t prev_end = (it->row == 0)
                ? static_cast<std::uint16_t>(PAGE_SIZE)
                : pg.slot_offset(it->row - 1);
            write_u16_le(pg.data.data() + 14 + 2 * it->row, 0);
            write_u16_le(pg.data.data() + 12, it->row);
            const std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * it->row);
            const std::uint16_t free_space = prev_end > slot_end
                ? static_cast<std::uint16_t>(prev_end - slot_end) : 0;
            write_u16_le(pg.data.data() + 2, free_space);
            pg.dirty = true;
        }
        for (const auto& lr : def.lval_refs) {
            if (lr.column_number != it->column_number || lr.free_page == 0) continue;
            auto st = usage_map_set(pages, lr.free_page, lr.free_row,
                                    it->page, pg.free_space() >= 32);
            if (!st.ok() && first.ok()) first = st;
            break;
        }
    }
    packed.clear();
    // Release exactly the pages this encode allocated (explicitly tracked;
    // with free-page reuse they are not a [before, EOF) range anymore).
    for (auto it = allocated.rbegin(); it != allocated.rend(); ++it) {
        const std::uint32_t p = it->page;
        if (p < 2 || p >= pages.size()) continue;
        Page& pg = pages[p];
        if (pg.type() != 0x01 || pg.tdef_page() != 0x4C41564C) continue; // 'LVAL'
        pg.data.fill(0);
        pg.dirty = true;
        for (const auto& lr : def.lval_refs) {
            if (lr.column_number != it->column_number) continue;
            if (lr.owned_page) {
                auto st = usage_map_set(pages, lr.owned_page, lr.owned_row, p, false);
                if (!st.ok() && first.ok()) first = st;
            }
            if (lr.free_page) {
                auto st = usage_map_set(pages, lr.free_page, lr.free_row, p, false);
                if (!st.ok() && first.ok()) first = st;
            }
            break;
        }
        auto st = global_set_page_used(pages, p, false);
        if (!st.ok() && first.ok()) first = st;
    }
    allocated.clear();
    return first;
}

// Column property constraints (Jackcess ColumnImpl validators): Required
// rejects nulls; AllowZeroLength=false rejects empty text/memo values.
// Both are properties (defaults: not required, zero length allowed), and
// ValidationRule expressions are not evaluated (mirroring Jackcess with
// expression evaluation disabled, its default).  Skipped entirely when
// the table handle carries no property maps.
Status validate_column_constraints(const TableDef& def, const Table& table,
                                   const std::vector<Value>& vals) {
    if (!table.has_properties) return Status::Ok();
    for (const auto& col : def.columns) {
        const PropertyMap* props = table.properties.column(col.name);
        if (props == nullptr) continue;
        const Value value = col.column_number < vals.size()
            ? vals[col.column_number] : Value{std::monostate{}};
        const bool is_null = std::holds_alternative<std::monostate>(value);
        if (col.type != 0x01 && is_null && props->boolean("Required", false)) {
            return Status(ErrorCode::InvalidArgument,
                          "null value in required column",
                          ErrorContext{def.name, col.name, 0, 0, ""});
        }
        if (!is_null && (col.type == 0x0A || col.type == 0x0C) &&
            !props->boolean("AllowZeroLength", true)) {
            const auto* str = std::get_if<std::string>(&value);
            if (str != nullptr && str->empty()) {
                return Status(ErrorCode::InvalidArgument,
                              "empty value in column that does not allow zero length",
                              ErrorContext{def.name, col.name, 0, 0, ""});
            }
        }
    }
    return Status::Ok();
}

Guid random_guid() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    Guid g;
    for (int i = 0; i < 16; i += 8) {
        std::uint64_t v = rng();
        for (int j = 0; j < 8; ++j) g.b[i + j] = static_cast<std::uint8_t>(v >> (j * 8));
    }
    g.b[6] = static_cast<std::uint8_t>((g.b[6] & 0x0F) | 0x40); // UUID v4
    g.b[8] = static_cast<std::uint8_t>((g.b[8] & 0x3F) | 0x80);
    return g;
}

Status patch_or_error(std::vector<Page>& pages, const TableDef& def) {
    if (!patch_tdef(pages, def))
        return Status(ErrorCode::CorruptFile, "failed to patch TDEF");
    return Status::Ok();
}

// Return long-value pages to their column's LVAL maps and to the global free
// map.  Access itself defers this work to compaction; doing it eagerly keeps
// a deleted/cleared table's pages reusable and the validator report clean.
Status release_lval_pages(const TableDef& def, std::vector<Page>& pages,
                          const std::vector<LvalPage>& refs, bool whole_table) {
    for (const auto& r : refs) {
        if (r.page < 2 || r.page >= pages.size()) continue;
        // Access packs several long values onto one LVAL page.  When only a
        // single row is being deleted we can only reclaim a page that holds
        // this value alone; otherwise another live row still points at it.
        if (!whole_table) {
            const Page& pg = pages[r.page];
            if (pg.type() != 0x01 || pg.num_rows() != 1) continue;
        }
        const LvalRef* lr = nullptr;
        for (const auto& cand : def.lval_refs) {
            if (cand.column_number == r.column_number) { lr = &cand; break; }
        }
        if (lr) {
            if (lr->owned_page) {
                auto st = usage_map_set(pages, lr->owned_page, lr->owned_row, r.page, false);
                if (!st.ok()) return st;
            }
            if (lr->free_page) {
                auto st = usage_map_set(pages, lr->free_page, lr->free_row, r.page, true);
                if (!st.ok()) return st;
            }
        }
        auto st = global_set_page_used(pages, r.page, false);
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

} // anon

Result<RowId> Table::insert(const std::vector<Value>& values) {
    try {
    if (!db_) return Status(ErrorCode::NoActiveTransaction, "no database");
    auto impl = std::static_pointer_cast<Database::Impl>(db_);
    if (!impl->in_transaction) return Status(ErrorCode::NoActiveTransaction, "no active transaction");

    // Work on a mutable copy so autonumber allocation can fill values in.
    std::vector<Value> vals = values;
    {
        std::size_t need = 0;
        for (const auto& c : def.columns) need = std::max(need, static_cast<std::size_t>(c.column_number) + 1);
        if (vals.size() < need) vals.resize(need, std::monostate{});
    }
    // LONG/GUID autonumber allocation (Jackcess AutoNumberGenerator):
    // a null value allocates the next counter value (TDEF stores the last
    // handed-out number; pre-increment), an explicit value is honoured and
    // raises the counter to at least that value.  The Impl high-water mark
    // keeps rolled-back allocations from being reused in this session;
    // a failed insert restores the counter (Jackcess restoreLast).
    struct AutoAlloc { std::int32_t before_def; std::int32_t before_hw; };
    std::vector<AutoAlloc> auto_allocs;
    auto restore_autonumbers = [&]() {
        if (auto_allocs.empty()) return;
        def.last_autonumber = static_cast<std::uint32_t>(auto_allocs.front().before_def);
        impl->autonumber_high_water[def.tdef_page] = auto_allocs.front().before_hw;
        auto_allocs.clear();
    };
    for (const auto& col : def.columns) {
        if (!col.is_auto_number()) continue;
        Value& v = vals[col.column_number];
        if (col.type == 0x04) { // LONG counter
            std::int32_t& hw = impl->autonumber_high_water[def.tdef_page];
            const std::int32_t eff = std::max(static_cast<std::int32_t>(def.last_autonumber), hw);
            if (std::holds_alternative<std::monostate>(v)) {
                if (eff == INT32_MAX) {
                    restore_autonumbers();
                    return Status(ErrorCode::InvalidArgument, "autonumber overflow",
                                  ErrorContext{def.name, col.name, 0, 0, ""});
                }
                auto_allocs.push_back({static_cast<std::int32_t>(def.last_autonumber), hw});
                const std::int32_t next = eff + 1;
                def.last_autonumber = static_cast<std::uint32_t>(next);
                hw = next;
                v = Value{next};
            } else if (std::holds_alternative<std::int32_t>(v)) {
                const std::int32_t explicit_val = std::get<std::int32_t>(v);
                if (explicit_val > eff) {
                    auto_allocs.push_back({static_cast<std::int32_t>(def.last_autonumber), hw});
                    def.last_autonumber = static_cast<std::uint32_t>(explicit_val);
                    hw = explicit_val;
                }
            } else if (const auto* p64 = std::get_if<std::int64_t>(&v)) {
                if (*p64 >= INT32_MIN && *p64 <= INT32_MAX) {
                    const std::int32_t explicit_val = static_cast<std::int32_t>(*p64);
                    v = Value{explicit_val};
                    if (explicit_val > eff) {
                        auto_allocs.push_back({static_cast<std::int32_t>(def.last_autonumber), hw});
                        def.last_autonumber = static_cast<std::uint32_t>(explicit_val);
                        hw = explicit_val;
                    }
                }
            }
        } else if (col.type == 0x0F && col.is_auto_number_guid()) {
            if (std::holds_alternative<std::monostate>(v)) v = Value{random_guid()};
        }
    }
    {
        auto cst = validate_column_constraints(def, *this, vals);
        if (!cst.ok()) { restore_autonumbers(); return cst; }
    }

    // Pre-validate every index BEFORE mutating anything: key encoding, and
    // nulls in primary-key/required index columns.  A failure here leaves
    // the transaction untouched (RowCodec::encode below is the first step
    // that allocates pages); autonumber allocations are restored.
    struct Prepared { std::vector<std::uint8_t> key; bool skip = false; bool null_entry = false; };
    std::vector<Prepared> prepared(def.indexes.size());
    for (std::size_t ii = 0; ii < def.indexes.size(); ++ii) {
        auto& idx = def.indexes[ii];
        prepared[ii].null_entry = index_entry_is_null(def, idx, vals);
        if ((idx.primary_key || idx.required) && !prepared[ii].null_entry) {
            for (std::uint16_t colnum : idx.column_numbers) {
                const ColumnDef* col = nullptr;
                for (const auto& c : def.columns) if (c.column_number == colnum) { col = &c; break; }
                if (col != nullptr && col->type == 0x01) continue; // BOOLEAN never null
                if (colnum >= vals.size() ||
                    std::holds_alternative<std::monostate>(vals[colnum])) {
                    restore_autonumbers();
                    return Status(ErrorCode::InvalidArgument,
                                  "null value in primary key / required index column");
                }
            }
        }
        if (idx.ignore_nulls && prepared[ii].null_entry) { prepared[ii].skip = true; continue; }
        auto k = encode_index_key(def, idx, vals);
        if (!k.ok()) { restore_autonumbers(); return k.status(); }
        prepared[ii].key = k.value();
    }

    // Long-value pages allocated by the encode below must not leak when the
    // insert later fails (duplicate key, TDEF patch failure, ...): the
    // explicitly tracked fresh LVAL pages are released, and rows packed
    // onto pre-existing pages are removed again (in reverse).
    std::vector<EncodeOptions::PackedLval> packed_lvals;
    std::vector<EncodeOptions::AllocatedLval> allocated_lvals;
    EncodeOptions enc_opts;
    enc_opts.packed_lvals = &packed_lvals;
    enc_opts.allocated_lvals = &allocated_lvals;
    auto cleanup_after_encode = [&]() -> Status {
        auto st = release_encoded_lvals(def, impl->pages, allocated_lvals, packed_lvals);
        restore_autonumbers();
        return st;
    };

    auto enc = RowCodec::encode(def, vals, impl->pages, enc_opts);
    if (!enc.ok()) {
        (void)cleanup_after_encode();
        return enc.status();
    }
    const std::size_t row_len = enc.value().size();
    if (row_len + 2 > PAGE_SIZE - 14) {
        (void)cleanup_after_encode();
        return Status(ErrorCode::RowTooLarge, "row does not fit on a page");
    }

    // Find a data page that can really hold this row.  Use the slot array,
    // not the free-space header, so a stale header can never make us write
    // past the slot array.  Start from the per-table hint (the page used by
    // the previous insert) and then scan backwards, since fresh pages are
    // appended near the end of the file.
    std::uint32_t target = 0;
    // Owned-map membership snapshot for this insert: a page freed by
    // clear()/drop and not yet reused still carries this table's TDEF
    // number in its stale header bytes, so tdef alone is not proof of
    // ownership.  (Skipped entirely for tables without an owned map.)
    auto owned_r = def.owned_page
        ? read_usage_map(impl->pages[def.owned_page], def.owned_row, false)
        : Result<UsageMap>(Status(ErrorCode::NotFound, "no owned map"));
    auto owned_contains = [&](std::uint32_t pno) -> bool {
        if (def.owned_page == 0) return true;
        if (!owned_r.ok()) return false;
        const UsageMap& m = owned_r.value();
        if (!m.is_reference) {
            if (pno < m.start_page) return false;
            const std::uint32_t off = pno - m.start_page;
            if (off / 8 >= m.bitmap.size()) return false;
            return ((m.bitmap[off / 8] >> (off % 8)) & 1) != 0;
        }
        const std::uint32_t seg = pno / 32736u;
        if (seg >= m.map_pages.size()) return false;
        const std::uint32_t mp = m.map_pages[seg];
        if (mp == 0 || mp >= impl->pages.size()) return false;
        const std::uint32_t local = pno - seg * 32736u;
        return ((impl->pages[mp].data[4 + local / 8] >> (local % 8)) & 1) != 0;
    };
    auto fits = [&](std::uint32_t pno) {
        if (pno < 2 || pno >= impl->pages.size()) return false;
        if (!owned_contains(pno)) return false;
        const Page& pg = impl->pages[pno];
        if (pg.type() != 0x01 || pg.tdef_page() != def.tdef_page) return false;
        if (pg.num_rows() >= 255) return false;
        return page_free_space(pg) >= row_len + 2;
    };
    auto hint_it = impl->last_data_page.find(def.tdef_page);
    if (hint_it != impl->last_data_page.end() && fits(hint_it->second)) {
        target = hint_it->second;
    } else {
        for (std::uint32_t pno = static_cast<std::uint32_t>(impl->pages.size());
             pno-- > 2; ) {
            if (fits(pno)) { target = pno; break; }
        }
    }
    auto alloc_data_page = [&]() -> Status {
        target = alloc_page(impl->pages);
        if (target == 0) return Status(ErrorCode::DatabaseFull, "no page for row");
        init_data_page(impl->pages[target], def.tdef_page);
        return map_set(def, nullptr, impl->pages, target, true, false); // owned
    };
    if (target == 0) {
        auto st = alloc_data_page();
        if (!st.ok()) { (void)cleanup_after_encode(); return st; }
    }
    impl->last_data_page[def.tdef_page] = target;

    // Append.  If the chosen page turns out not to fit (race with a stale
    // free-space computation), allocate a fresh page instead of failing.
    std::uint16_t nr = 0;
    if (!append_row_to_page(impl->pages[target], enc.value())) {
        auto st = alloc_data_page();
        if (!st.ok()) { (void)cleanup_after_encode(); return st; }
        if (!append_row_to_page(impl->pages[target], enc.value())) {
            (void)cleanup_after_encode();
            return Status(ErrorCode::RowTooLarge, "row does not fit on a page");
        }
    }
    impl->last_data_page[def.tdef_page] = target;
    nr = static_cast<std::uint16_t>(impl->pages[target].num_rows() - 1);

    // Undo the just-appended row and rebuild every index from the live set.
    // Used when a later step fails after earlier indexes were updated, so
    // no index can be left pointing at a deleted row.  Ownership counters
    // (unique_entry_count) are recomputed by rebuild_index.
    auto rollback_appended = [&]() -> Status {
        (void)cleanup_after_encode();
        std::uint16_t sl = impl->pages[target].slot_raw(nr);
        write_u16_le(impl->pages[target].data.data() + 14 + 2 * nr,
                     static_cast<std::uint16_t>(sl | Page::DELETED_ROW_MASK));
        auto t = Table::open(def.tdef_page, impl->read_page,
                             static_cast<std::uint32_t>(impl->pages.size()));
        if (t.ok()) {
            auto all = t.value().scan_rows();
            if (all.ok()) {
                for (auto& idx2 : def.indexes) {
                    auto rb = rebuild_index(def, idx2, all.value(), impl->pages);
                    if (!rb.ok()) return rb.status();
                }
            }
        }
        auto pst = patch_or_error(impl->pages, def);
        if (!pst.ok()) return pst;
        write_header(impl->pages[0].data.data(), impl->header);
        return Status::Ok();
    };

    {
        auto st = map_set(def, nullptr, impl->pages, target, true, true); // has free space
        if (!st.ok()) { (void)rollback_appended(); return st; }
        if (page_free_space(impl->pages[target]) < 2) {
            st = map_set(def, nullptr, impl->pages, target, false, true);
            if (!st.ok()) { (void)rollback_appended(); return st; }
        }
    }

    // Unique-index rejection and incremental index maintenance.
    for (std::size_t ii = 0; ii < def.indexes.size(); ++ii) {
        if (prepared[ii].skip) continue;
        auto& idx = def.indexes[ii];
        auto ir = index_insert_entry(def, idx, impl->pages, prepared[ii].key,
                                     target, static_cast<std::uint8_t>(nr),
                                     idx.unique, idx.ignore_nulls,
                                     prepared[ii].null_entry);
        if (!ir.ok()) {
            (void)rollback_appended();
            return ir.status();
        }
    }

    def.row_count++;
    {
        auto pst = patch_or_error(impl->pages, def);
        if (!pst.ok()) { (void)rollback_appended(); return pst; }
    }
    write_header(impl->pages[0].data.data(), impl->header);

    return RowId{target, nr};

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

namespace {

// Follow an overflow chain (writer-side, in-memory pages) to the slot that
// holds the complete row body.  Mirrors RowCodec::decode's resolution:
// each overflow slot's first 4 bytes are {next_row:u8, next_page:u24 BE}.
struct FinalRowLoc {
    std::uint32_t page = 0;
    std::uint16_t slot = 0;
    std::uint16_t start = 0;
    std::uint16_t end = 0;
    bool overflow_headed = false;
};

// Physical end of a slot body: the next higher slot offset on the page, or
// PAGE_SIZE.  The slot-order shortcut (slot i-1's offset) only holds when
// bodies were appended strictly in slot order; reused/deleted slots break
// that ordering, so the update paths must use physical successors
// (fuzzer/export-found "row bounds bad during page rewrite").
static std::uint16_t physical_row_end(const Page& pg, std::uint16_t slot) {
    const std::uint16_t start = pg.slot_offset(slot);
    std::uint16_t end = static_cast<std::uint16_t>(PAGE_SIZE);
    const std::uint16_t nr = pg.num_rows();
    for (std::uint16_t i = 0; i < nr; ++i) {
        if (pg.slot_raw(i) == 0) continue;
        const std::uint16_t s2 = pg.slot_offset(i);
        if (s2 > start && s2 < end) end = s2;
    }
    return end;
}

Result<FinalRowLoc> locate_final_row(const TableDef& def, std::vector<Page>& pages,
                                     std::uint32_t header_page, std::uint16_t header_slot) {
    FinalRowLoc loc;
    std::set<std::pair<std::uint32_t, std::uint16_t>> seen;
    std::uint32_t cur_page = header_page;
    std::uint16_t cur_slot = header_slot;
    for (int hop = 0; hop <= 64; ++hop) {
        if (cur_page >= pages.size())
            return Status(ErrorCode::CorruptFile, "overflow target page out of range");
        Page& pg = pages[cur_page];
        if (pg.type() != 0x01 || pg.tdef_page() != def.tdef_page)
            return Status(ErrorCode::CorruptFile, "overflow target is not a table data page");
        if (pg.num_rows() > (PAGE_SIZE - 14) / 2 || cur_slot >= pg.num_rows())
            return Status(ErrorCode::CorruptFile, "overflow target row out of range");
        const std::uint16_t slot = pg.slot_raw(cur_slot);
        const std::uint16_t start = pg.slot_offset(cur_slot);
        const std::uint16_t end = physical_row_end(pg, cur_slot);
        if (start < 14 + 2 * pg.num_rows() || start >= end || end > PAGE_SIZE)
            return Status(ErrorCode::CorruptFile, "overflow row bounds bad");
        loc.page = cur_page;
        loc.slot = cur_slot;
        loc.start = start;
        loc.end = end;
        if (!(slot & Page::OVERFLOW_ROW_MASK)) return loc;
        if (start + 4 > end)
            return Status(ErrorCode::CorruptFile, "overflow header too short");
        const std::uint8_t next_row = pg.data[start];
        const std::uint32_t next_page = read_u24_le(pg.data.data() + start + 1);
        if (next_page == 0)
            return Status(ErrorCode::CorruptFile, "overflow missing final row");
        if (!seen.insert({cur_page, cur_slot}).second)
            return Status(ErrorCode::OverflowCycle, "overflow pointer cycle");
        loc.overflow_headed = true;
        cur_page = next_page;
        cur_slot = next_row;
    }
    return Status(ErrorCode::OverflowTooLong, "overflow chain too long");
}

// Rewrite one data page with `target_slot`'s body replaced by `new_body`,
// repacking all slot bodies from the end of the page in slot order (slot
// flags preserved, empty slots stay empty).  Used for in-place shrink
// updates, where simply shortening one slot would corrupt its neighbours'
// computed ends.  Bodies are snapshotted before anything is overwritten.
Status rewrite_page_with_body(std::vector<Page>& pages, std::uint32_t page_no,
                              std::uint16_t target_slot, const Bytes& new_body) {
    if (page_no >= pages.size())
        return Status(ErrorCode::CorruptFile, "page out of range");
    const Page orig = pages[page_no];
    const std::uint16_t nr = orig.num_rows();
    if (nr > (PAGE_SIZE - 14) / 2 || target_slot >= nr)
        return Status(ErrorCode::CorruptFile, "row slot out of range");
    struct SlotBody { std::uint16_t raw; Bytes body; bool empty; };
    std::vector<SlotBody> slots;
    slots.reserve(nr);
    std::size_t total = 14 + 2 * static_cast<std::size_t>(nr);
    for (std::uint16_t i = 0; i < nr; ++i) {
        const std::uint16_t raw = orig.slot_raw(i);
        if (raw == 0) { slots.push_back({0, {}, true}); continue; }
        const std::uint16_t start = orig.slot_offset(i);
        const std::uint16_t end = physical_row_end(orig, i);
        if (start >= end || end > PAGE_SIZE)
            return Status(ErrorCode::CorruptFile, "row bounds bad during page rewrite");
        SlotBody sb;
        sb.raw = raw;
        sb.empty = false;
        if (i == target_slot) sb.body = new_body;
        else sb.body.assign(orig.data.begin() + start, orig.data.begin() + end);
        total += sb.body.size();
        slots.push_back(std::move(sb));
    }
    if (total > PAGE_SIZE)
        return Status(ErrorCode::InternalError, "rewritten page does not fit");
    Page& pg = pages[page_no];
    std::size_t pos = PAGE_SIZE;
    for (std::uint16_t i = 0; i < nr; ++i) {
        auto& sb = slots[i];
        if (sb.empty) {
            write_u16_le(pg.data.data() + 14 + 2 * i, 0);
            continue;
        }
        pos -= sb.body.size();
        std::memcpy(pg.data.data() + pos, sb.body.data(), sb.body.size());
        const std::uint16_t new_raw = static_cast<std::uint16_t>((sb.raw & 0xE000) | pos);
        write_u16_le(pg.data.data() + 14 + 2 * i, new_raw);
    }
    write_u16_le(pg.data.data() + 12, nr);
    const std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * nr);
    if (pos > slot_end) std::memset(pg.data.data() + slot_end, 0, pos - slot_end);
    write_u16_le(pg.data.data() + 2,
                 static_cast<std::uint16_t>(pos > slot_end ? pos - slot_end : 0));
    pg.dirty = true;
    return Status::Ok();
}

} // namespace

Status Table::update(RowId id, const std::vector<Value>& values) {
    try {
    if (!db_) return Status(ErrorCode::NoActiveTransaction, "no database");
    auto impl = std::static_pointer_cast<Database::Impl>(db_);
    if (!impl->in_transaction) return Status(ErrorCode::NoActiveTransaction, "no active transaction");
    if (id.page >= impl->pages.size()) return Status(ErrorCode::NotFound, "row not found");
    Page& pg = impl->pages[id.page];
    if (pg.type() != 0x01 || pg.num_rows() > (PAGE_SIZE - 14) / 2 ||
        id.row >= pg.num_rows()) return Status(ErrorCode::NotFound, "row not found");
    const std::uint16_t orig_header_raw = pg.slot_raw(id.row);
    if (orig_header_raw == 0 || (orig_header_raw & Page::DELETED_ROW_MASK)) return Status(ErrorCode::NotFound, "row not found");
    std::vector<LvalPage> lval_pages;
    auto decoded = RowCodec::decode(def, pg, id.row, impl->read_page, false, &lval_pages);
    if (!decoded.ok()) return decoded.status();
    const std::vector<Value> oldvals = decoded.value().values;

    auto final_r = locate_final_row(def, impl->pages, id.page, id.row);
    if (!final_r.ok()) return final_r.status();
    const FinalRowLoc fin = final_r.value();
    const std::size_t old_final_len = static_cast<std::size_t>(fin.end - fin.start);

    // Working copy of the new values: autonumber columns always preserve
    // the existing row's value (Jackcess handleAutoNumbersForUpdate).
    std::vector<Value> vals = values;
    {
        std::size_t need = 0;
        for (const auto& c : def.columns) need = std::max(need, static_cast<std::size_t>(c.column_number) + 1);
        if (vals.size() < need) vals.resize(need, std::monostate{});
        for (const auto& col : def.columns) {
            if (!col.is_auto_number()) continue;
            if (col.column_number < oldvals.size() && col.column_number < vals.size())
                vals[col.column_number] = oldvals[col.column_number];
        }
    }
    {
        auto cst = validate_column_constraints(def, *this, vals);
        if (!cst.ok()) return cst;
    }
    // Validate old and new index keys BEFORE mutating.
    for (auto& idx : def.indexes) {
        if (!(idx.ignore_nulls && index_entry_is_null(def, idx, oldvals))) {
            auto k = encode_index_key(def, idx, oldvals);
            if (!k.ok()) return k.status();
        }
        if (!(idx.ignore_nulls && index_entry_is_null(def, idx, vals))) {
            auto k = encode_index_key(def, idx, vals);
            if (!k.ok()) return k.status();
            if ((idx.primary_key || idx.required) &&
                !index_entry_is_null(def, idx, vals)) {
                for (std::uint16_t colnum : idx.column_numbers) {
                    const ColumnDef* col = nullptr;
                    for (const auto& c : def.columns) if (c.column_number == colnum) { col = &c; break; }
                    if (col != nullptr && col->type == 0x01) continue;
                    if (colnum >= vals.size() ||
                        std::holds_alternative<std::monostate>(vals[colnum])) {
                        return Status(ErrorCode::InvalidArgument,
                                      "null value in primary key / required index column");
                    }
                }
            }
        }
    }

    // Encode the new row body (allocates its long-value pages).
    std::vector<EncodeOptions::PackedLval> packed_lvals;
    std::vector<EncodeOptions::AllocatedLval> allocated_lvals;
    EncodeOptions enc_opts;
    enc_opts.packed_lvals = &packed_lvals;
    enc_opts.allocated_lvals = &allocated_lvals;
    auto release_new_lvals = [&]() {
        (void)release_encoded_lvals(def, impl->pages, allocated_lvals, packed_lvals);
    };
    auto enc = RowCodec::encode(def, vals, impl->pages, enc_opts);
    if (!enc.ok()) { release_new_lvals(); return enc.status(); }
    const Bytes new_body = enc.value();
    const bool grow = new_body.size() > old_final_len;

    // Snapshots for failure restore (data pages only; LVAL pages are
    // released separately and index pages are rebuilt below).
    const Page saved_header = impl->pages[id.page];
    const Page saved_final = impl->pages[fin.page];
    auto rebuild_all_indexes = [&]() -> Status {
        auto t = Table::open(def.tdef_page, impl->read_page,
                             static_cast<std::uint32_t>(impl->pages.size()));
        if (!t.ok()) return t.status();
        auto all = t.value().scan_rows();
        if (!all.ok()) return all.status();
        for (auto& idx2 : def.indexes) {
            auto rb = rebuild_index(def, idx2, all.value(), impl->pages);
            if (!rb.ok()) return rb.status();
        }
        return Status::Ok();
    };
    auto restore_and_fail = [&](const Status& st) -> Status {
        impl->pages[id.page] = saved_header;
        if (fin.page != id.page) impl->pages[fin.page] = saved_final;
        release_new_lvals();
        (void)rebuild_all_indexes();
        (void)patch_or_error(impl->pages, def);
        return st;
    };

    // Temporarily mark the header slot deleted so index rebuilds exclude
    // the row, then remove its old entries.
    {
        Page& hp = impl->pages[id.page];
        write_u16_le(hp.data.data() + 14 + 2 * id.row,
                     static_cast<std::uint16_t>(orig_header_raw | Page::DELETED_ROW_MASK));
        hp.dirty = true;
    }
    for (auto& idx : def.indexes) {
        auto k = encode_index_key(def, idx, oldvals);
        if (!k.ok()) continue; // validated above unless ignore-nulls skip
        auto dr = index_delete_entry(def, idx, impl->pages, k.value(), id.page,
                                     static_cast<std::uint8_t>(id.row));
        if (!dr.ok()) return restore_and_fail(dr.status());
    }

    // Place the new body: in place when it fits the final row's space
    // (equal size: overwrite; smaller: rewrite that page packed), else
    // relocate to a fresh deleted-marked slot and point the header at it
    // (Jackcess overflow-on-update layout; the header RowId is stable).
    Status mst;
    bool same_page_done = false;
    if (!grow) {
        if (new_body.size() == old_final_len) {
            Page& fp = impl->pages[fin.page];
            std::memcpy(fp.data.data() + fin.start, new_body.data(), new_body.size());
            fp.dirty = true;
        } else {
            mst = rewrite_page_with_body(impl->pages, fin.page, fin.slot, new_body);
        }
    } else {
        // Same-page repack first when the final row lives on the header
        // page (not overflow-headed) and the repacked page still fits:
        // keeps the row inline-headed (small growths stay in place, as
        // Access/Jackcess lay them out) instead of always overflowing.
        // DAO's MSysDb catalog read, in particular, does not follow
        // overflow pointers and rejects overflow-headed MSysDb rows.
        if (!fin.overflow_headed && fin.page == id.page) {
            const Page& hp0 = impl->pages[fin.page];
            const std::uint16_t nr0 = hp0.num_rows();
            if (nr0 <= (PAGE_SIZE - 14) / 2 && fin.slot < nr0) {
                std::size_t total = 14 + 2 * static_cast<std::size_t>(nr0) + new_body.size();
                bool ok_tot = true;
                for (std::uint16_t i = 0; i < nr0; ++i) {
                    if (i == fin.slot || hp0.slot_raw(i) == 0) continue;
                    const std::uint16_t os = hp0.slot_offset(i);
                    const std::uint16_t oe = physical_row_end(hp0, i);
                    if (os >= oe || oe > PAGE_SIZE) { ok_tot = false; break; }
                    total += oe - os;
                }
                if (ok_tot && total <= PAGE_SIZE) {
                    mst = rewrite_page_with_body(impl->pages, fin.page, fin.slot, new_body);
                    same_page_done = mst.ok();
                }
            }
        }
        if (!same_page_done) {
        std::uint32_t target = 0;
        // Same owned-map membership guard as insert: a page freed by
        // clear() (global pool) still carries this table's stale header
        // bytes, so tdef alone would let us append onto it and resurrect
        // its stale slots (including dangling overflow pointers) as live
        // rows.  Snapshot the owned map once for the scan.
        auto owned_r_upd = def.owned_page
            ? read_usage_map(impl->pages[def.owned_page], def.owned_row, false)
            : Result<UsageMap>(Status(ErrorCode::NotFound, "no owned map"));
        auto owned_contains_upd = [&](std::uint32_t pno) -> bool {
            if (def.owned_page == 0) return true;
            if (!owned_r_upd.ok()) return false;
            const UsageMap& m = owned_r_upd.value();
            if (!m.is_reference) {
                if (pno < m.start_page) return false;
                const std::uint32_t off = pno - m.start_page;
                if (off / 8 >= m.bitmap.size()) return false;
                return ((m.bitmap[off / 8] >> (off % 8)) & 1) != 0;
            }
            const std::uint32_t seg = pno / 32736u;
            if (seg >= m.map_pages.size()) return false;
            const std::uint32_t mp = m.map_pages[seg];
            if (mp == 0 || mp >= impl->pages.size()) return false;
            const std::uint32_t local = pno - seg * 32736u;
            return ((impl->pages[mp].data[4 + local / 8] >> (local % 8)) & 1) != 0;
        };
        auto fits = [&](std::uint32_t pno) {
            if (pno < 2 || pno >= impl->pages.size()) return false;
            if (!owned_contains_upd(pno)) return false;
            const Page& candidate = impl->pages[pno];
            if (candidate.type() != 0x01 || candidate.tdef_page() != def.tdef_page) return false;
            if (candidate.num_rows() >= 255) return false;
            return page_free_space(candidate) >= new_body.size() + 2;
        };
        for (std::uint32_t pno = static_cast<std::uint32_t>(impl->pages.size()); pno-- > 2; ) {
            if (fits(pno)) { target = pno; break; }
        }
        std::uint16_t new_slot = 0;
        bool appended = false;
        if (target != 0 && append_row_to_page(impl->pages[target], new_body)) {
            new_slot = static_cast<std::uint16_t>(impl->pages[target].num_rows() - 1);
            appended = true;
        }
        if (!appended) {
            target = alloc_page(impl->pages);
            if (target == 0) {
                mst = Status(ErrorCode::DatabaseFull, "no page for updated row");
            } else {
                init_data_page(impl->pages[target], def.tdef_page);
                mst = map_set(def, nullptr, impl->pages, target, true, false);
                if (mst.ok()) {
                    if (append_row_to_page(impl->pages[target], new_body)) {
                        new_slot = static_cast<std::uint16_t>(impl->pages[target].num_rows() - 1);
                        appended = true;
                    } else mst = Status(ErrorCode::RowTooLarge, "updated row does not fit on a page");
                }
            }
        }
        if (mst.ok()) {
            // Overflow targets are marked deleted by convention (the header
            // slot is the live reference).
            Page& tp = impl->pages[target];
            const std::uint16_t traw = tp.slot_raw(new_slot);
            write_u16_le(tp.data.data() + 14 + 2 * new_slot,
                         static_cast<std::uint16_t>(traw | Page::DELETED_ROW_MASK));
            tp.dirty = true;
            mst = map_set(def, nullptr, impl->pages, target, true, true);
            // map_set may append a bitmap page (reallocation): re-index
            // instead of touching the pre-append `tp` reference.
            if (mst.ok() && page_free_space(impl->pages[target]) < 2)
                mst = map_set(def, nullptr, impl->pages, target, false, true);
            impl->last_data_page[def.tdef_page] = target;
        }
        if (mst.ok()) {
            Page& hp = impl->pages[id.page];
            const std::uint16_t hstart = hp.slot_offset(id.row);
            const std::uint16_t hend = (id.row == 0)
                ? static_cast<std::uint16_t>(PAGE_SIZE) : hp.slot_offset(id.row - 1);
            hp.data[hstart] = static_cast<std::uint8_t>(new_slot);
            write_u24_le(hp.data.data() + hstart + 1, target);
            if (hend > hstart + 4)
                std::memset(hp.data.data() + hstart + 4, 0, hend - (hstart + 4));
            hp.dirty = true;
        }
        } // if (!same_page_done)
    }
    if (!mst.ok()) return restore_and_fail(mst);

    // Restore the header slot flags (clear the temporary deleted bit; a
    // relocated row gains the overflow flag).
    {
        Page& hp = impl->pages[id.page];
        std::uint16_t raw = hp.slot_raw(id.row);
        raw = static_cast<std::uint16_t>(raw & ~Page::DELETED_ROW_MASK);
        if (grow && !same_page_done && !fin.overflow_headed) raw = static_cast<std::uint16_t>(raw | Page::OVERFLOW_ROW_MASK);
        write_u16_le(hp.data.data() + 14 + 2 * id.row, raw);
        hp.dirty = true;
    }

    // Insert the new index entries at the (stable) header RowId.
    for (auto& idx : def.indexes) {
        const bool null_entry = index_entry_is_null(def, idx, vals);
        if (idx.ignore_nulls && null_entry) continue;
        auto k = encode_index_key(def, idx, vals);
        if (!k.ok()) return restore_and_fail(k.status());
        auto ir = index_insert_entry(def, idx, impl->pages, k.value(), id.page,
                                     static_cast<std::uint8_t>(id.row),
                                     idx.unique, idx.ignore_nulls, null_entry);
        if (!ir.ok()) return restore_and_fail(ir.status());
    }

    // Only now, with the new row safely in, release the old long values.
    {
        auto st = release_lval_pages(def, impl->pages, lval_pages, false);
        if (!st.ok()) return st;
    }
    {
        auto pst = patch_or_error(impl->pages, def);
        if (!pst.ok()) return pst;
    }
    write_header(impl->pages[0].data.data(), impl->header);
    return Status::Ok();

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

Status Table::clear() {
    try {
    if (!db_) return Status(ErrorCode::NoActiveTransaction, "no database");
    auto impl = std::static_pointer_cast<Database::Impl>(db_);
    if (!impl->in_transaction) return Status(ErrorCode::NoActiveTransaction, "no active transaction");

    std::vector<LvalPage> lval_pages;
    std::vector<std::uint32_t> data_page_nos = data_pages();
    // Collect long-value pages from live rows first (for release below).
    for (std::uint32_t pno : data_page_nos) {
        if (pno >= impl->pages.size()) continue;
        Page& pg = impl->pages[pno];
        if (pg.type() != 0x01 || pg.tdef_page() != def.tdef_page) continue;
        std::uint16_t nr = pg.num_rows();
        if (nr > (PAGE_SIZE - 14) / 2) continue;
        for (std::uint16_t i = 0; i < nr; ++i) {
            std::uint16_t sl = pg.slot_raw(i);
            if (sl == 0 || (sl & Page::DELETED_ROW_MASK)) continue;
            (void)RowCodec::decode(def, pg, i, impl->read_page, false, &lval_pages);
        }
    }
    // Release every data page to the global free pool.  The previous
    // behaviour (mark rows deleted, keep pages in the owned map) left
    // deleted-row husks that insert could not reuse (slot array still
    // full), so every rebuild appended a fresh copy of the table at EOF
    // and roughly doubled its page count - Access/Bahi-Khata then lock
    // twice as many pages scanning the table and can exhaust Jet's
    // lock budget on a simple voucher save.
    for (std::uint32_t pno : data_page_nos) {
        if (pno < 2 || pno >= impl->pages.size()) continue;
        {
            auto st = map_set(def, nullptr, impl->pages, pno, false, false);
            if (!st.ok()) return st;
            st = map_set(def, nullptr, impl->pages, pno, false, true);
            if (!st.ok()) return st;
        }
        const Page& pg = impl->pages[pno];
        if (pg.type() == 0x01 && pg.tdef_page() == def.tdef_page) {
            auto st = global_set_page_used(impl->pages, pno, false);
            if (!st.ok()) return st;
        }
    }
    impl->last_data_page.erase(def.tdef_page);
    def.row_count = 0;
    for (auto& idx : def.indexes) {
        auto r = rebuild_index(def, idx, {}, impl->pages);
        if (!r.ok()) return r.status();
    }
    {
        auto st = release_lval_pages(def, impl->pages, lval_pages, true);
        if (!st.ok()) return st;
    }
    {
        auto pst = patch_or_error(impl->pages, def);
        if (!pst.ok()) return pst;
    }
    write_header(impl->pages[0].data.data(), impl->header);
    return Status::Ok();

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

Status Table::erase(RowId id) {
    try {
    if (!db_) return Status(ErrorCode::NoActiveTransaction, "no database");
    auto impl = std::static_pointer_cast<Database::Impl>(db_);
    if (!impl->in_transaction) return Status(ErrorCode::NoActiveTransaction, "no active transaction");
    if (id.page >= impl->pages.size()) return Status(ErrorCode::NotFound, "row not found");
    Page& pg = impl->pages[id.page];
    if (pg.type() != 0x01 || pg.num_rows() > (PAGE_SIZE - 14) / 2 ||
        id.row >= pg.num_rows()) return Status(ErrorCode::NotFound, "row not found");
    const std::uint16_t orig_sl = pg.slot_raw(id.row);
    if (orig_sl == 0 || (orig_sl & Page::DELETED_ROW_MASK)) return Status(ErrorCode::NotFound, "row not found");
    // Decode and pre-encode before marking deleted: a failure here leaves
    // the row and every index untouched.
    std::vector<LvalPage> lval_pages;
    auto decoded = RowCodec::decode(def, pg, id.row, impl->read_page, false, &lval_pages);
    if (!decoded.ok()) return decoded.status();
    const std::vector<Value> vals = decoded.value().values;
    for (auto& idx : def.indexes) {
        if (idx.ignore_nulls && index_entry_is_null(def, idx, vals)) continue;
        auto k = encode_index_key(def, idx, vals);
        if (!k.ok()) return k.status();
    }
    write_u16_le(pg.data.data() + 14 + 2 * id.row,
                 static_cast<std::uint16_t>(orig_sl | Page::DELETED_ROW_MASK));
    if (def.row_count > 0) def.row_count--;
    for (auto& idx : def.indexes) {
        auto k = encode_index_key(def, idx, vals);
        if (!k.ok()) continue; // validated above unless ignore-nulls skip
        auto dr = index_delete_entry(def, idx, impl->pages, k.value(), id.page,
                                     static_cast<std::uint8_t>(id.row));
        if (!dr.ok()) {
            // Restore the row and rebuild every index from the live set.
            write_u16_le(impl->pages[id.page].data.data() + 14 + 2 * id.row, orig_sl);
            if (def.row_count < 0xFFFFFFFFu) def.row_count++;
            auto t = Table::open(def.tdef_page, impl->read_page,
                                 static_cast<std::uint32_t>(impl->pages.size()));
            if (t.ok()) {
                auto all = t.value().scan_rows();
                if (all.ok()) for (auto& idx2 : def.indexes)
                    (void)rebuild_index(def, idx2, all.value(), impl->pages);
            }
            (void)patch_or_error(impl->pages, def);
            return dr.status();
        }
    }
    {
        auto st = release_lval_pages(def, impl->pages, lval_pages, false);
        if (!st.ok()) return st;
    }
    {
        auto pst = patch_or_error(impl->pages, def);
        if (!pst.ok()) return pst;
    }
    write_header(impl->pages[0].data.data(), impl->header);
    return Status::Ok();

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

Result<Row> Table::read_row(RowId id) const {
    Page pg = read_page(id.page);
    if (pg.type() != 0x01 || pg.tdef_page() != def.tdef_page)
        return Status(ErrorCode::NotFound, "row not found");
    if (pg.num_rows() > (PAGE_SIZE - 14) / 2 || id.row >= pg.num_rows())
        return Status(ErrorCode::NotFound, "row not found");
    const std::uint16_t sl = pg.slot_raw(id.row);
    if (sl == 0 || (sl & Page::DELETED_ROW_MASK))
        return Status(ErrorCode::NotFound, "row not found");
    auto r = RowCodec::decode(def, pg, id.row, read_page, DecodeOptions{});
    if (!r.ok()) return r.status();
    Row row = r.unwrap();
    row.page_number = id.page;
    row.slot_index = id.row;
    row.deleted = false;
    return row;
}

Status Table::reindex(const std::string& index_name) {
    if (!db_) return Status(ErrorCode::NoActiveTransaction, "no database");
    auto impl = std::static_pointer_cast<Database::Impl>(db_);
    if (!impl->in_transaction) return Status(ErrorCode::NoActiveTransaction, "no active transaction");
    int found = -1;
    for (std::size_t i = 0; i < def.indexes.size(); ++i) {
        const std::string& a = def.indexes[i].name;
        bool equal = a.size() == index_name.size();
        if (equal) {
            for (std::size_t c = 0; c < a.size(); ++c) {
                if (std::tolower(static_cast<unsigned char>(a[c])) !=
                    std::tolower(static_cast<unsigned char>(index_name[c]))) { equal = false; break; }
            }
        }
        if (equal) { found = static_cast<int>(i); break; }
    }
    if (found < 0) return Status(ErrorCode::NotFound, "index not found: " + index_name);
    auto rows = scan_rows();
    if (!rows.ok()) return rows.status();
    auto rb = rebuild_index(def, def.indexes[static_cast<std::size_t>(found)],
                            rows.value(), impl->pages);
    if (!rb.ok()) return rb.status();
    auto pst = patch_or_error(impl->pages, def);
    if (!pst.ok()) return pst;
    write_header(impl->pages[0].data.data(), impl->header);
    return Status::Ok();
}

} // namespace jet4
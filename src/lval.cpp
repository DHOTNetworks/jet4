#include "jet4/lval.h"
#include "jet4/usage_map.h"

#include <algorithm>
#include <map>
#include <set>
#include <vector>

namespace jet4 {
namespace {

// Page numbers in one usage map (inline bitmap or reference bitmap pages),
// mirroring Table::data_pages()'s owned-map walk.
std::set<std::uint32_t> collect_map_pages(const std::function<Page(std::uint32_t)>& read_page,
                                          std::uint32_t map_page, std::uint8_t map_row) {
    std::set<std::uint32_t> out;
    if (map_page == 0) return out;
    Page pg = read_page(map_page);
    auto mres = read_usage_map(pg, map_row, false);
    if (!mres.ok()) return out;
    const UsageMap& m = mres.value();
    if (!m.is_reference) {
        for (std::size_t i = 0; i < m.bitmap.size(); ++i) {
            std::uint8_t b = m.bitmap[i];
            for (int j = 0; j < 8; ++j)
                if ((b >> j) & 1)
                    out.insert(m.start_page + static_cast<std::uint32_t>(i * 8 + j));
        }
    } else {
        for (std::size_t k = 0; k < m.map_pages.size(); ++k) {
            std::uint32_t mp = m.map_pages[k];
            if (mp == 0) continue;
            Page mpg = read_page(mp);
            for (int i = 4; i < 4096; ++i) {
                std::uint8_t b = mpg.data[static_cast<std::size_t>(i)];
                for (int j = 0; j < 8; ++j)
                    if ((b >> j) & 1)
                        out.insert(static_cast<std::uint32_t>(k * 32736 + (i - 4) * 8 + j));
            }
        }
    }
    return out;
}

} // namespace

Result<LvalAuditReport> audit_long_values(const Table& table,
                                          const ScanOptions& options) {
    try {
    LvalAuditReport rep;
    ScanOptions opts = options;
    opts.include_lval_refs = true;
    opts.include_lval_values = true;

    TableCursor cur(table, opts);
    Row row;
    while (true) {
        auto n = cur.next(row);
        if (!n.ok()) return n.status();
        if (!n.value()) break;
    }
    // Live-row decode failures only: deleted rows are decoded diagnostically
    // by the cursor and their partially overwritten content may not decode;
    // that must not fail the audit of the live set (their LVAL refs are
    // discarded by the cursor along with the row).
    rep.decode_errors = cur.report().live_decode_failed;

    for (const auto& info : cur.lval_values()) {
        ++rep.values;
        if (info.kind == 0) ++rep.inline_values;
        else if (info.kind == 1) ++rep.single_page_values;
        else ++rep.chained_values;
    }

    std::map<std::uint16_t, std::set<std::uint32_t>> referenced_by_col;
    std::set<std::uint32_t> referenced_all;
    for (const auto& ref : cur.lval_pages()) {
        referenced_by_col[ref.column_number].insert(ref.page);
        referenced_all.insert(ref.page);
    }
    rep.referenced_pages = referenced_all.size();

    std::set<std::uint32_t> owned_all;
    for (const auto& lr : table.def.lval_refs) {
        const std::set<std::uint32_t> owned =
            collect_map_pages(table.read_page, lr.owned_page, lr.owned_row);
        const std::set<std::uint32_t> free_space =
            collect_map_pages(table.read_page, lr.free_page, lr.free_row);
        const auto& referenced = referenced_by_col[lr.column_number];
        for (std::uint32_t p : referenced)
            if (!owned.count(p)) ++rep.missing_owned;
        for (std::uint32_t p : owned) {
            owned_all.insert(p);
            if (!referenced.count(p)) {
                ++rep.unreferenced_owned;
                if (free_space.count(p)) ++rep.owned_free_pages;
            }
        }
    }
    rep.owned_pages = owned_all.size();
    return rep;

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

} // namespace jet4

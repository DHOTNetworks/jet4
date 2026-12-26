#include "jet4/validator.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/endian.h"
#include "jet4/usage_map.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/index.h"
#include "jet4/file.h"
#include "jet4/lval.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace jet4 {

namespace {

void add_issue(ValidationReport& rep, Severity sev, const std::string& code,
               std::uint32_t page, const std::string& table, const std::string& detail) {
    ValidationIssue is;
    is.severity = sev;
    is.code = code;
    is.page = page;
    is.table = table;
    is.detail = detail;
    rep.issues.push_back(is);
}

void add_issue_at(ValidationReport& rep, Severity sev, const std::string& code,
                  std::uint32_t page, const std::string& table,
                  const std::string& column, std::uint32_t row,
                  const std::string& detail) {
    ValidationIssue is;
    is.severity = sev;
    is.code = code;
    is.page = page;
    is.table = table;
    is.column = column;
    is.row = row;
    is.detail = detail;
    rep.issues.push_back(is);
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

bool known_page_type(std::uint8_t t) {
    return t == 0x00 || t == 0x01 || t == 0x02 || t == 0x03 ||
           t == 0x04 || t == 0x05 || t == 0x09;
}

std::string sev_name(Severity s) {
    switch (s) {
        case Severity::Info: return "Info";
        case Severity::Warning: return "Warning";
        case Severity::Error: return "Error";
        case Severity::Fatal: return "Fatal";
    }
    return "Error";
}

// collect index pages rooted at root
void collect_index_pages(std::uint32_t root, const std::function<Page(std::uint32_t)>& rp,
                         std::set<std::uint32_t>& out, std::set<std::uint32_t>& visited, int depth = 0) {
    if (depth > 128 || visited.count(root)) return;
    visited.insert(root);
    out.insert(root);
    Page pg = rp(root);
    auto info = parse_index_page(pg);
    if (!info.ok()) return;
    if (pg.type() == 0x03) {
        for (std::uint32_t c : info.value().child_pages) if (c) collect_index_pages(c, rp, out, visited, depth + 1);
        if (info.value().child_tail_page) collect_index_pages(info.value().child_tail_page, rp, out, visited, depth + 1);
    }
}

// collect LVAL pages for a table
void collect_lval_pages(const TableDef& td, const std::function<Page(std::uint32_t)>& rp,
                        std::set<std::uint32_t>& out) {
    for (std::uint32_t pno : [&](){
        // data pages via collect_owned not available here; use Table::data_pages by opening
        std::vector<std::uint32_t> v;
        // We'll fill outside
        return v;
    }()) {}
    // Instead handle via Table object externally
}

} // anon

ValidationReport Validator::validate(const std::string& path, Check level) {
    try {
    auto data = File::read_all(path);
    if (!data.ok()) {
        ValidationReport rep; rep.level = level;
        add_issue(rep, Severity::Fatal, "IoError", 0, "", data.status().message());
        return rep;
    }
    const Bytes& buf = data.value();
    if (buf.size() % PAGE_SIZE != 0) {
        ValidationReport rep; rep.level = level;
        add_issue(rep, Severity::Fatal, "TruncatedPage", 0, "", "file size not page-aligned");
        return rep;
    }
    std::size_t pc = buf.size() / PAGE_SIZE;
    auto rp = [&buf](std::uint32_t n) {
        Page p; p.number = n;
        if ((std::size_t)n * PAGE_SIZE + PAGE_SIZE > buf.size()) { p.data.fill(0); return p; }
        std::memcpy(p.data.data(), buf.data() + (std::size_t)n * PAGE_SIZE, PAGE_SIZE);
        return p;
    };
    return validate(rp, pc, level);

    } catch (const std::exception& e) {
        ValidationReport rep;
        rep.level = level;
        add_issue(rep, Severity::Fatal, "InternalError", 0, "", e.what());
        return rep;
    } catch (...) {
        ValidationReport rep;
        rep.level = level;
        add_issue(rep, Severity::Fatal, "InternalError", 0, "", "unknown exception");
        return rep;
    }
}

ValidationReport Validator::validate(const std::function<Page(std::uint32_t)>& rp,
                                    std::size_t page_count, Check level) {
    ValidationReport rep;
    rep.level = level;
    try {
    bool run_header = (level == Check::Header || level == Check::Structure || level == Check::Rows ||
                       level == Check::Indexes || level == Check::LongValues || level == Check::Cross || level == Check::Full ||
                       level == Check::Strict);
    bool run_structure = (level == Check::Structure || level == Check::Rows || level == Check::Indexes ||
                          level == Check::LongValues || level == Check::Cross || level == Check::Full ||
                          level == Check::Strict);
    bool run_rows = (level == Check::Rows || level == Check::LongValues || level == Check::Cross || level == Check::Full ||
                          level == Check::Strict);
    bool run_indexes = (level == Check::Indexes || level == Check::Cross || level == Check::Full || level == Check::Strict);
    bool run_longvalues = (level == Check::LongValues || level == Check::Full || level == Check::Strict);
    bool run_cross = (level == Check::Cross || level == Check::Full || level == Check::Strict);

    // Header
    if (run_header) {
        if (page_count < 24) {
            add_issue(rep, Severity::Fatal, "TruncatedPage", 0, "", "file smaller than 24 pages");
            return rep;
        }
        Page p0 = rp(0);
        DbHeader h = read_header(p0.data.data());
        if (std::strncmp(h.signature, "Standard Jet DB", 15) != 0) {
            add_issue(rep, Severity::Fatal, "NotAJetDatabase", 0, "", "bad signature");
            return rep;
        }
        if (h.version != 1) {
            add_issue(rep, Severity::Fatal, "UnsupportedVersion", 0, "", "version != 1");
            return rep;
        }
        if (h.encoding_key != 0) {
            add_issue(rep, Severity::Fatal, "EncryptedDatabase", 0, "", "encoding_key != 0");
            return rep;
        }
        if (h.sort_order != 0x00000409) {
            add_issue(rep, Severity::Warning, "UnsupportedSortOrder", 0, "", "sort_order not General Legacy");
        }
        if (h.reserved_124 != 0) {
            // Offset 124 must be zero (page count comes from the file size).
            // Jet/DAO refuses to open such files at all (error 3033), while
            // tolerant readers accept them - found via Bahi-Khata exports.
            add_issue(rep, Severity::Error, "HeaderReservedNonZero", 0, "",
                      "header reserved field at offset 124 is nonzero (Jet/DAO rejects the database)");
        }
    }

    if (rep.issues.size() && rep.issues.back().severity == Severity::Fatal) return rep;

    // Global map
    Page p1 = rp(1);
    auto gm = read_usage_map(p1, 0, true);
    // Segment pages of any reference map must themselves be marked used
    // in the global map.  Writers that forget this produce files Jet/DAO
    // rejects on open ("connection cannot be used") while tolerant
    // readers (Jackcess) accept them - found via Bahi-Khata export tests.
    auto check_map_segments = [&](const UsageMap& m, const std::string& tbl) {
        if (!m.is_reference || !gm.ok()) return;
        for (std::uint32_t seg : m.map_pages) {
            if (seg != 0 && gm.value().is_free(seg, rp)) {
                add_issue(rep, Severity::Error, "MapSegmentMarkedFree", seg, tbl,
                          "usage-map segment page marked free in global map");
            }
        }
    };
    if (!gm.ok()) {
        add_issue(rep, Severity::Error, "CorruptUsageMap", 1, "", gm.status().message());
        // can't continue cross checks reliably
    }
    // Page 1 row 1 preserved (ignore)

    auto is_used = [&](std::uint32_t n) -> bool {
        if (!gm.ok()) return true;
        return !gm.value().is_free(n, rp);
    };

    // Structure checks
    if (run_structure) {
        // page type checks for used pages
        for (std::uint32_t n = 0; n < (std::uint32_t)page_count; ++n) {
            if (n == 0) continue;
            if (!is_used(n)) continue;
            Page pg = rp(n);
            std::uint8_t t = pg.type();
            if (t == 0x00) {
                add_issue(rep, Severity::Warning, "UsedPageMarkedFree", n, "", "used page type 0x00");
                continue;
            }
            if (!known_page_type(t)) {
                add_issue(rep, Severity::Error, "UnknownPageType", n, "", "unknown type");
                continue;
            }
            if (t == 0x01) {
                if (pg.num_rows() > 255) add_issue(rep, Severity::Error, "BadPageHeader", n, "", "num_rows > 255");
            } else if (t == 0x02) {
                // TDEF parse checked per table
            } else if (t == 0x03 || t == 0x04) {
                auto ip = parse_index_page(pg);
                if (!ip.ok()) add_issue(rep, Severity::Error, "BadIndexPage", n, "", ip.status().message());
            } else if (t == 0x05) {
                // ok
            }
        }

        // Catalog + TDEF parse
        auto cat = Table::open(2, rp);
        if (!cat.ok()) {
            add_issue(rep, Severity::Error, "CorruptFile", 2, "MSysObjects", cat.status().message());
        } else {
            auto rows = cat.value().scan_rows();
            if (!rows.ok()) add_issue(rep, Severity::Error, "CorruptFile", 2, "MSysObjects", rows.status().message());
            else {
                for (const auto& r : rows.value()) {
                    int type = 0, id = 0;
                    if (r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) id = std::get<std::int32_t>(r.values[0]);
                    if (r.values.size() > 3 && std::holds_alternative<std::int16_t>(r.values[3])) type = std::get<std::int16_t>(r.values[3]);
                    if (type != 1) continue;
                    std::string name;
                    if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) name = std::get<std::string>(r.values[2]);
                    if (name.rfind("MSys", 0) == 0) continue;
                    auto t = Table::open((std::uint32_t)id, rp);
                    if (!t.ok()) {
                        add_issue(rep, Severity::Error, "TdefParseFailed", id, name, t.status().message());
                        continue;
                    }
                    const auto& td = t.value().def;
                    // table owned/free
                    {
                        Page pg = rp(td.owned_page);
                        auto m = read_usage_map(pg, td.owned_row, false);
                        if (!m.ok()) add_issue(rep, Severity::Error, "CorruptUsageMap", td.owned_page, name, m.status().message());
                        else check_map_segments(m.value(), name);
                    }
                    {
                        Page pg = rp(td.free_page);
                        auto m = read_usage_map(pg, td.free_row, false);
                        if (!m.ok()) add_issue(rep, Severity::Error, "CorruptUsageMap", td.free_page, name, m.status().message());
                        else check_map_segments(m.value(), name);
                    }
                    for (const auto& idx : td.indexes) {
                        Page pg = rp(idx.owned_page);
                        auto m = read_usage_map(pg, idx.owned_row, false);
                        if (!m.ok()) add_issue(rep, Severity::Error, "CorruptUsageMap", idx.owned_page, name, m.status().message());
                        else check_map_segments(m.value(), name);
                    }
                    for (const auto& lr : td.lval_refs) {
                        Page pg = rp(lr.owned_page);
                        auto m = read_usage_map(pg, lr.owned_row, false);
                        if (!m.ok()) add_issue(rep, Severity::Error, "CorruptUsageMap", lr.owned_page, name, m.status().message());
                        else check_map_segments(m.value(), name);
                        Page pg2 = rp(lr.free_page);
                        auto m2 = read_usage_map(pg2, lr.free_row, false);
                        if (!m2.ok()) add_issue(rep, Severity::Error, "CorruptUsageMap", lr.free_page, name, m2.status().message());
                        else check_map_segments(m2.value(), name);
                    }
                }
            }
        }
    }

    // Rows
    if (run_rows) {
        auto cat = Table::open(2, rp);
        if (cat.ok()) {
            auto rows = cat.value().scan_rows();
            if (rows.ok()) {
                // Every table object must carry MSysACEs rows: Jet/DAO
                // denies all access to tables without them (error 3112)
                // while tolerant readers happily list the table.  Found
                // via Bahi-Khata fresh exports (DDL-created Temp* tables).
                std::set<std::int32_t> ace_object_ids;
                bool ace_check_available = false;
                {
                    std::uint32_t aces_id = 0;
                    for (const auto& r : rows.value()) {
                        if (r.values.size() <= 3) continue;
                        if (!std::holds_alternative<std::string>(r.values[2]) ||
                            !std::holds_alternative<std::int16_t>(r.values[3]) ||
                            std::get<std::int16_t>(r.values[3]) != 1) continue;
                        const std::string& nm = std::get<std::string>(r.values[2]);
                        if (nm == "MSysACEs" && std::holds_alternative<std::int32_t>(r.values[0])) {
                            aces_id = static_cast<std::uint32_t>(std::get<std::int32_t>(r.values[0]));
                            break;
                        }
                    }
                    if (aces_id != 0) {
                        auto at = Table::open(aces_id, rp);
                        if (at.ok()) {
                            int oid_col = -1;
                            for (const auto& c : at.value().def.columns)
                                if (c.name == "ObjectId") oid_col = c.column_number;
                            auto arows = (oid_col >= 0) ? at.value().scan_rows()
                                                        : Result<std::vector<Row>>(Status(ErrorCode::CorruptFile, "no ObjectId column"));
                            if (arows.ok()) {
                                ace_check_available = true;
                                for (const auto& r : arows.value()) {
                                    if (static_cast<std::size_t>(oid_col) < r.values.size() &&
                                        std::holds_alternative<std::int32_t>(r.values[static_cast<std::size_t>(oid_col)]))
                                        ace_object_ids.insert(std::get<std::int32_t>(r.values[static_cast<std::size_t>(oid_col)]));
                                }
                            }
                        }
                    }
                }
                for (const auto& r : rows.value()) {
                    int type = 0, id = 0;
                    if (r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) id = std::get<std::int32_t>(r.values[0]);
                    if (r.values.size() > 3 && std::holds_alternative<std::int16_t>(r.values[3])) type = std::get<std::int16_t>(r.values[3]);
                    if (type != 1) continue;
                    std::string name;
                    if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) name = std::get<std::string>(r.values[2]);
                    if (ace_check_available && !ace_object_ids.count(id)) {
                        add_issue(rep, Severity::Error, "MissingAccessControlEntry",
                                  static_cast<std::uint32_t>(id), name,
                                  "table has no MSysACEs rows (Jet/DAO denies access, error 3112)");
                    }
                    auto t = Table::open((std::uint32_t)id, rp);
                    if (!t.ok()) continue;
                    // decode every slot to detect failures
                    std::uint32_t fail_count = 0;
                    for (std::uint32_t pno : t.value().data_pages()) {
                        Page pg = rp(pno);
                        if (pg.type() != 0x01 || pg.tdef_page() != (std::uint32_t)id) continue;
                        for (std::uint16_t i = 0; i < pg.num_rows() && i < (PAGE_SIZE - 14) / 2; ++i) {
                            std::uint16_t sl = pg.slot_raw(i);
                            if (sl == 0 || (sl & 0x8000)) continue;
                            auto dr = RowCodec::decode(t.value().def, pg, i, rp);
                            if (!dr.ok()) {
                                ++fail_count;
                                if (fail_count < 10) add_issue_at(rep, Severity::Error, "RowDecodeFailed", pno, name, dr.status().context().column, i, dr.status().message());
                            }
                        }
                    }
                    std::vector<Row> scanned_rows;
                    bool scanned_ok = false;
                    if (level == Check::Strict) {
                        ScanOptions sopts;
                        sopts.salvage_stale_maps = false;
                        auto sr = t.value().scan(sopts);
                        if (sr.ok()) { scanned_rows = std::move(sr.value()); scanned_ok = true; }
                    } else {
                        auto sr = t.value().scan_rows();
                        if (sr.ok()) { scanned_rows = std::move(sr.value()); scanned_ok = true; }
                    }
                    if (scanned_ok) {
                        if (scanned_rows.size() != t.value().def.row_count) {
                            add_issue(rep, Severity::Warning, "RowCountDrift", (std::uint32_t)id, name, "live rows != TDEF row_count");
                        }
                    }
                }
            }
        }
    }

    // Indexes
    if (run_indexes) {
        auto cat = Table::open(2, rp);
        if (cat.ok()) {
            auto rows = cat.value().scan_rows();
            if (rows.ok()) {
                for (const auto& r : rows.value()) {
                    int type = 0, id = 0;
                    if (r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) id = std::get<std::int32_t>(r.values[0]);
                    if (r.values.size() > 3 && std::holds_alternative<std::int16_t>(r.values[3])) type = std::get<std::int16_t>(r.values[3]);
                    if (type != 1) continue;
                    std::string name;
                    if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) name = std::get<std::string>(r.values[2]);
                    auto t = Table::open((std::uint32_t)id, rp);
                    if (!t.ok()) continue;
                    // live row set
                    std::set<std::pair<std::uint32_t, std::uint8_t>> live;
                    for (std::uint32_t pno : t.value().data_pages()) {
                        Page pg = rp(pno);
                        if (pg.type() != 0x01 || pg.tdef_page() != (std::uint32_t)id) continue;
                        for (std::uint16_t i = 0; i < pg.num_rows() && i < (PAGE_SIZE - 14) / 2; ++i) {
                            std::uint16_t sl = pg.slot_raw(i);
                            if (sl == 0 || (sl & 0x8000)) continue;
                            live.insert({pno, i});
                        }
                    }
                    for (const auto& idx : t.value().def.indexes) {
                        auto c = count_index_entries(idx.root_page, rp, (std::uint32_t)id);
                        if (!c.ok()) {
                            add_issue(rep, Severity::Error, "IndexParseFailed", idx.root_page, name, c.status().message());
                            continue;
                        }
                        auto rr = collect_index_leaf_rowids(idx.root_page, rp, (std::uint32_t)id);
                        if (!rr.ok()) {
                            add_issue(rep, Severity::Error, "IndexParseFailed", idx.root_page, name, rr.status().message());
                            continue;
                        }
                        for (auto& pr : rr.value()) {
                            if (!live.count(pr)) {
                                add_issue(rep, Severity::Error, "IndexEntryToDeletedRow", pr.first, name, "leaf entry points to non-live row");
                            }
                        }
                        // Structural audit: strictly sorted (key,rowid),
                        // entry count vs live rows, stored unique count vs
                        // distinct walked keys, no duplicate keys in a
                        // unique index.  (Key recomputation from row values
                        // is audit_index()'s job; the commit-path validator
                        // stays structural to bound its cost.)
                        auto ents = collect_index_entries(idx.root_page, rp, (std::uint32_t)id);
                        if (ents.ok()) {
                            const auto& ev = ents.value();
                            bool order_reported = false;
                            std::set<std::vector<std::uint8_t>> distinct;
                            bool dup_reported = false;
                            for (std::size_t ei = 0; ei < ev.size(); ++ei) {
                                distinct.insert(ev[ei].key);
                                if (ei > 0) {
                                    const auto& a = ev[ei - 1];
                                    const auto& b = ev[ei];
                                    const bool ordered =
                                        (a.key < b.key) ||
                                        (a.key == b.key &&
                                         (a.data_page < b.data_page ||
                                          (a.data_page == b.data_page && a.data_row < b.data_row)));
                                    if (!ordered && !order_reported) {
                                        add_issue(rep, Severity::Error, "IndexOrder", idx.root_page, name, "index entries not strictly sorted by (key,rowid)");
                                        order_reported = true;
                                    }
                                    // An all-null entry encodes to one flag
                                    // byte per column; longer equal keys in a
                                    // unique index are duplicates.
                                    if (idx.unique && !dup_reported && a.key == b.key &&
                                        b.key.size() > idx.column_numbers.size()) {
                                        add_issue(rep, Severity::Error, "IndexDuplicateKey", idx.root_page, name, "duplicate key in unique index");
                                        dup_reported = true;
                                    }
                                }
                            }
                            if (!idx.ignore_nulls && ev.size() != live.size()) {
                                add_issue(rep, Severity::Error, "IndexEntryCountMismatch", idx.root_page, name, "walked entries != live rows");
                            }
                            if (static_cast<std::uint32_t>(distinct.size()) != idx.unique_entry_count) {
                                // Access leaves this counter stale after
                                // updates/deletes (both directions observed in
                                // Data.002); it is advisory, not integrity.
                                add_issue(rep, Severity::Warning, "IndexUniqueCountDrift", idx.root_page, name, "stored unique_entry_count != distinct walked keys");
                            }
                        }
                    }
                }
            }
        }
    }

    // Long values: referenced LVAL pages must be owned by their column.
    // (Decode failures themselves are reported by the Rows section.)
    if (run_longvalues) {
        auto cat = Table::open(2, rp);
        if (cat.ok()) {
            auto rows = cat.value().scan_rows();
            if (rows.ok()) {
                for (const auto& r : rows.value()) {
                    int type = 0, id = 0;
                    if (r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) id = std::get<std::int32_t>(r.values[0]);
                    if (r.values.size() > 3 && std::holds_alternative<std::int16_t>(r.values[3])) type = std::get<std::int16_t>(r.values[3]);
                    if (type != 1) continue;
                    std::string name;
                    if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) name = std::get<std::string>(r.values[2]);
                    auto t = Table::open(static_cast<std::uint32_t>(id), rp);
                    if (!t.ok() || t.value().def.lval_refs.empty()) continue;
                    ScanOptions opts;
                    opts.salvage_stale_maps = false;
                    auto audit = audit_long_values(t.value(), opts);
                    if (!audit.ok()) {
                        add_issue(rep, Severity::Error, "LvalAuditFailed", static_cast<std::uint32_t>(id), name, audit.status().message());
                        continue;
                    }
                    const auto& a = audit.value();
                    if (a.missing_owned > 0) {
                        add_issue(rep, Severity::Error, "LvalPageNotOwned", static_cast<std::uint32_t>(id), name,
                                  std::to_string(a.missing_owned) + " referenced LVAL page(s) absent from column owned maps");
                    }
                    if (a.unreferenced_owned > 0) {
                        add_issue(rep, Severity::Warning, "LvalUnreferencedOwnedPage", static_cast<std::uint32_t>(id), name,
                                  std::to_string(a.unreferenced_owned) + " owned LVAL page(s) not referenced by live rows");
                    }
                }
            }
        }
    }

    // Cross checks
    if (run_cross) {
        // ownership map
        std::map<std::uint32_t, std::string> owner;
        auto mark_owner = [&](std::uint32_t page, const std::string& o) {

            if (owner.count(page)) {
                add_issue(rep, Severity::Error, "DoubleOwnedPage", page, "", "owned by " + owner[page] + " and " + o);
            } else {
                owner[page] = o;
            }
        };
        // page 0 header, page 1 global map
        owner[0] = "header";
        owner[1] = "global-map";
        // map pages from global reference map
        if (gm.ok() && gm.value().is_reference) {
            for (std::uint32_t mp : gm.value().map_pages) if (mp) mark_owner(mp, "global-map-page");
            check_map_segments(gm.value(), "");
        }
        auto cat = Table::open(2, rp);
        if (cat.ok()) {
            auto rows = cat.value().scan_rows();
            if (rows.ok()) {
                for (const auto& r : rows.value()) {
                    int type = 0, id = 0;
                    if (r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0])) id = std::get<std::int32_t>(r.values[0]);
                    if (r.values.size() > 3 && std::holds_alternative<std::int16_t>(r.values[3])) type = std::get<std::int16_t>(r.values[3]);
                    if (type != 1) continue;
                    std::string name;
                    if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) name = std::get<std::string>(r.values[2]);
                    auto t = Table::open((std::uint32_t)id, rp);
                    if (!t.ok()) continue;
                    std::string on = name;
                    for (std::uint32_t pno : t.value().data_pages()) mark_owner(pno, "table:" + on);
                    for (const auto& idx : t.value().def.indexes) {
                        std::set<std::uint32_t> visited, pages;
                        collect_index_pages(idx.root_page, rp, pages, visited);
                        for (std::uint32_t pno : pages) mark_owner(pno, "index:" + on + "." + idx.name);
                    }
                    // LVAL pages
                    std::set<std::uint32_t> tableLvalPages;
                    // collect via Table::data_pages and raw rows
                    for (std::uint32_t pno : t.value().data_pages()) {
                        Page pg = rp(pno);
                        if (pg.type() != 0x01 || pg.tdef_page() != (std::uint32_t)id) continue;
                        for (std::uint16_t i = 0; i < pg.num_rows() && i < (PAGE_SIZE - 14) / 2; ++i) {
                            std::uint16_t sl = pg.slot_raw(i);
                            if (sl == 0 || (sl & 0x8000)) continue;
                            std::uint16_t start = sl & 0x1FFF;
                            std::uint16_t end = (i == 0) ? 4096 : (pg.slot_raw(i-1) & 0x1FFF);
                            if (start >= end || end > 4096) continue;
                            const std::uint8_t* body = pg.data.data() + start;
                            std::size_t body_len = end - start;
                            std::uint16_t column_count = read_u16_le(body);
                            if (column_count > t.value().def.max_columns) continue;
                            std::size_t mask_size = (column_count + 7) / 8;
                            if (body_len < 2 + mask_size) continue;
                            const std::uint8_t* mask = body + body_len - mask_size;
                            // variable offsets
                            std::vector<std::uint16_t> offsets;
                            std::uint16_t eod = 0;
                            std::uint16_t actual_num_var = 0;
                            if (t.value().def.num_variable_columns > 0 && body_len >= 2 + mask_size + 4) {
                                actual_num_var = read_u16_le(body + body_len - mask_size - 2);
                                if (actual_num_var > t.value().def.num_variable_columns) actual_num_var = t.value().def.num_variable_columns;
                                std::size_t off_pos = body_len - mask_size - 2 - (actual_num_var + 1) * 2;
                                if (off_pos + 2 <= body_len) eod = read_u16_le(body + off_pos);
                                offsets.resize(actual_num_var + 1);
                                offsets[actual_num_var] = eod;
                                for (int vi = 0; vi < actual_num_var; ++vi) {
                                    std::size_t idxp = body_len - mask_size - 4 - 2 * vi;
                                    if (idxp + 2 <= body_len) offsets[vi] = read_u16_le(body + idxp);
                                }
                            }
                            auto is_null_col = [&](int colnum) -> bool {
                                if (colnum >= (int)column_count) return true;
                                int byte = colnum / 8;
                                int bit = colnum % 8;
                                if (byte >= (int)mask_size) return true;
                                return !((mask[byte] >> bit) & 1);
                            };
                            for (const auto& col : t.value().def.columns) {
                                if (col.type != 0x0C && col.type != 0x0B) continue;
                                if (is_null_col(col.column_number)) continue;
                                if (col.variable_table_index >= (std::uint16_t)offsets.size()) continue;
                                std::uint16_t s = offsets[col.variable_table_index];
                                std::uint16_t e = offsets[col.variable_table_index + 1];
                                if (s > e || e > body_len) continue;
                                if (e - s < 12) continue;
                                const std::uint8_t* defp = body + s;
                                std::uint32_t lwf = read_u32_le(defp);
                                std::uint8_t type = (lwf >> 24) & 0xC0;
                                std::uint32_t first_row = defp[4];
                                std::uint32_t first_page = read_u24_le(defp + 5);
                                std::uint32_t length = lwf & 0x3FFFFFFF;
                                if (type == 0x80) continue; // inline
                                if (first_page == 0) continue;
                                if (type == 0x40) {
                                    tableLvalPages.insert(first_page);
                                    continue;
                                }
                                // collect chain
                                std::set<std::pair<std::uint32_t,std::uint8_t>> seen;
                                std::uint32_t cur_page = first_page;
                                std::uint8_t cur_row = (std::uint8_t)first_row;
                                while (cur_page != 0) {
                                    if (!seen.insert({cur_page, cur_row}).second) break;

                                    tableLvalPages.insert(cur_page);
                                    Page pg2 = rp(cur_page);
                                    if (pg2.type() != 0x01) break;
                                    if (cur_row >= pg2.num_rows()) break;
                                    std::uint16_t st2 = pg2.slot_offset(cur_row);
                                    std::uint16_t en2 = (cur_row == 0) ? 4096 : pg2.slot_offset(cur_row - 1);
                                    if (en2 <= st2 || en2 > 4096) break;
                                    std::vector<std::uint8_t> body2(pg2.data.begin() + st2, pg2.data.begin() + en2);
                                    if (body2.size() < 4) break;
                                    std::uint8_t nr = body2[0];
                                    std::uint32_t np = read_u24_le(body2.data() + 1);
                                    if (np == 0) break;
                                    cur_row = nr;
                                    cur_page = np;
                                }
                            }
                        }
                    }
                    {
                        std::set<std::uint32_t> seen;
                        std::uint32_t cur = (std::uint32_t)id;
                        while (cur != 0 && !seen.count(cur)) {
                            seen.insert(cur);
                            mark_owner(cur, "tdef:" + on);
                            Page pg = rp(cur);
                            if (pg.type() != 0x02) break;
                            cur = read_u32_le(pg.data.data() + 4);
                        }
                    }
                    const auto& td = t.value().def;

                    for (std::uint32_t lp : tableLvalPages) mark_owner(lp, "lval:" + on);
                    // The data pages that hold the usage-map declaration rows
                    // themselves are in use; attribute them to this table so
                    // they are not reported as unowned.
                    auto mark_map_decl = [&](std::uint32_t mp) {
                        if (mp >= 2 && !owner.count(mp)) mark_owner(mp, "map-decl:" + on);
                    };
                    mark_map_decl(td.owned_page);
                    mark_map_decl(td.free_page);
                    for (const auto& idx : td.indexes) mark_map_decl(idx.owned_page);
                    for (const auto& lr : td.lval_refs) {
                        mark_map_decl(lr.owned_page);
                        mark_map_decl(lr.free_page);
                    }
                    // table maps
                    {
                        Page pg = rp(td.owned_page);
                        auto m = read_usage_map(pg, td.owned_row, false);
                        if (m.ok() && m.value().is_reference) for (std::uint32_t mp : m.value().map_pages) if (mp) {  mark_owner(mp, "map-page"); }
                    }
                    {
                        Page pg = rp(td.free_page);
                        auto m = read_usage_map(pg, td.free_row, false);
                        if (m.ok() && m.value().is_reference) for (std::uint32_t mp : m.value().map_pages) if (mp) {  mark_owner(mp, "map-page"); }
                    }
                    for (const auto& lr : td.lval_refs) {
                        {
                            Page pg = rp(lr.owned_page);
                            auto m = read_usage_map(pg, lr.owned_row, false);
                            if (m.ok() && m.value().is_reference) for (std::uint32_t mp : m.value().map_pages) if (mp) mark_owner(mp, "map-page");
                        }
                        {
                            Page pg = rp(lr.free_page);
                            auto m = read_usage_map(pg, lr.free_row, false);
                            if (m.ok() && m.value().is_reference) for (std::uint32_t mp : m.value().map_pages) if (mp) mark_owner(mp, "map-page");
                        }
                    }
                }
            }
        }

        // Leaks: used pages not owned (except page0/1, map pages already marked)
        for (std::uint32_t n = 2; n < (std::uint32_t)page_count; ++n) {
            if (!is_used(n)) continue;
            if (owner.count(n)) continue;
            Page pg = rp(n);
            std::uint8_t t = pg.type();
            if (t == 0x09) {
                add_issue(rep, Severity::Warning, "LeakedPage", n, "", "dead page used but unowned");
            } else if (t == 0x01 || t == 0x02 || t == 0x03 || t == 0x04) {
                add_issue(rep, Severity::Warning, "UnownedUsedPage", n, "", "used page not in ownership map type=" + std::to_string((int)pg.type()) + " tdef=" + std::to_string(pg.tdef_page()));
            }
        }
        // Free pages are not validated
    }

    } catch (const std::exception& e) {
        add_issue(rep, Severity::Fatal, "InternalError", 0, "", e.what());
        return rep;
    } catch (...) {
        add_issue(rep, Severity::Fatal, "InternalError", 0, "", "unknown exception");
        return rep;
    }

    if (level == Check::Strict) {
        // Promote advisory findings to errors: under Strict a file that
        // only reads correctly by salvaging/guessing, or that carries
        // ownership/count drift, is a failed validation rather than a
        // quietly salvaged one.
        static const std::set<std::string> promote = {
            "RowCountDrift", "LeakedPage", "UnownedUsedPage",
            "IndexUniqueCountDrift", "LvalUnreferencedOwnedPage",
            "UsedPageMarkedFree",
            "UnsupportedSortOrder",
        };
        for (auto& issue : rep.issues) {
            if (issue.severity == Severity::Warning && promote.count(issue.code))
                issue.severity = Severity::Error;
        }
    }

    return rep;
}

const char* check_level_name(Check level) {
    switch (level) {
        case Check::Header: return "Header";
        case Check::Structure: return "Structure";
        case Check::Rows: return "Rows";
        case Check::Indexes: return "Indexes";
        case Check::LongValues: return "LongValues";
        case Check::Cross: return "Cross";
        case Check::Full: return "Full";
        case Check::Strict: return "Strict";
    }
    return "Full";
}

const char* severity_name(Severity severity) {
    switch (severity) {
        case Severity::Info: return "Info";
        case Severity::Warning: return "Warning";
        case Severity::Error: return "Error";
        case Severity::Fatal: return "Fatal";
    }
    return "Error";
}

std::string ValidationReport::to_json() const {
    std::string out = "{\"level\":\"";
    out += check_level_name(level);
    out += "\",\"ok\":";
    out += ok() ? "true" : "false";
    out += ",\"issues\":[";
    bool first = true;
    for (const auto& issue : issues) {
        if (!first) out += ",";
        first = false;
        out += "{\"severity\":\"";
        out += severity_name(issue.severity);
        out += "\",\"code\":\"" + json_escape(issue.code) + "\"";
        out += ",\"table\":\"" + json_escape(issue.table) + "\"";
        out += ",\"column\":\"" + json_escape(issue.column) + "\"";
        out += ",\"page\":" + std::to_string(issue.page);
        out += ",\"row\":" + std::to_string(issue.row);
        out += ",\"detail\":\"" + json_escape(issue.detail) + "\"}";
    }
    out += "]}";
    return out;
}

bool ValidationReport::ok() const {
    for (const auto& is : issues) {
        if (is.severity == Severity::Error || is.severity == Severity::Fatal) return false;
    }
    return true;
}

} // namespace jet4
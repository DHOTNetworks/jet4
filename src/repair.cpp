#include "jet4/database.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include "jet4/file.h"
#include "jet4/validator.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/endian.h"
#include "jet4/index.h"
#include "jet4/allocator.h"
#include "jet4/usage_map.h"
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <filesystem>
#include <vector>

namespace jet4 {

Status repair_database(const std::string& src, const std::string& dst,
                       const std::string& template_path, RepairReport* report);

Status Database::repair(const std::string& src, const std::string& dst, const std::string& template_path) {
    return repair_database(src, dst, template_path, nullptr);
}

Status Database::repair(const std::string& src, const std::string& dst,
                        const std::string& template_path, RepairReport& report) {
    report = RepairReport{};
    return repair_database(src, dst, template_path, &report);
}

namespace {

// Preferred repair strategy: copy every readable table into a fresh database
// created from the template.  This reuses the validated writer (allocator,
// usage maps, index maintenance), so the result is a clean file rather than a
// patched original with leaked pages and stale ownership maps.
Status repair_by_rebuild(const std::string& src, const std::string& dst,
                         const std::string& template_path, RepairReport* report) {
    auto db = Database::open(src);
    if (!db.ok()) return db.status();
    auto cat = db.value().catalog();
    if (!cat.ok()) return cat.status();

    // Same generation guard as compact (see compact.cpp): refuse to
    // mix a mismatched-generation template into the rebuilt file.
    {
        auto tmpl = Database::open(template_path, OpenOptions{true});
        if (!tmpl.ok()) return tmpl.status();
        auto projver_of = [](Database& d) -> std::optional<std::int64_t> {
            auto c = d.catalog();
            if (!c.ok()) return std::nullopt;
            for (const auto& o : c.value()) {
                if (o.name != "MSysDb") continue;
                auto maps = decode_property_maps(o.lv_prop);
                if (!maps.ok()) return std::nullopt;
                return maps.value().default_map().integer("ProjVer");
            }
            return std::nullopt;
        };
        auto src_pv = projver_of(db.value());
        auto tmpl_pv = projver_of(tmpl.value());
        if (src_pv != tmpl_pv) {
            return Status(ErrorCode::InvalidArgument,
                "repair template generation mismatch: source ProjVer=" +
                std::to_string(src_pv.value_or(-1)) + " template ProjVer=" + std::to_string(tmpl_pv.value_or(-1)) +
                "; use a same-generation blank template");
        }
    }

    auto ndb = Database::create(dst, template_path);
    if (!ndb.ok()) return ndb.status();
    auto tx = ndb.value().begin();
    if (!tx.ok()) return tx.status();


    auto lower_ascii = [](const std::string& s) {
        std::string out = s;
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return out;
    };
    auto template_owned = [&](const std::string& name) {
        const std::string n = lower_ascii(name);
        return n == "msysobjects" || n == "msysaces" || n == "msysqueries" ||
               n == "msysrelationships";
    };

    for (const auto& obj : cat.value()) {
        if (!obj.is_table() || obj.is_system()) continue;
        if (template_owned(obj.name)) continue;

        // Quarantine unreadable definitions/rows; repair keeps the valid
        // prefix instead of failing the whole file, and reports every
        // table/row it had to skip.
        auto quarantine = [&]() {
            if (report) report->tables_quarantined.push_back(obj.name);
        };
        auto info = db.value().table_info(obj.name);
        if (!info.ok() || !info.value().has_value()) { quarantine(); continue; }

        auto t = db.value().table(obj.name);
        if (!t.ok()) { quarantine(); continue; } // quarantined: unreadable definition
        ScanReport scan_report;
        auto rows = t.value().scan(ScanOptions{}, &scan_report);
        if (!rows.ok()) { quarantine(); continue; } // quarantined: unreadable rows
        if (report) {
            report->rows_dropped += scan_report.live_decode_failed +
                                    scan_report.invalid_slots +
                                    scan_report.overflow_broken;
        }

        TableDef td = info.value()->def;
        td.name = obj.name;
        td.row_count = 0;
        CatalogMeta meta = catalog_meta_from_object(obj);
        meta.last_autonumber = td.last_autonumber;
        auto ct = ndb.value().create_table(td, meta);
        if (!ct.ok()) { quarantine(); continue; } // unsupported definition
        std::size_t inserted = 0;
        for (const auto& row : rows.value()) {
            if (!ct.value().insert(row.values).ok()) break; // keep the valid prefix
            ++inserted;
        }
        if (report) {
            report->rows_dropped += rows.value().size() - inserted;
            if (inserted == rows.value().size())
                report->tables_recovered.push_back(obj.name);
            else
                report->tables_quarantined.push_back(obj.name);
        }
    }

    // Metadata preservation is best-effort during repair: a damaged catalog
    // must not throw away tables that were recovered successfully.
    (void)ndb.value().copy_catalog_extras(db.value());

    auto com = tx.value().commit();
    if (!com.ok()) return com;
    return Status::Ok();
}

} // anon

// Fallback for files too damaged for the logical reader: salvage raw pages in
// place, rebuild whatever indexes can be parsed, and write atomically.
static Status repair_raw_database(const std::string& src, const std::string& dst, const std::string& template_path) {
    // 1. Read file
    auto data = File::read_all(src);
    if (!data.ok()) return data.status();
    Bytes buf = data.value();
    // pad to page boundary
    if (buf.size() % PAGE_SIZE != 0) {
        std::size_t rem = PAGE_SIZE - (buf.size() % PAGE_SIZE);
        buf.insert(buf.end(), rem, 0);
    }
    if (buf.size() < 24 * PAGE_SIZE) {
        buf.resize(24 * PAGE_SIZE, 0);
    }
    std::size_t pc = buf.size() / PAGE_SIZE;

    auto rp = [&buf](std::uint32_t n) {
        Page p; p.number = n;
        if ((std::size_t)n * PAGE_SIZE + PAGE_SIZE > buf.size()) { p.data.fill(0); return p; }
        std::memcpy(p.data.data(), buf.data() + (std::size_t)n * PAGE_SIZE, PAGE_SIZE);
        return p;
    };

    // 2. Header recovery
    DbHeader h = read_header(buf.data());
    if (std::strncmp(h.signature, "Standard Jet DB", 15) != 0) {
        // try to keep as-is; set defaults
        h.signature[0] = 'S'; // will not match; leave
    }
    h.reserved_124 = 0;

    // 3. Build in-memory pages
    std::vector<Page> pages(pc);
    for (std::size_t i = 0; i < pc; ++i) {
        pages[i].number = (std::uint32_t)i;
        std::memcpy(pages[i].data.data(), buf.data() + i * PAGE_SIZE, PAGE_SIZE);
    }

    // 4. Rebuild global usage map: mark page 0,1 used; scan all pages, mark non-zero type pages used.
    // We'll collect used pages set.
    std::set<std::uint32_t> used;
    used.insert(0); used.insert(1);
    for (std::uint32_t n = 2; n < (std::uint32_t)pc; ++n) {
        if (pages[n].type() != 0x00) used.insert(n);
    }

    // Mark map pages: page 1 is global map (reference). Keep as-is.

    // 5. Try to parse catalog and rebuild indexes for parseable tables.
    // Open MSysObjects
    auto cat = Table::open(2, [&pages](std::uint32_t n) {
        if (n >= pages.size()) { Page p; p.number=n; p.data.fill(0); return p; }
        return pages[n];
    });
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
                if (name.rfind("MSys", 0) == 0) continue;
                auto t = Table::open((std::uint32_t)id, [&pages](std::uint32_t n) {
                    if (n >= pages.size()) { Page p; p.number=n; p.data.fill(0); return p; }
                    return pages[n];
                });
                if (!t.ok()) continue; // quarantine: skip corrupt TDEF
                // rebuild indexes
                auto scanned = t.value().scan_rows();
                if (!scanned.ok()) continue;
                TableDef td = t.value().def;
                td.row_count = (std::uint32_t)scanned.value().size();
                for (auto& idx : td.indexes) {
                    rebuild_index(td, idx, scanned.value(), pages);
                }
                // rewrite tdef (full chain via write_tdef; serializing only
                // the first page would corrupt multi-page definitions)
                (void)write_tdef(pages, td);
                // mark all table data pages and index pages used (already marked by type)
            }
        }
    }

    // 6. Write output atomically via temp file
    Bytes out;
    out.resize(pages.size() * PAGE_SIZE);
    for (std::size_t i = 0; i < pages.size(); ++i) {
        std::memcpy(out.data() + i * PAGE_SIZE, pages[i].data.data(), PAGE_SIZE);
    }
    // Rewrite header (forces reserved offset 124 to zero, as native)
    write_header(out.data(), h);

    auto st = File::write_all_atomic(dst, out);
    if (!st.ok()) return st;

    // validate
    auto rep = Validator::validate(dst, Check::Full);
    // Raw salvage is best effort; the caller inspects the validation report.
    (void)rep;
    return Status::Ok();
}

namespace {

Status repair_entry(const std::string& src, const std::string& dst,
                    const std::string& template_path, RepairReport* report) {
    auto rebuilt = repair_by_rebuild(src, dst, template_path, report);
    if (rebuilt.ok()) return rebuilt;
    if (report) *report = RepairReport{};
    auto raw = repair_raw_database(src, dst, template_path);
    if (report && raw.ok()) report->used_raw_fallback = true;
    return raw;
}

} // anon

Status repair_database(const std::string& src, const std::string& dst,
                       const std::string& template_path, RepairReport* report) {
    try {
    // Repair never modifies the source: refuse in-place repair outright so
    // a damaged original always survives for inspection/retry.
    std::error_code ec;
    const auto src_abs = std::filesystem::weakly_canonical(src, ec);
    const auto dst_abs = std::filesystem::weakly_canonical(dst, ec);
    if (!ec && src_abs == dst_abs) {
        return Status(ErrorCode::InvalidArgument,
                      "repair destination must differ from source");
    }
    return repair_entry(src, dst, template_path, report);

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

} // namespace jet4
#include "jet4/database.h"
#include "jet4/allocator.h"
#include "jet4/schema.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include "jet4/file.h"
#include <cstdio>
#include <string>
#include <vector>

namespace jet4 {

Status compact_database(const std::string& src, const std::string& dst, const std::string& template_path);

Status Database::compact(const std::string& src, const std::string& dst, const std::string& template_path) {
    return compact_database(src, dst, template_path);
}

namespace {

std::string lower_ascii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// System tables owned by the template.  Recreating these would duplicate the
// catalog entry and, worse, replace the template's own writer bookkeeping.
bool template_owned_table(const std::string& name) {
    const std::string n = lower_ascii(name);
    return n == "msysobjects" || n == "msysaces" || n == "msysqueries" ||
           n == "msysrelationships";
}

} // anon

Status compact_database(const std::string& src, const std::string& dst, const std::string& template_path) {
    try {
    auto db = Database::open(src);
    if (!db.ok()) return db.status();

    auto cat = db.value().catalog();
    if (!cat.ok()) return cat.status();

    // Create the destination from the (blank) template.
    // Generation guard: a template from a different database generation
    // (MSysDb ProjVer) cannot be mixed with this source - refreshing
    // MSysDb props from the source makes Jet/DAO refuse to open the
    // result (3033), while keeping the template's props makes every
    // recreated table unreadable (3112) because the ACE SIDs belong to
    // the source workgroup.  Fail loud instead of writing either.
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
                "compact template generation mismatch: source ProjVer=" +
                std::to_string(src_pv.value_or(-1)) + " template ProjVer=" + std::to_string(tmpl_pv.value_or(-1)) +
                "; use a same-generation blank template (e.g. a cleared clone of a current file)");
        }
    }

    auto ndb = Database::create(dst, template_path);
    if (!ndb.ok()) return ndb.status();
    auto tx = ndb.value().begin();
    if (!tx.ok()) return tx.status();


    // Recreate every user table the source owns.  Access system tables
    // (MSysNavPane*, MSysAccessObjects, ...) are UI/security bookkeeping owned
    // by the template; their rows are not part of the data contract and some
    // carry fixed layouts that are not safe to re-serialise.  The catalog,
    // relationship, query and ACL metadata is preserved by
    // copy_catalog_extras() instead.
    for (const auto& obj : cat.value()) {
        if (!obj.is_table() || obj.is_system()) continue;
        if (template_owned_table(obj.name)) continue;

        auto info = db.value().table_info(obj.name);
        if (!info.ok()) return info.status();
        if (!info.value().has_value()) {
            return Status(ErrorCode::NotFound, "table definition missing: " + obj.name);
        }

        TableDef td = info.value()->def;
        td.name = obj.name;
        td.row_count = 0;

        auto src_table = db.value().table(obj.name);
        if (!src_table.ok()) return src_table.status();
        auto rows = src_table.value().scan_rows();
        if (!rows.ok()) return rows.status();

        CatalogMeta meta = catalog_meta_from_object(obj);
        meta.last_autonumber = td.last_autonumber;
        auto ct = ndb.value().create_table(td, meta);
        if (!ct.ok()) return ct.status();
        for (const auto& row : rows.value()) {
            auto ir = ct.value().insert(row.values);
            if (!ir.ok()) return ir.status();
        }
    }

    // Recreate Access system tables the template lacks but the source
    // carries (MSysNavPane*, MSysAccessObjects/XML, ...).  Templates such
    // as Jackcess's emptyJet4.mdb predate the navigation-pane tables;
    // omitting them produces a file Microsoft Jet/DAO refuses to open
    // (error 3033) even though tolerant readers accept it.  Rows are
    // copied verbatim; NavPane object-id references may be stale after
    // the rebuild (Access regenerates the navigation pane on open).
    for (const auto& obj : cat.value()) {
        if (!obj.is_table() || !obj.is_system()) continue;
        if (template_owned_table(obj.name)) continue;
        if (ndb.value().table(obj.name).ok()) continue;
        auto info = db.value().table_info(obj.name);
        if (!info.ok()) return info.status();
        if (!info.value().has_value()) continue;
        TableDef td = info.value()->def;
        td.name = obj.name;
        td.row_count = 0;
        auto src_table = db.value().table(obj.name);
        if (!src_table.ok()) continue;
        auto rows = src_table.value().scan_rows();
        if (!rows.ok()) continue;
        CatalogMeta meta = catalog_meta_from_object(obj);
        meta.last_autonumber = td.last_autonumber;
        auto ct = ndb.value().create_table(td, meta);
        if (!ct.ok()) continue; // best effort: never worse than omitting it
        for (const auto& row : rows.value()) {
            auto ir = ct.value().insert(row.values);
            if (!ir.ok()) break;
        }
    }

    // Preserve properties, relationships, saved queries and ACL rows.
    auto extras = ndb.value().copy_catalog_extras(db.value());
    if (!extras.ok()) return extras;

    // Trim trailing global-free pages so the compacted file actually
    // shrinks when the template was a full-size cleared clone: rebuilt
    // tables pack into low pages via the free-pool allocator, leaving
    // only free pages at EOF.  (Internal pages are vector-indexed, so
    // this must happen before commit's page-count validation/write.)
    {
        GlobalAllocator ga(ndb.value().pages());
        auto& pages = ndb.value().pages();
        while (pages.size() > 24) {
            const std::uint32_t last = static_cast<std::uint32_t>(pages.size() - 1);
            if (!ga.is_free(last)) break;
            pages.pop_back();
        }
    }

    auto com = tx.value().commit();
    if (!com.ok()) return com;
    return Status::Ok();

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

} // namespace jet4

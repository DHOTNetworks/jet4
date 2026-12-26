// Catalog preservation for compact/repair.
//
// A compact or repair rebuilds every table through the validated writer, so
// TDEF pages (and therefore table object Ids) change.  Everything else that
// lives in the system catalog must survive the round trip:
//
//   * non-table objects (containers, database property objects, saved queries,
//     forms, reports, macros, modules, linked tables, relationships),
//   * the property blob (LvProp) of every object, including MSysDb,
//   * every MSysRelationships row,
//   * every MSysQueries row,
//   * every MSysACEs row (with user-table ObjectIds remapped).
//
// Forms/reports/macros/modules/VBA are out of scope for editing, but they are
// opaque blobs here: preserving them byte-for-byte keeps their references
// valid without the engine needing to understand them.

#include "jet4/database.h"
#include "jet4/schema.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace jet4 {
namespace {

std::string lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Copy all rows of a system table, optionally remapping a LONG column that
// holds an object Id.  Rows are copied verbatim otherwise, so opaque blobs
// (SID, expression text) survive byte-for-byte.
Status copy_system_rows(Database& src, Database& dst, const std::string& table_name,
                        const std::string& id_column,
                        const std::map<std::int32_t, std::int32_t>& id_map) {
    auto src_t = src.table(table_name);
    if (!src_t.ok()) {
        // The source simply has no such table: nothing to preserve.
        if (src_t.status().code() == ErrorCode::NotFound) return Status::Ok();
        return src_t.status();
    }
    auto dst_t = dst.table(table_name);
    if (!dst_t.ok()) return dst_t.status();

    auto rows = src_t.value().scan_rows();
    if (!rows.ok()) return rows.status();

    auto cleared = dst_t.value().clear();
    if (!cleared.ok()) return cleared;

    int id_index = -1;
    if (!id_column.empty()) {
        for (const auto& c : dst_t.value().def.columns) {
            if (c.name == id_column) {
                id_index = c.column_number;
                break;
            }
        }
        if (id_index < 0) {
            return Status(ErrorCode::CorruptFile,
                          table_name + " has no " + id_column + " column");
        }
    }

    for (const auto& row : rows.value()) {
        std::vector<Value> values = row.values;
        if (id_index >= 0 &&
            static_cast<std::size_t>(id_index) < values.size()) {
            if (auto* p = std::get_if<std::int32_t>(&values[static_cast<std::size_t>(id_index)])) {
                auto it = id_map.find(*p);
                if (it != id_map.end()) *p = it->second;
            }
        }
        auto inserted = dst_t.value().insert(values);
        if (!inserted.ok()) return inserted.status();
    }
    return Status::Ok();
}

} // namespace

CatalogMeta catalog_meta_from_object(const CatalogObject& object) {
    CatalogMeta meta;
    meta.parent_id = object.parent_id;
    meta.type = object.type;
    meta.flags = object.flags;
    meta.date_create = object.date_create;
    meta.date_update = object.date_update;
    meta.owner = object.owner;
    meta.database = object.database;
    meta.connect = object.connect;
    meta.foreign_name = object.foreign_name;
    meta.rmt_short = object.rmt_short;
    meta.rmt_long = object.rmt_long;
    meta.lv = object.lv;
    meta.lv_prop = object.lv_prop;
    meta.lv_module = object.lv_module;
    meta.lv_extra = object.lv_extra;
    return meta;
}

Status Database::copy_catalog_extras(Database& src) {
    if (impl_->read_only) return Status(ErrorCode::ReadOnly, "database opened read-only");

    auto src_cat = src.catalog();
    if (!src_cat.ok()) return src_cat.status();
    auto dst_cat = catalog();
    if (!dst_cat.ok()) return dst_cat.status();

    // Map every recreated table's source object Id to its new Id.  Tables are
    // matched by name because that is the only stable identity across a
    // rebuild (the Id is the TDEF page).
    std::map<std::int32_t, std::int32_t> id_map;
    for (const auto& src_obj : src_cat.value()) {
        if (!src_obj.is_table()) continue;
        const std::string key = lower(src_obj.name);
        for (const auto& dst_obj : dst_cat.value()) {
            if (dst_obj.is_table() && lower(dst_obj.name) == key) {
                id_map[src_obj.id] = dst_obj.id;
                break;
            }
        }
    }

    auto exists_by_id = [&](const CatalogObject& obj) {
        for (const auto& dst_obj : dst_cat.value()) {
            if (dst_obj.id == obj.id && dst_obj.type == obj.type) return true;
        }
        return false;
    };

    // 1. Non-table objects.  Relationship objects are copied here too; their
    //    rows are handled below.  MSysDb is deliberately NOT refreshed
    //    here: by the time extras run, the catalog pages are packed with
    //    recreated-table rows and the update would overflow-relocate the
    //    MSysDb slot - DAO's catalog read does not follow overflow
    //    pointers for MSysDb and refuses to open the file (3033).
    //    compact/repair reject mismatched-generation templates up
    //    front instead (see compact.cpp), so a kept template MSysDb is
    //    generation-consistent with the source by construction.
    for (const auto& obj : src_cat.value()) {
        if (obj.is_table()) continue;
        if (obj.name.empty()) continue;
        if (obj.name == "MSysDb") continue;
        if (exists_by_id(obj)) {
            // Containers and database property objects already exist in
            // the template.  Refresh their property blobs from the source.
            auto st = update_catalog_object(obj);
            if (!st.ok()) return st;
        } else {
            auto st = add_catalog_object(obj);
            if (!st.ok()) return st;
        }
    }
    invalidate_catalog();

    // 2. Relationship rows (names, not ids), saved-query rows and ACL rows.
    auto st = copy_system_rows(src, *this, "MSysRelationships", "", id_map);
    if (!st.ok()) return st;
    st = copy_system_rows(src, *this, "MSysQueries", "", id_map);
    if (!st.ok()) return st;
    st = copy_system_rows(src, *this, "MSysACEs", "ObjectId", id_map);
    if (!st.ok()) return st;

    invalidate_catalog();
    return Status::Ok();
}

} // namespace jet4

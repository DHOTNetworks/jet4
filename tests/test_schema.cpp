// Phase 3 schema parity / preservation tests.
//
// Covers:
//   * catalog + table discovery on a real ERP file
//   * property-map decode/encode stability for every LvProp blob
//   * relationship decoding (name, endpoints, flags, columns)
//   * compact preserving table schema, property blobs and non-table objects
//   * repair preserving the same schema on a healthy source
//
// Usage: jet4_test_schema <source.mdb> <blank-template.mdb> <output-dir>

#include "jet4/database.h"
#include "jet4/schema.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/types.h"
#include "jet4/validator.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string hex(const jet4::Bytes& b) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(b.size() * 2);
    for (std::uint8_t byte : b) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0F]);
    }
    return out;
}

std::string canonical_property_value(const jet4::PropertyValue& v) {
    if (std::holds_alternative<std::monostate>(v)) return "\\N";
    if (auto p = std::get_if<bool>(&v)) return *p ? "1" : "0";
    if (auto p = std::get_if<std::uint8_t>(&v)) return std::to_string((unsigned)*p);
    if (auto p = std::get_if<std::int16_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<std::int32_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<std::int64_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<float>(&v)) return "f:" + std::to_string(*p);
    if (auto p = std::get_if<double>(&v)) return "d:" + std::to_string(*p);
    if (auto p = std::get_if<std::string>(&v)) return "s:" + *p;
    if (auto p = std::get_if<jet4::Bytes>(&v)) return "b:" + hex(*p);
    if (auto p = std::get_if<jet4::Guid>(&v)) return "g:" + std::string(reinterpret_cast<const char*>(p->b), 16);
    if (auto p = std::get_if<jet4::Numeric>(&v)) return "n:" + jet4::numeric_decimal(*p);
    if (auto p = std::get_if<jet4::Money>(&v)) return "m:" + jet4::money_decimal(*p);
    if (auto p = std::get_if<jet4::DateTime>(&v)) return "dt:" + std::to_string(p->ole);
    if (auto p = std::get_if<jet4::ExtDateTime>(&v))
        return "edt:" + std::to_string(p->days) + ":" + std::to_string(p->seconds) + ":" + std::to_string(p->nanos);
    return "?";
}

std::string property_map_fingerprint(const jet4::PropertyMap& map) {
    std::vector<std::string> lines;
    for (const auto& p : map.properties()) {
        lines.push_back(p.name + "\x1f" + std::to_string(p.type) + "\x1f" +
                        std::to_string(p.flags) + "\x1f" +
                        canonical_property_value(p.value));
    }
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const auto& l : lines) out += l + "\n";
    return out;
}

std::string property_maps_fingerprint(const jet4::PropertyMaps& maps) {
    std::string out = "default:\n" + property_map_fingerprint(maps.default_map());
    std::vector<std::pair<std::string, const jet4::PropertyMap*>> cols;
    for (const auto& kv : maps.columns()) cols.push_back({lower_ascii(kv.first), &kv.second});
    std::sort(cols.begin(), cols.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first : a.second < b.second;
    });
    for (const auto& kv : cols) out += "column:" + kv.first + ":\n" + property_map_fingerprint(*kv.second);
    std::vector<std::pair<std::string, const jet4::PropertyMap*>> idxs;
    for (const auto& kv : maps.indexes()) idxs.push_back({lower_ascii(kv.first), &kv.second});
    std::sort(idxs.begin(), idxs.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first : a.second < b.second;
    });
    for (const auto& kv : idxs) out += "index:" + kv.first + ":\n" + property_map_fingerprint(*kv.second);
    return out;
}

std::string column_fingerprint(const jet4::ColumnDef& c) {
    return c.name + "|" + std::to_string(c.column_number) + "|" + std::to_string(c.type) +
           "|" + std::to_string(c.size) + "|" + std::to_string(c.variable_table_index) +
           "|" + std::to_string(c.column_id) + "|" +
           std::to_string(c.precision_scale_or_sort) + "|" + std::to_string(c.flags) +
           "|" + std::to_string(c.ext_flags) + "|" +
           std::to_string(c.fixed_data_offset) + "|" + (c.fixed ? "1" : "0");
}

std::string index_fingerprint(const jet4::IndexDef& i) {
    std::string out = i.name + "|" + std::to_string(i.physical_index_number) + "|" +
                      (i.unique ? "u" : "-") + (i.primary_key ? "p" : "-") +
                      (i.ignore_nulls ? "n" : "-") + "|";
    for (std::size_t k = 0; k < i.column_numbers.size(); ++k) {
        out += std::to_string(i.column_numbers[k]);
        out += (k < i.descending.size() && i.descending[k]) ? ":D," : ":A,";
    }
    return out;
}

std::string table_fingerprint(const jet4::TableInfo& t) {
    std::string out = "TABLE " + t.object.name + " rows=" + std::to_string(t.def.row_count) +
                      " maxcols=" + std::to_string(t.def.max_columns) +
                      " nvar=" + std::to_string(t.def.num_variable_columns) + "\n";
    for (const auto& c : t.def.columns) out += "C " + column_fingerprint(c) + "\n";
    std::vector<std::string> idx;
    for (const auto& i : t.def.indexes) idx.push_back(index_fingerprint(i));
    std::sort(idx.begin(), idx.end());
    for (const auto& s : idx) out += "I " + s + "\n";
    out += "P " + std::to_string(std::hash<std::string>{}(property_maps_fingerprint(t.properties))) + "\n";
    out += "L " + hex(t.object.lv_prop) + "\n";
    return out;
}

struct SchemaSnapshot {
    std::vector<std::string> tables;        // sorted, fingerprints
    std::vector<std::string> relationships;
    std::vector<std::string> non_table_objects;
    std::string db_properties;
};

bool snapshot(const std::string& path, SchemaSnapshot& out, std::string& error) {
    auto db = jet4::Database::open(path);
    if (!db.ok()) { error = "open " + path + ": " + db.status().message(); return false; }

    auto cat = db.value().catalog();
    if (!cat.ok()) { error = "catalog: " + cat.status().message(); return false; }

    auto tables = db.value().tables();
    if (!tables.ok()) { error = "tables: " + tables.status().message(); return false; }
    for (const auto& t : tables.value()) out.tables.push_back(table_fingerprint(t));
    std::sort(out.tables.begin(), out.tables.end());

    auto rels = db.value().relationships();
    if (!rels.ok()) { error = "relationships: " + rels.status().message(); return false; }
    for (const auto& r : rels.value()) {
        std::string line = r.name + "|" + r.from_table + "->" + r.to_table + "|" +
                           std::to_string(r.flags) + "|";
        for (const auto& c : r.columns) line += c.to_column + "<-" + c.from_column + ",";
        out.relationships.push_back(line);
    }
    std::sort(out.relationships.begin(), out.relationships.end());

    for (const auto& o : cat.value()) {
        if (!o.is_relationship()) continue; // table rows are covered by tables()
        out.non_table_objects.push_back(
            std::to_string(o.id) + "|" + o.name + "|" + std::to_string(o.type) + "|" +
            std::to_string(o.parent_id) + "|" + std::to_string(o.flags) + "|" +
            hex(o.lv_prop) + "|" + hex(o.lv_module) + "|" + hex(o.lv_extra));
    }
    std::sort(out.non_table_objects.begin(), out.non_table_objects.end());

    for (const auto& o : cat.value()) {
        if (lower_ascii(o.name) != "msysdb") continue;
        auto props = db.value().properties(o);
        if (!props.ok()) { error = "msysdb properties: " + props.status().message(); return false; }
        auto enc = jet4::encode_property_maps(props.value());
        out.db_properties = enc.ok() ? hex(enc.value()) : std::string("encode-failed");
        break;
    }
    return true;
}

void compare_snapshots(const SchemaSnapshot& a, const SchemaSnapshot& b,
                       const std::string& label) {
    check(a.tables.size() == b.tables.size(),
          label + ": table count " + std::to_string(a.tables.size()) + " vs " +
              std::to_string(b.tables.size()));
    if (a.tables != b.tables) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s: table schema mismatch\n", label.c_str());
        for (std::size_t i = 0; i < std::min(a.tables.size(), b.tables.size()); ++i) {
            if (a.tables[i] != b.tables[i]) {
                std::fprintf(stderr, "  first difference at table %zu:\n  src: %s\n  dst: %s\n",
                             i, a.tables[i].c_str(), b.tables[i].c_str());
                break;
            }
        }
        if (a.tables.size() != b.tables.size()) {
            for (const auto& t : a.tables)
                if (std::find(b.tables.begin(), b.tables.end(), t) == b.tables.end())
                    std::fprintf(stderr, "  only in source: %.200s\n", t.c_str());
            for (const auto& t : b.tables)
                if (std::find(a.tables.begin(), a.tables.end(), t) == a.tables.end())
                    std::fprintf(stderr, "  only in output: %.200s\n", t.c_str());
        }
    }
    check(a.relationships == b.relationships, label + ": relationships preserved");
    check(a.non_table_objects == b.non_table_objects, label + ": non-table catalog objects preserved");
    check(a.db_properties == b.db_properties, label + ": MSysDb properties preserved");
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s <source.mdb> <template.mdb> <output-dir>\n", argv[0]);
        return 2;
    }
    const std::string source = argv[1];
    const std::string tmpl = argv[2];
    const std::string out_dir = argv[3];

    auto db = jet4::Database::open(source);
    if (!db.ok()) {
        std::fprintf(stderr, "open %s: %s\n", source.c_str(), db.status().message().c_str());
        return 2;
    }

    // ---- catalog --------------------------------------------------------
    auto cat = db.value().catalog();
    check(cat.ok(), "catalog() succeeds");
    if (!cat.ok()) return 1;
    std::size_t lvprop_objects = 0;
    for (const auto& o : cat.value()) if (!o.lv_prop.empty()) ++lvprop_objects;
    check(cat.value().size() == 179, "Data.002 has 179 catalog rows");
    check(lvprop_objects == 74, "Data.002 has 74 non-empty LvProp blobs");

    // ---- property maps --------------------------------------------------
    std::size_t decoded = 0;
    for (const auto& o : cat.value()) {
        if (o.lv_prop.empty()) continue;
        auto maps = jet4::decode_property_maps(o.lv_prop);
        check(maps.ok(), "decode LvProp for " + o.name);
        if (!maps.ok()) continue;
        ++decoded;
        auto enc1 = jet4::encode_property_maps(maps.value());
        check(enc1.ok(), "encode LvProp for " + o.name);
        if (!enc1.ok()) continue;
        auto maps2 = jet4::decode_property_maps(enc1.value());
        check(maps2.ok(), "re-decode LvProp for " + o.name);
        if (!maps2.ok()) continue;
        auto enc2 = jet4::encode_property_maps(maps2.value());
        check(enc2.ok(), "re-encode LvProp for " + o.name);
        if (enc2.ok()) {
            check(enc1.value() == enc2.value(),
                  "property encoding is stable for " + o.name);
            check(property_maps_fingerprint(maps.value()) ==
                      property_maps_fingerprint(maps2.value()),
                  "property values survive round trip for " + o.name);
        }
    }
    check(decoded == lvprop_objects, "every LvProp blob decoded");

    // ---- tables / schema API -------------------------------------------
    auto tables = db.value().tables();
    check(tables.ok(), "tables() succeeds");
    if (!tables.ok()) return 1;
    check(tables.value().size() == 151, "Data.002 has 151 normal tables");

    std::size_t with_default = 0, column_maps = 0;
    for (const auto& t : tables.value()) {
        check(!t.def.columns.empty(), t.object.name + " has columns");
        if (!t.properties.default_map().empty()) ++with_default;
        column_maps += t.properties.columns().size();
    }
    check(with_default == 40, "40 tables carry default property maps");
    check(column_maps == 651, "651 column property maps decoded");

    auto info = db.value().table_info("BankAccounts");
    check(info.ok() && info.value().has_value(), "table_info(BankAccounts) resolves case-insensitively");
    auto info_lower = db.value().table_info("bankaccounts");
    check(info_lower.ok() && info_lower.value().has_value(), "table_info is case-insensitive");

    // ---- relationships --------------------------------------------------
    auto rels = db.value().relationships();
    check(rels.ok(), "relationships() succeeds");
    if (rels.ok()) {
        check(rels.value().size() == 4, "Data.002 has 4 relationships");
        std::map<std::string, jet4::Relationship> by_name;
        for (const auto& r : rels.value()) by_name[r.name] = r;
        check(by_name.count("LedgersTransactions") == 1, "LedgersTransactions relationship present");
        if (by_name.count("LedgersTransactions") == 1) {
            const auto& r = by_name["LedgersTransactions"];
            check(r.from_table == "Ledgers", "relationship from-table is the primary side");
            check(r.to_table == "Transactions", "relationship to-table is the foreign-key side");
            check(!r.referential_integrity(), "LedgersTransactions has no referential integrity");
            check(r.columns.size() == 1, "LedgersTransactions has one column pair");
            if (r.columns.size() == 1) {
                check(r.columns[0].from_column == "Code1st",
                      "relationship from-column decoded");
                check(r.columns[0].to_column == "AccountCode",
                      "relationship to-column decoded");
            }
        }
    }

    // ---- compact preserves schema, properties and non-table objects -----
    SchemaSnapshot src_snapshot;
    std::string err;
    check(snapshot(source, src_snapshot, err), "source snapshot: " + err);

    const std::string compacted = out_dir + "/schema_compacted.mdb";
    std::remove(compacted.c_str());
    // Generation guard: the Jackcess empty template is an older database
    // generation than this source; mixing them produces files Jet/DAO
    // refuses to open, so compact must refuse loudly instead.
    {
        auto bad = jet4::Database::compact(source, compacted, tmpl);
        check(!bad.ok() &&
                  bad.message().find("generation mismatch") != std::string::npos,
              "compact rejects mismatched-generation template: " + bad.message());
        std::remove(compacted.c_str());
    }
    // Same-generation template: clone of the source with every user
    // table dropped (system tables at the source generation).
    const std::string gentmpl = out_dir + "/schema_gentmpl.mdb";
    std::remove(gentmpl.c_str());
    {
        auto clone = jet4::Database::create(gentmpl, source);
        check(clone.ok(), "gen template clone: " + clone.status().message());
        if (clone.ok()) {
            auto tx = clone.value().begin();
            check(tx.ok(), "gen template begin");
            if (tx.ok()) {
                auto cat = clone.value().catalog();
                if (cat.ok()) {
                    for (auto& o : cat.value()) {
                        if (!o.is_relationship()) continue;
                        auto st = clone.value().drop_relationship(o.name);
                        check(st.ok(), "gen template droprel " + o.name + ": " + st.message());
                    }
                    for (auto& o : cat.value()) {
                        if (!o.is_table() || o.is_system()) continue;
                        auto st = clone.value().drop_table(o.name);
                        check(st.ok(), "gen template drop " + o.name + ": " + st.message());
                    }
                }
                auto com = tx.value().commit();
                check(com.ok(), "gen template commit: " + com.message());
            }
        }
    }
    auto cs = jet4::Database::compact(source, compacted, gentmpl);
    check(cs.ok(), "compact succeeds: " + cs.message());

    if (cs.ok()) {
        auto report = jet4::Validator::validate(compacted, jet4::Check::Full);
        check(report.ok(), "compacted file validates");
        SchemaSnapshot dst_snapshot;
        err.clear();
        check(snapshot(compacted, dst_snapshot, err), "compacted snapshot: " + err);
        compare_snapshots(src_snapshot, dst_snapshot, "compact");
    }

    // ---- repair preserves schema on a healthy source --------------------
    const std::string repaired = out_dir + "/schema_repaired.mdb";
    std::remove(repaired.c_str());
    auto rs = jet4::Database::repair(source, repaired, gentmpl);
    check(rs.ok(), "repair succeeds: " + rs.message());
    if (rs.ok()) {
        auto report = jet4::Validator::validate(repaired, jet4::Check::Full);
        check(report.ok(), "repaired file validates");
        SchemaSnapshot dst_snapshot;
        err.clear();
        check(snapshot(repaired, dst_snapshot, err), "repaired snapshot: " + err);
        compare_snapshots(src_snapshot, dst_snapshot, "repair");
    }

    std::printf("jet4.schema: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

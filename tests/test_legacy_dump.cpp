// Legacy-reader dump tool for the Phase 8 A/B harness.
//
// Links the production legacy reader (src/engine/jet4_reader.cpp on top of
// libmdb) and emits the same TSV shape as `jet4_map dump`: table, column,
// TYPE label, value — with values formatted exactly as the legacy reader
// formats them (mdb_col_to_string + its date override).  The engine's
// --compat-legacy dump must reproduce this byte-for-byte (multiset-wise).
//
// Usage: test_legacy_dump <file.mdb> <out.tsv>

#include "jet4_reader.h"
#include "mdbtools.h"

// libmdb's write.c delegates row packing/index maintenance to the legacy
// writer (src/engine/jet4_writer.cpp), whose object pulls in more than this
// read-only tool needs.  The dumper never writes, so failing stubs satisfy
// the linker honestly.
extern "C" {
int jet4_pack_row(MdbTableDef*, MdbField*, unsigned, unsigned char*, unsigned) { return -1; }
int jet4_update_index(MdbTableDef*, MdbIndex*, MdbField*, unsigned, unsigned, unsigned) { return -1; }
int jet4_insert_row(MdbTableDef*, MdbField*, unsigned) { return -1; }
const char* jet4_last_pack_error(void) { return "write paths unavailable in legacy dumper"; }
}

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

// Keep in sync with jet4/tools/jet4_map/main.cpp (canonical TSV format).
std::string canonical_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

const char* jet_type_label(int t) {
    switch (t) {
        case 0x01: return "BOOLEAN";
        case 0x02: return "BYTE";
        case 0x03: return "INT";
        case 0x04: return "LONG";
        case 0x05: return "MONEY";
        case 0x06: return "FLOAT";
        case 0x07: return "DOUBLE";
        case 0x08: return "SHORT_DATE_TIME";
        case 0x09: return "BINARY";
        case 0x0A: return "TEXT";
        case 0x0B: return "OLE";
        case 0x0C: return "MEMO";
        case 0x0F: return "GUID";
        case 0x10: return "NUMERIC";
        case 0x11: return "BIG_BINARY";
        case 0x12: return "COMPLEX_TYPE";
        case 0x13: return "BIG_INT";
        case 0x14: return "EXT_DATE_TIME";
        default: return "UNKNOWN";
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <file.mdb> <out.tsv>\n", argv[0]);
        return 2;
    }
    MdbHandle* mdb = mdb_open(argv[1], MDB_NOFLAGS);
    if (!mdb) {
        std::fprintf(stderr, "mdb_open failed\n");
        return 1;
    }
    std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
    if (!out) return 1;

    // Snapshot table names first: mdb_read_catalog frees and rebuilds the
    // catalog array on EVERY call (mdb_read_table_by_name calls it), so
    // holding the GPtrArray across readTable calls would dangle.
    struct NamedTable { std::string name; long flags; };
    std::vector<NamedTable> table_names;
    {
        GPtrArray* catalog = mdb_read_catalog(mdb, MDB_TABLE);
        if (!catalog) return 1;
        for (guint i = 0; i < catalog->len; ++i) {
            auto* entry = static_cast<MdbCatalogEntry*>(g_ptr_array_index(catalog, i));
            table_names.push_back({entry->object_name, entry->flags});
        }
    }
    for (const auto& named : table_names) {
        const std::string& name = named.name;
        // Mirror the engine's CatalogObject::is_system(): flags 0x80000002.
        // (MSysCompactError carries neither flag and is a normal table.)
        if ((named.flags & 0x80000002L) != 0) continue;

        MdbTableDef* table = mdb_read_table_by_name(mdb, const_cast<char*>(name.c_str()), MDB_TABLE);
        if (!table) continue;
        mdb_read_columns(table);
        struct ColInfo { std::string name; int type; };
        std::vector<ColInfo> cols;
        if (table->columns) {
            for (guint j = 0; j < table->columns->len; ++j) {
                auto* col = static_cast<MdbColumn*>(g_ptr_array_index(table->columns, j));
                if (col && col->name[0] != '\0')
                    cols.push_back({col->name, col->col_type});
            }
        }
        mdb_free_tabledef(table);

        Jet4Reader::ReadStats stats;
        auto rows = Jet4Reader::readTable(mdb, name.c_str(), &stats);
        std::fprintf(stderr, "%s live=%ld deleted=%ld overflow=%ld broken=%ld crackfail=%ld\n",
                     name.c_str(), stats.liveRows, stats.deletedSkipped,
                     stats.overflowFollowed, stats.overflowBroken, stats.crackFailed);
        for (const auto& row : rows) {
            for (const auto& col : cols) {
                auto it = row.find(col.name);
                const std::string value = (it == row.end()) ? "" : it->second;
                out << canonical_escape(name) << '\t'
                    << canonical_escape(col.name) << '\t'
                    << jet_type_label(col.type) << '\t'
                    << canonical_escape(value) << '\n';
            }
        }
        out << canonical_escape(name) << "\t__rows__\tCOUNT\t" << rows.size() << '\n';
    }
    return 0;
}

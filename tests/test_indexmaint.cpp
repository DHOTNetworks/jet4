#include "jet4/database.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/validator.h"
#include <cstdio>
#include <string>
#include <vector>

using namespace jet4;

int main(int argc, char** argv) {
    std::string tmpl = argv[1];
    std::string out = argv[2];
    TableDef td;
    td.name = "T";
    td.max_columns = 1;
    td.num_variable_columns = 1;
    td.row_count = 0;
    ColumnDef c;
    c.name = "F";
    c.column_number = 0;
    c.type = 0x0A;
    c.size = 510;
    c.variable_table_index = 0;
    c.flags = 0x12;
    c.ext_flags = 0;
    c.precision_scale_or_sort = 0x00000409;
    td.columns.push_back(c);
    IndexDef idx;
    idx.name = "IDX_F";
    idx.num_columns = 1;
    idx.column_numbers = {0};
    idx.descending = {false};
    idx.unique = false;
    td.indexes.push_back(idx);

    auto db = Database::create(out, tmpl);
    if (!db.ok()) return 1;
    auto ct = db.value().create_table(td);
    if (!ct.ok()) { std::fprintf(stderr, "create_table: %s\n", ct.status().message().c_str()); return 1; }
    auto tx = db.value().begin();
    if (!tx.ok()) return 1;
    auto t = db.value().table("T");
    if (!t.ok()) return 1;
    for (int i = 0; i < 50; ++i) {
        char buf[32]; std::snprintf(buf, sizeof(buf), "val%03d", i);
        auto id = t.value().insert({std::string(buf)});
        if (!id.ok()) { std::fprintf(stderr, "insert %d: %s\n", i, id.status().message().c_str()); return 1; }
    }
    // update one
    // find first row id? re-scan
    auto rows = t.value().scan_rows();
    if (!rows.ok()) return 1;
    RowId rid0{rows.value()[0].page_number, rows.value()[0].slot_index};
    auto up = t.value().update(rid0, {std::string("ZZZ")});
    if (!up.ok()) { std::fprintf(stderr, "update: %s\n", up.message().c_str()); return 1; }
    // erase one
    RowId rid1{rows.value()[1].page_number, rows.value()[1].slot_index};
    auto er = t.value().erase(rid1);
    if (!er.ok()) { std::fprintf(stderr, "erase: %s\n", er.message().c_str()); return 1; }
    auto com = tx.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }

    // reopen and validate index count
    auto db2 = Database::open(out);
    if (!db2.ok()) return 1;
    auto t2 = db2.value().table("T");
    if (!t2.ok()) return 1;
    auto scanned = t2.value().scan_rows();
    printf("rows=%zu\n", scanned.value().size());
    for (const auto& idx : t2.value().def.indexes) {
        auto c = count_index_entries(idx.root_page, t2.value().read_page, t2.value().def.tdef_page);
        printf("index entries=%lu\n", (unsigned long)c.value());
    }
    auto rep = Validator::validate(out, Check::Full);
    printf("issues=%zu ok=%d\n", rep.issues.size(), rep.ok());
    if (!rep.ok()) return 1;
    if (scanned.value().size() != 49) return 1;
    printf("PASS\n");
    return 0;
}

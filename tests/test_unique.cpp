#include "jet4/database.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include <cstdio>
#include <string>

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
    idx.unique = true;
    td.indexes.push_back(idx);

    auto db = Database::create(out, tmpl);
    if (!db.ok()) return 1;
    auto ct = db.value().create_table(td);
    if (!ct.ok()) return 1;
    auto tx = db.value().begin();
    if (!tx.ok()) return 1;
    auto t = db.value().table("T");
    if (!t.ok()) return 1;
    auto id0 = t.value().insert({std::string("a")});
    if (!id0.ok()) { std::fprintf(stderr, "insert0: %s\n", id0.status().message().c_str()); return 1; }
    auto id1 = t.value().insert({std::string("a")});
    if (id1.ok()) { std::fprintf(stderr, "expected unique violation\n"); return 1; }
    printf("unique rejected: %s\n", id1.status().message().c_str());
    auto com = tx.value().commit();
    if (!com.ok()) return 1;
    printf("PASS\n");
    return 0;
}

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
    td.name = "TestTable";
    td.max_columns = 1;
    td.num_variable_columns = 1;
    td.row_count = 0;
    ColumnDef c;
    c.name = "Field1";
    c.column_number = 0;
    c.type = 0x0A;
    c.size = 510;
    c.variable_table_index = 0;
    c.column_id = 0;
    c.flags = 0x12;
    c.ext_flags = 0;
    c.precision_scale_or_sort = 0x00000409;
    c.fixed_data_offset = 0;
    td.columns.push_back(c);

    auto db = Database::create(out, tmpl);
    if (!db.ok()) { std::fprintf(stderr, "create failed: %s\n", db.status().message().c_str()); return 1; }
    auto ct = db.value().create_table(td);
    if (!ct.ok()) { std::fprintf(stderr, "create_table failed: %s\n", ct.status().message().c_str()); return 1; }
    auto com = db.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit failed: %s\n", com.message().c_str()); return 1; }

    auto db2 = Database::open(out);
    if (!db2.ok()) { std::fprintf(stderr, "open failed: %s\n", db2.status().message().c_str()); return 1; }
    auto t = db2.value().table("TestTable");
    if (!t.ok()) { std::fprintf(stderr, "table failed: %s\n", t.status().message().c_str()); return 1; }
    printf("reopened table cols=%zu\n", t.value().def.columns.size());
    return 0;
}

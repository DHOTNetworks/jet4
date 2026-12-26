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

    auto db = Database::create(out, tmpl);
    if (!db.ok()) return 1;
    auto ct = db.value().create_table(td);
    if (!ct.ok()) { std::fprintf(stderr, "create_table: %s\n", ct.status().message().c_str()); return 1; }
    auto tx = db.value().begin();
    if (!tx.ok()) { std::fprintf(stderr, "begin: %s\n", tx.status().message().c_str()); return 1; }
    auto t = db.value().table("T");
    if (!t.ok()) return 1;
    std::vector<Value> vals = { std::string("hello") };
    auto id = t.value().insert(vals);
    if (!id.ok()) { std::fprintf(stderr, "insert: %s\n", id.status().message().c_str()); return 1; }
    auto com = tx.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }

    auto db2 = Database::open(out);
    if (!db2.ok()) return 1;
    auto t2 = db2.value().table("T");
    if (!t2.ok()) return 1;
    auto rows = t2.value().scan_rows();
    printf("rows=%zu\n", rows.value().size());
    if (rows.value().size() != 1) return 1;
    if (!std::holds_alternative<std::string>(rows.value()[0].values[0]) || std::get<std::string>(rows.value()[0].values[0]) != "hello") return 1;
    printf("PASS\n");
    return 0;
}

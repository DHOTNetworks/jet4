#include "jet4/database.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include "jet4/validator.h"
#include <cstdio>
#include <string>
using namespace jet4;
int main(int argc, char** argv) {
    std::string tmpl = argv[1];
    std::string out = argv[2];
    auto db = Database::create(out, tmpl);
    if (!db.ok()) return 1;
    auto tx = db.value().begin();
    if (!tx.ok()) return 1;
    for (int t = 0; t < 50; t++) {
        TableDef td;
        char name[32]; snprintf(name, sizeof(name), "T%d", t);
        td.name = name;
        td.max_columns = 3;
        td.num_variable_columns = 2;
        td.row_count = 0;
        for (int c = 0; c < 3; c++) {
            ColumnDef col;
            char cname[32]; snprintf(cname, sizeof(cname), "C%d", c);
            col.name = cname;
            col.column_number = c;
            if (c == 0) { col.type = 0x0A; col.size = 510; col.variable_table_index = 0; col.flags = 0x12; }
            else if (c == 1) { col.type = 0x04; col.size = 4; col.variable_table_index = -1; col.flags = 0x01; col.fixed_data_offset = 0; }
            else { col.type = 0x0A; col.size = 510; col.variable_table_index = 1; col.flags = 0x12; }
            col.ext_flags = 0;
            col.precision_scale_or_sort = 0x00000409;
            td.columns.push_back(col);
        }
        auto ct = db.value().create_table(td);
        if (!ct.ok()) { fprintf(stderr, "create_table %s: %s\n", name, ct.status().message().c_str()); return 1; }
        auto tbl = ct.value();
        for (int i = 0; i < 100; i++) {
            char buf[32]; snprintf(buf, sizeof(buf), "v%d", i);
            std::vector<Value> vals = {std::string(buf), (std::int32_t)i, std::string(buf)};
            auto ir = tbl.insert(vals);
            if (!ir.ok()) { fprintf(stderr, "insert %s row %d: %s\n", name, i, ir.status().message().c_str()); return 1; }
        }
    }
    auto com = tx.value().commit();
    if (!com.ok()) { fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }
    auto rep = Validator::validate(out, Check::Full);
    printf("issues=%zu ok=%d\n", rep.issues.size(), rep.ok());
    return rep.ok() ? 0 : 1;
}

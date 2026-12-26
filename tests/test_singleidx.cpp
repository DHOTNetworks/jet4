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
    if (!ct.ok()) { fprintf(stderr, "create_table: %s\n", ct.status().message().c_str()); return 1; }
    auto tx = db.value().begin();
    if (!tx.ok()) return 1;
    auto t = db.value().table("T");
    if (!t.ok()) return 1;
    for (int i = 0; i < 100; ++i) {
        char buf[32]; snprintf(buf, sizeof(buf), "val%03d", i);
        auto id = t.value().insert({std::string(buf)});
        if (!id.ok()) { fprintf(stderr, "insert %d: %s\n", i, id.status().message().c_str()); return 1; }
    }
    auto com = tx.value().commit();
    if (!com.ok()) { fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }
    auto rep = Validator::validate(out, Check::Full);
    printf("issues=%zu ok=%d\n", rep.issues.size(), rep.ok());
    if (!rep.ok()) {
        for (auto& is : rep.issues) if (is.severity==Severity::Error) printf("ERR %s p=%u %s\n", is.code.c_str(), is.page, is.detail.c_str());
    }
    return rep.ok() ? 0 : 1;
}

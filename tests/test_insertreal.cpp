#include "jet4/database.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include "jet4/validator.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
using namespace jet4;
int main(int argc, char** argv) {
    std::string src = argv[1];
    std::string dst = argv[2];
    // copy src to dst
    {
        FILE* f = fopen(src.c_str(), "rb");
        FILE* g = fopen(dst.c_str(), "wb");
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, n, g);
        fclose(f); fclose(g);
    }
    auto db = Database::open(dst);
    if (!db.ok()) { fprintf(stderr, "open: %s\n", db.status().message().c_str()); return 1; }
    // find a small user table
    auto cat = db.value().table("MSysObjects");
    if (!cat.ok()) { fprintf(stderr, "cat: %s\n", cat.status().message().c_str()); return 1; }
    // try to insert into first user table
    auto rows = cat.value().scan_rows();
    std::string tname;
    for (auto& r : rows.value()) {
        int type=0;
        if (r.values.size()>3 && std::holds_alternative<std::int16_t>(r.values[3])) type=std::get<std::int16_t>(r.values[3]);
        if (type==1) {
            if (r.values.size()>2 && std::holds_alternative<std::string>(r.values[2])) {
                tname = std::get<std::string>(r.values[2]);
                if (tname.rfind("MSys",0)!=0) break;
            }
        }
    }
    printf("table=%s\n", tname.c_str());
    auto t = db.value().table(tname);
    if (!t.ok()) { fprintf(stderr, "table: %s\n", t.status().message().c_str()); return 1; }
    auto tx = db.value().begin();
    if (!tx.ok()) { fprintf(stderr, "begin: %s\n", tx.status().message().c_str()); return 1; }
    // insert a row with nulls
    std::vector<Value> vals(t.value().def.columns.size(), std::monostate{});
    auto ir = t.value().insert(vals);
    printf("insert: ok=%d msg=%s\n", ir.ok(), ir.ok()?"":ir.status().message().c_str());
    if (!ir.ok()) { tx.value().rollback(); return 1; }
    auto com = tx.value().commit();
    printf("commit: ok=%d msg=%s\n", com.ok(), com.ok()?"":com.message().c_str());
    if (!com.ok()) return 1;
    auto rep = Validator::validate(dst, Check::Full);
    printf("issues=%zu ok=%d\n", rep.issues.size(), rep.ok());
    return rep.ok() ? 0 : 1;
}

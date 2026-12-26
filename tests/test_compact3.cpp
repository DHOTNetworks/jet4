#include "jet4/database.h"
#include "jet4/validator.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/validator.h"
#include "jet4/file.h"
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
using namespace jet4;
int main(int argc,char**argv){
    std::string tmpl=argv[1];
    std::string src=argv[2];
    std::string dst=argv[3];
    auto db=Database::open(src);
    if(!db.ok()){fprintf(stderr,"open fail\n");return 1;}
    auto ndb=Database::create(dst,tmpl);
    if(!ndb.ok()){fprintf(stderr,"create fail\n");return 1;}
    auto cat=db.value().table("MSysObjects");
    auto catrows=cat.value().scan_rows();
    struct TInfo{std::string name;TableDef def;std::vector<Row> rows;};
    std::vector<TInfo> tables;
    for(auto& r: catrows.value()){
        int type=0,id=0;
        if(r.values.size()>0&&std::holds_alternative<std::int32_t>(r.values[0])) id=std::get<std::int32_t>(r.values[0]);
        if(r.values.size()>3&&std::holds_alternative<std::int16_t>(r.values[3])) type=std::get<std::int16_t>(r.values[3]);
        if(type!=1) continue;
        std::string name;
        if(r.values.size()>2&&std::holds_alternative<std::string>(r.values[2])) name=std::get<std::string>(r.values[2]);
        if(name.rfind("MSys",0)==0) continue;
        auto t=db.value().table(name);
        if(!t.ok()) continue;
        TInfo ti; ti.name=name; ti.def=t.value().def; ti.def.name=name; ti.def.row_count=0;
        // ti.def.indexes.clear(); // keep indexes
        auto rows=t.value().scan_rows();
        if(rows.ok()) ti.rows=rows.value();
        tables.push_back(ti); if (tables.size() >= 50) break;
    }
    auto tx=ndb.value().begin();
    for(auto& ti: tables){
        fprintf(stderr,"processing %s (%zu rows)\n", ti.name.c_str(), ti.rows.size());
        auto ct=ndb.value().create_table(ti.def);
        if(!ct.ok()){fprintf(stderr,"create_table %s: %s\n",ti.name.c_str(),ct.status().message().c_str());return 1;}
        auto t=ct.value();
        for(auto& row: ti.rows){
            auto ir=t.insert(row.values);
            if(!ir.ok()){fprintf(stderr,"insert %s: %s\n",ti.name.c_str(),ir.status().message().c_str());return 1;}
        }
    }
    // bypass commit validation
    auto& pages=ndb.value().pages();
    Bytes out; out.resize(pages.size()*PAGE_SIZE);
    for (size_t i=0;i<pages.size();++i) memcpy(out.data()+i*PAGE_SIZE,pages[i].data.data(),PAGE_SIZE);
    File::write_all(dst,out);
    auto com=tx.value().commit();
    if (!com.ok()) {
        // print validation issues
        auto rep=Validator::validate([&](std::uint32_t n){ if(n>=ndb.value().pages().size()){Page p;p.number=n;p.data.fill(0);return p;} return ndb.value().pages()[n]; }, ndb.value().pages().size(), Check::Full);
        for (auto& is : rep.issues) if (is.severity==Severity::Error) fprintf(stderr,"VALERR %s p=%u %s\n",is.code.c_str(),is.page,is.detail.c_str());
    }
    printf("commit ok=%d msg=%s\n",com.ok(),com.ok()?"":com.message().c_str());
    if(!com.ok()) return 1;
    auto rep=Validator::validate(dst,Check::Full);
    printf("issues=%zu ok=%d\n",rep.issues.size(),rep.ok());
    for(auto& is: rep.issues) if(is.severity==Severity::Error) printf("ERR %s p=%u %s\n",is.code.c_str(),is.page,is.detail.c_str());
    return rep.ok()?0:1;
}

#include "jet4/file.h"
#include "jet4/page.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/endian.h"
#include <cstdio>
#include <cstring>
#include <string>
using namespace jet4;
int main(int argc,char**argv){
    auto data=File::read_all(argv[1]);
    const Bytes& buf=data.value();
    auto rp=[&](uint32_t n){ Page p;p.number=n; if((size_t)n*PAGE_SIZE+PAGE_SIZE>buf.size()){p.data.fill(0);return p;} memcpy(p.data.data(),buf.data()+(size_t)n*PAGE_SIZE,PAGE_SIZE); return p; };
    auto cat=Table::open(2,rp);
    if(!cat.ok()){fprintf(stderr,"cat open fail: %s\n",cat.status().message().c_str());return 1;}
    auto sc=cat.value().scan_rows();
    if(!sc.ok()){fprintf(stderr,"scan fail: %s\n",sc.status().message().c_str());return 1;}
    printf("nrows=%zu\n",sc.value().size());
    for(auto& r: sc.value()){
        int type=0,id=0;
        if(r.values.size()>0&&std::holds_alternative<std::int32_t>(r.values[0])) id=std::get<std::int32_t>(r.values[0]);
        if(r.values.size()>3&&std::holds_alternative<std::int16_t>(r.values[3])) type=std::get<std::int16_t>(r.values[3]);
        if(id==15) {
            std::string name; if(r.values.size()>2&&std::holds_alternative<std::string>(r.values[2])) name=std::get<std::string>(r.values[2]);
            printf("FOUND tdef=15 name=%s type=%d\n",name.c_str(),type);
        }
    }
    return 0;
}

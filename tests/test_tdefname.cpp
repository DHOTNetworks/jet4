#include "jet4/file.h"
#include "jet4/page.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/endian.h"
#include <cstdio>
#include <cstring>
using namespace jet4;
int main(int argc,char**argv){
    int tdef=atoi(argv[2]);
    auto data=File::read_all(argv[1]);
    const Bytes& buf=data.value();
    auto rp=[&](uint32_t n){ Page p;p.number=n; if((size_t)n*PAGE_SIZE+PAGE_SIZE>buf.size()){p.data.fill(0);return p;} memcpy(p.data.data(),buf.data()+(size_t)n*PAGE_SIZE,PAGE_SIZE); return p; };
    auto td=parse_tdef(tdef,rp);
    if(!td.ok()){fprintf(stderr,"parse fail: %s\n",td.status().message().c_str());return 1;}
    printf("table name=%s cols=%zu\n",td.value().name.c_str(),td.value().columns.size());
    return 0;
}

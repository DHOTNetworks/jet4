#include "jet4/file.h"
#include "jet4/page.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/endian.h"
#include <cstdio>
#include <cstring>
using namespace jet4;
int main(int argc,char**argv){
    int pageno=atoi(argv[2]);
    auto data=File::read_all(argv[1]);
    const Bytes& buf=data.value();
    auto rp=[&](uint32_t n){ Page p;p.number=n; if((size_t)n*PAGE_SIZE+PAGE_SIZE>buf.size()){p.data.fill(0);return p;} memcpy(p.data.data(),buf.data()+(size_t)n*PAGE_SIZE,PAGE_SIZE); return p; };
    Page pg=rp(pageno);
    printf("page %d type=%u tdef=%u num_rows=%u\n",pageno,pg.type(),pg.tdef_page(),pg.num_rows());
    return 0;
}

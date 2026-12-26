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
    printf("page %d type=%u num_rows=%u free=%u tdef=%u\n",pageno,pg.type(),pg.num_rows(),pg.free_space(),pg.tdef_page());
    for(uint16_t i=0;i<pg.num_rows();i++){
        printf("  slot %u raw=%u (deleted=%d)\n",i,pg.slot_raw(i),pg.slot_raw(i)&0x8000);
    }
    return 0;
}
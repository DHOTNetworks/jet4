#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/usage_map.h"
#include "jet4/endian.h"
#include <cstdio>
#include <cstring>
using namespace jet4;
int main(int argc,char**argv){
    auto data=File::read_all(argv[1]);
    const Bytes& buf=data.value();
    auto rp=[&](uint32_t n){ Page p;p.number=n; if((size_t)n*PAGE_SIZE+PAGE_SIZE>buf.size()){p.data.fill(0);return p;} memcpy(p.data.data(),buf.data()+(size_t)n*PAGE_SIZE,PAGE_SIZE); return p; };
    Page p1=rp(1);
    auto gm=read_usage_map(p1,0,true);
    if(!gm.ok()){printf("map read fail: %s\n",gm.status().message().c_str());return 1;}
    printf("is_reference=%d map_pages=%zu start=%u bitmap=%zu\n", gm.value().is_reference, gm.value().map_pages.size(), gm.value().start_page, gm.value().bitmap.size());
    if(gm.value().is_reference){
        for(uint32_t mp: gm.value().map_pages){
            printf("map page %u: ",mp);
            int freebits=0;
            Page pg=rp(mp);
            for(int i=4;i<PAGE_SIZE;i++) for(int j=0;j<8;j++) if((pg.data[i]>>j)&1) freebits++;
            printf("freebits=%d\n",freebits);
            for(int i=0;i<8;i++) printf("%02x ",pg.data[4+i]); printf("\n");
        }
    }
    return 0;
}
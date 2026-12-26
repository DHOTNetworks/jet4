#include "jet4/database.h"
#include "jet4/allocator.h"
#include "jet4/usage_map.h"
#include "jet4/page.h"
#include <cstdio>
#include <string>
using namespace jet4;
int main(int argc,char**argv){
    std::string tmpl=argv[1];
    std::string out=argv[2];
    auto db=Database::create(out,tmpl);
    auto& pages=db.value().pages();
    GlobalAllocator alloc(pages);
    // allocate 32736 pages (fill first map page)
    for(int i=0;i<32736;i++){ auto r=alloc.allocate(); if(!r.ok()){fprintf(stderr,"alloc %d fail\n",i);break;} }
    // now allocate one more (should promote)
    auto r=alloc.allocate();
    fprintf(stderr,"alloc result ok=%d page=%u\n",r.ok(),r.ok()?r.value():0);
    // check map
    UsageMap m=read_usage_map(pages[1],0,true).value();
    fprintf(stderr,"map_pages=%zu\n",m.map_pages.size());
    for(uint32_t mp: m.map_pages) { fprintf(stderr,"  mp=%u firstbyte=%02x secondbyte=%02x\n",mp,pages[mp].data[4],pages[mp].data[5]); }
    auto com=db.value().commit();
    fprintf(stderr,"commit ok=%d\n",com.ok());
    return 0;
}

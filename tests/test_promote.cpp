#include "jet4/database.h"
#include "jet4/allocator.h"
#include <cstdio>
#include <string>
using namespace jet4;
int main(int argc,char**argv){
    std::string tmpl=argv[1];
    std::string out=argv[2];
    auto db=Database::create(out,tmpl);
    if(!db.ok()){fprintf(stderr,"create fail\n");return 1;}
    // force allocation of 520 pages via allocator directly
    auto& pages=db.value().pages();
    GlobalAllocator alloc(pages);
    for(int i=0;i<520;i++){
        auto r=alloc.allocate();
        if(!r.ok()){fprintf(stderr,"alloc %d fail: %s\n",i,r.status().message().c_str());break;}
    }
    auto com=db.value().commit();
    printf("commit ok=%d\n",com.ok());
    return 0;
}

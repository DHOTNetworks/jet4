#include "jet4/file.h"
#include "jet4/page.h"
#include <cstdio>
#include <cstring>
using namespace jet4;
int main(int argc,char**argv){
    int target_tdef=atoi(argv[2]);
    auto data=File::read_all(argv[1]);
    const Bytes& buf=data.value();
    size_t pc=buf.size()/PAGE_SIZE;
    for(size_t i=0;i<pc;i++){
        Page pg; pg.number=i;
        memcpy(pg.data.data(),buf.data()+i*PAGE_SIZE,PAGE_SIZE);
        if(pg.type()==0x01 && pg.tdef_page()==(uint32_t)target_tdef){
            printf("data page %zu (tdef=%u) num_rows=%u\n",i,pg.tdef_page(),pg.num_rows());
        }
    }
    return 0;
}

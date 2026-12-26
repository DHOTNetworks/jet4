#include "jet4/database.h"
#include "jet4/validator.h"
#include <cstdio>
#include <string>
using namespace jet4;
int main(int argc,char**argv){
    std::string tmpl=argv[1];
    std::string src=argv[2];
    std::string dst=argv[3];
    auto st = Database::compact(src,dst,tmpl);
    printf("compact status ok=%d msg=%s\n", st.ok(), st.ok()?"":st.message().c_str());
    if (!st.ok()) return 1;
    auto rep = Validator::validate(dst, Check::Full);
    printf("issues=%zu ok=%d\n", rep.issues.size(), rep.ok());
    return rep.ok()?0:1;
}
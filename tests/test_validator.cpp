#include "jet4/validator.h"
#include <cstdio>
int main(int argc, char** argv) {
    auto rep = jet4::Validator::validate(argv[1], jet4::Check::Full);
    printf("issues=%zu ok=%d\n", rep.issues.size(), rep.ok());
    for (auto& is : rep.issues) {
        printf("%s %s page=%u table=%s %s\n", (is.severity==jet4::Severity::Error?"ERROR":is.severity==jet4::Severity::Warning?"WARN":"INFO"), is.code.c_str(), is.page, is.table.c_str(), is.detail.c_str());
    }
    return rep.ok() ? 0 : 1;
}

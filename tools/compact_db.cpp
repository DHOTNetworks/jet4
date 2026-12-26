#include "jet4/database.h"
#include <cstdio>
int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: jet4_compact <src> <dst> <empty-template>\n");
        return 2;
    }
    auto status = jet4::Database::compact(argv[1], argv[2], argv[3]);
    if (!status.ok()) {
        std::fprintf(stderr, "compact: %s\n", status.message().c_str());
        return 1;
    }
    return 0;
}

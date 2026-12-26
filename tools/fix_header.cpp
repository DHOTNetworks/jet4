#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include <cstdio>
int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: jet4_fix_header <mdb>\n");
        return 2;
    }
    auto data = jet4::File::read_all(argv[1]);
    if (!data.ok()) {
        std::fprintf(stderr, "read: %s\n", data.status().message().c_str());
        return 1;
    }
    auto buffer = data.value();
    if (buffer.size() < jet4::HEADER_SIZE) return 1;
    auto header = jet4::read_header(buffer.data());
    header.reserved_124 = 0; // native value; nonzero breaks Jet/DAO open
    jet4::write_header(buffer.data(), header);
    auto status = jet4::File::write_all(argv[1], buffer);
    if (!status.ok()) {
        std::fprintf(stderr, "write: %s\n", status.message().c_str());
        return 1;
    }
    std::printf("pages=%zu reserved_124=%u\n", buffer.size() / jet4::PAGE_SIZE, header.reserved_124);
    return 0;
}

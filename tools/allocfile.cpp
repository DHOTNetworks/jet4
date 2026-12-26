#include "jet4/allocator.h"
#include "jet4/file.h"
#include "jet4/page.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace jet4;

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s <template.mdb> <out.mdb>\n", argv[0]); return 1; }
    auto data = File::read_all(argv[1]);
    if (!data.ok()) { std::fprintf(stderr, "read failed\n"); return 1; }
    const Bytes& buf = data.value();
    std::vector<Page> pages(buf.size() / PAGE_SIZE);
    for (size_t i = 0; i < pages.size(); ++i) {
        pages[i].number = (uint32_t)i;
        std::memcpy(pages[i].data.data(), buf.data() + i * PAGE_SIZE, PAGE_SIZE);
    }
    GlobalAllocator alloc(pages);
    for (int i = 0; i < 10; ++i) {
        auto r = alloc.allocate();
        if (!r.ok()) { std::fprintf(stderr, "alloc failed: %s\n", r.status().message().c_str()); return 1; }
    }
    // write pages
    Bytes out;
    out.resize(pages.size() * PAGE_SIZE);
    for (size_t i = 0; i < pages.size(); ++i) {
        std::memcpy(out.data() + i * PAGE_SIZE, pages[i].data.data(), PAGE_SIZE);
    }
    auto st = File::write_all(argv[2], out);
    if (!st.ok()) { std::fprintf(stderr, "write failed: %s\n", st.message().c_str()); return 1; }
    std::printf("wrote %zu pages to %s\n", pages.size(), argv[2]);
    return 0;
}

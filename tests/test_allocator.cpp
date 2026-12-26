#include "jet4/allocator.h"
#include "jet4/file.h"
#include "jet4/page.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace jet4;

int main(int argc, char** argv) {
    auto data = File::read_all(argv[1]);
    if (!data.ok()) return 1;
    const Bytes& buf = data.value();
    std::vector<Page> pages(buf.size() / PAGE_SIZE);
    for (size_t i = 0; i < pages.size(); ++i) {
        pages[i].number = (uint32_t)i;
        std::memcpy(pages[i].data.data(), buf.data() + i * PAGE_SIZE, PAGE_SIZE);
    }
    GlobalAllocator alloc(pages);
    // allocate 10 pages
    std::vector<uint32_t> allocated;
    for (int i = 0; i < 10; ++i) {
        auto r = alloc.allocate();
        assert(r.ok());
        allocated.push_back(r.value());
        assert(!alloc.is_free(r.value()));
    }
    // free one
    alloc.free_page(allocated.back());
    assert(alloc.is_free(allocated.back()));
    // reallocate should reuse? find_free scans from 2, may reuse freed page
    auto r2 = alloc.allocate();
    assert(r2.ok());
    printf("allocated=%zu free reused=%u PASS\n", allocated.size(), r2.value());
    return 0;
}

#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/endian.h"
#include "jet4/usage_map.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

using namespace jet4;

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <file>\n", argv[0]); return 1; }
    auto data = File::read_all(argv[1]);
    if (!data.ok()) { std::fprintf(stderr, "read failed\n"); return 1; }
    const Bytes& buf = data.value();
    assert(buf.size() % PAGE_SIZE == 0);

    DbHeader h = read_header(buf.data());
    assert(std::strncmp(h.signature, "Standard Jet DB", 15) == 0);
    assert(h.version == 1);
    assert(h.code_page == 1252);
    assert(h.encoding_key == 0);
    assert(h.sort_order == 0x00000409);

    // round-trip header
    Bytes copy = buf;
    DbHeader h2 = h;
    h2.reserved_124 = h.reserved_124;
    write_header(copy.data(), h2);
    DbHeader h3 = read_header(copy.data());
    assert(h3.version == h.version);
    assert(h3.code_page == h.code_page);
    assert(h3.sort_order == h.sort_order);
    // mask restored: bytes outside [24,152) unchanged
    for (std::size_t i = 0; i < 24; ++i) assert(copy[i] == buf[i]);
    for (std::size_t i = 152; i < 2048; ++i) assert(copy[i] == buf[i]);

    // page 1 global map
    Page p1{}; p1.number = 1;
    std::memcpy(p1.data.data(), buf.data() + PAGE_SIZE, PAGE_SIZE);
    assert(p1.type() == 0x01);
    assert(p1.constant() == 0x01);
    assert(p1.tdef_page() == 1);
    assert(p1.num_rows() == 2);

    auto gm = read_usage_map(p1, 0, true);
    assert(gm.ok());
    const UsageMap& m = gm.value();
    assert(!m.is_reference);
    assert(m.start_page == 0);
    assert(m.bitmap.size() == 2444);

    // count free
    std::uint64_t free = 0;
    for (std::uint8_t b : m.bitmap) for (int i = 0; i < 8; ++i) if ((b>>i)&1) ++free;
    // Data.002: 294 free
    std::printf("free=%llu (expect 294 for Data.002)\n", (unsigned long long)free);

    // row 1 reference
    std::uint16_t off1 = p1.slot_offset(1);
    std::uint16_t end1 = p1.slot_offset(0);
    assert(end1 > off1);
    assert(p1.data[off1] == 0x01);
    std::uint32_t ptr = read_u32_le(p1.data.data() + off1 + 1);
    assert(ptr != 0);

    std::printf("PASS\n");
    return 0;
}
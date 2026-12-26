#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/index.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

using namespace jet4;

static Page read_page(const Bytes& buf, std::uint32_t n) {
    Page p; p.number = n;
    if ((std::size_t)n * PAGE_SIZE + PAGE_SIZE > buf.size()) { p.data.fill(0); return p; }
    std::memcpy(p.data.data(), buf.data() + (std::size_t)n * PAGE_SIZE, PAGE_SIZE);
    return p;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <file>\n", argv[0]); return 1; }
    auto data = File::read_all(argv[1]);
    if (!data.ok()) return 1;
    const Bytes& buf = data.value();
    auto rp = [&](std::uint32_t n) { return read_page(buf, n); };
    auto cat = Table::open(2, rp);
    assert(cat.ok());
    auto rows = cat.value().scan_rows();
    assert(rows.ok());
    int indexes = 0;
    for (const auto& r : rows.value()) {
        int type=0, id=0;
        if (r.values.size()>0 && std::holds_alternative<std::int32_t>(r.values[0])) id=std::get<std::int32_t>(r.values[0]);
        if (r.values.size()>3 && std::holds_alternative<std::int16_t>(r.values[3])) type=std::get<std::int16_t>(r.values[3]);
        if (type != 1) continue;
        std::string name;
        if (r.values.size()>2 && std::holds_alternative<std::string>(r.values[2])) name=std::get<std::string>(r.values[2]);
        if (name.rfind("MSys", 0) == 0) continue;
        auto t = Table::open((std::uint32_t)id, rp);
        if (!t.ok()) continue;
        for (const auto& idx : t.value().def.indexes) {
            auto c = count_index_entries(idx.root_page, rp, (std::uint32_t)id);
            assert(c.ok());
            indexes++;
        }
    }
    std::printf("indexes=%d PASS\n", indexes);
    return 0;
}
#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include <cassert>
#include <cstdio>
#include <cstring>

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

    // MSysObjects TDEF on page 2
    auto t = Table::open(2, rp);
    assert(t.ok());
    std::printf("MSysObjects: rows=%u cols=%zu indexes=%zu\n",
        t.value().def.row_count, t.value().def.columns.size(), t.value().def.indexes.size());
    for (const auto& c : t.value().def.columns) {
        std::printf("  col %u type=0x%02x size=%u fixed_off=%u var_idx=%u flags=0x%02x ext=0x%02x name=[%s]\n",
            c.column_number, c.type, c.size, c.fixed_data_offset, c.variable_table_index, c.flags, c.ext_flags, c.name.c_str());
    }
    assert(t.value().def.columns.size() == 17);
    assert(t.value().def.indexes.size() == 2);
    assert(t.value().def.system_table == true);

    auto rows = t.value().scan_rows();
    assert(rows.ok());
    std::printf("scanned=%zu\n", rows.value().size());
    assert(rows.value().size() > 0);

    bool found_msdb = false;
    for (const auto& r : rows.value()) {
        if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) {
            if (std::get<std::string>(r.values[2]) == "MSysDb") { found_msdb = true; }
        }
    }
    assert(found_msdb);
    std::printf("PASS\n");
    return 0;
}
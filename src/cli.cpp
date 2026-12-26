#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/endian.h"
#include "jet4/usage_map.h"
#include "jet4/tdef.h"
#include "jet4/table.h"
#include "jet4/row.h"
#include "jet4/types.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

using namespace jet4;

static Page read_page(const Bytes& buf, std::uint32_t n) {
    Page p; p.number = n;
    if ((std::size_t)n * PAGE_SIZE + PAGE_SIZE > buf.size()) {
        // out of range: return an invalid page
        p.data.fill(0);
        return p;
    }
    std::memcpy(p.data.data(), buf.data() + (std::size_t)n * PAGE_SIZE, PAGE_SIZE);
    return p;
}

int main(int argc, char** argv) {
    const char* path = (argc >= 2) ? argv[1] : nullptr;
    const char* table_arg = (argc >= 3) ? argv[2] : nullptr;
    if (!path) { std::fprintf(stderr, "usage: %s <file.mdb> [table]\n", argv[0]); return 1; }
    auto data = File::read_all(path);
    if (!data.ok()) { std::fprintf(stderr, "read failed: %s\n", data.status().message().c_str()); return 1; }
    const Bytes& buf = data.value();
    if (buf.size() % PAGE_SIZE != 0) { std::fprintf(stderr, "file size not page-aligned\n"); return 1; }

    DbHeader h = read_header(buf.data());
    std::printf("pages=%zu version=%u codepage=%u sort_order=0x%08x\n",
        buf.size() / PAGE_SIZE, h.version, h.code_page, h.sort_order);

    auto rp = [&](std::uint32_t n) { return read_page(buf, n); };

    // If table name given, find TDEF page from catalog (MSysObjects, page 2)
    std::uint32_t target_tdef = 0;
    // (debug removed)

    auto cat = Table::open(2, rp);
    if (cat.ok()) {
        auto rows = cat.value().scan_rows();
        if (rows.ok()) {
            for (const auto& r : rows.value()) {
                // MSysObjects columns: 0 Id, 1 ParentId, 2 Name, 3 Type, ...
                std::string name;
                if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2]))
                    name = std::get<std::string>(r.values[2]);
                std::int32_t type = 0;
                if (r.values.size() > 3 && std::holds_alternative<std::int32_t>(r.values[3]))
                    type = std::get<std::int32_t>(r.values[3]);
                std::int32_t id = 0;
                if (r.values.size() > 0 && std::holds_alternative<std::int32_t>(r.values[0]))
                    id = std::get<std::int32_t>(r.values[0]);
                if (table_arg && name == table_arg) { target_tdef = (std::uint32_t)id; }
                if (!table_arg) {
                    std::printf("table: id=%d type=%d name=[%s] len=%zu\n", id, type, name.c_str(), name.size());
                    // (debug removed)
                }
            }
        }
    }

    if (table_arg) {
        if (target_tdef == 0) {
        std::fprintf(stderr, "table not found: %s. Available tables:\n", table_arg);
        auto cat2 = Table::open(2, rp);
        if (cat2.ok()) {
            auto r2 = cat2.value().scan_rows();
            if (r2.ok()) for (const auto& r : r2.value()) {
                std::string nm;
                if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2])) nm = std::get<std::string>(r.values[2]);
                std::fprintf(stderr, "  [%s]\n", nm.c_str());
            }
        }
        return 1;
    }
        auto t = Table::open(target_tdef, rp);
        if (!t.ok()) { std::fprintf(stderr, "open table failed: %s\n", t.status().message().c_str()); return 1; }
        std::printf("TDEF page=%u rows=%u cols=%zu indexes=%zu\n",
            target_tdef, t.value().def.row_count, t.value().def.columns.size(), t.value().def.indexes.size());
        for (const auto& c : t.value().def.columns) {
            std::printf("  col %u type=0x%02x size=%u fixed_off=%u var_idx=%u flags=0x%02x name=%s\n",
                c.column_number, c.type, c.size, c.fixed_data_offset, c.variable_table_index, c.flags, c.name.c_str());
        }
        auto rows = t.value().scan_rows();
        if (!rows.ok()) { std::fprintf(stderr, "scan failed: %s\n", rows.status().message().c_str()); return 1; }
        std::printf("scanned rows=%zu\n", rows.value().size());
        // print first 5 rows, first 6 columns
        for (std::size_t i = 0; i < rows.value().size() && i < 5; ++i) {
            const Row& r = rows.value()[i];
            std::printf("  row %zu:", i);
            for (std::size_t j = 0; j < r.values.size() && j < 6; ++j) {
                std::printf(" [");
                if (std::holds_alternative<std::monostate>(r.values[j])) std::printf("null");
                else if (std::holds_alternative<std::string>(r.values[j])) std::printf("%s", std::get<std::string>(r.values[j]).c_str());
                else if (std::holds_alternative<std::int32_t>(r.values[j])) std::printf("%d", std::get<std::int32_t>(r.values[j]));
                else if (std::holds_alternative<std::int16_t>(r.values[j])) std::printf("%d", std::get<std::int16_t>(r.values[j]));
                else if (std::holds_alternative<bool>(r.values[j])) std::printf("%s", std::get<bool>(r.values[j]) ? "true" : "false");
                else std::printf("?");
                std::printf("]");
            }
            std::printf("\n");
        }
    }
    return 0;
}
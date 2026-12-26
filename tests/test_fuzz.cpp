// Phase 7 mutation fuzzer (standalone, deterministic seed).
//
// Loads seed databases once, then per iteration applies seeded mutations
// (byte flips, field stomps, zero ranges, truncation/extension) and runs
// the read paths entirely in memory: Validator (Full), catalog scan, table
// scans (capped), one index audit and one LVAL audit on the first tables
// that parse.  Any crash, hang (bounded by construction: page-count loops
// are finite, tree walks depth-capped, chains cycle-checked), or
// unbounded allocation is a bug — run under timeout in run_fuzz.sh, and
// under ASAN/UBSAN via -DJET4_SANITIZE.
//
// Usage: jet4_test_fuzz <seed> <iters> <seedfile...>
#include "jet4/file.h"
#include "jet4/index.h"
#include "jet4/lval.h"
#include "jet4/page.h"
#include "jet4/table.h"
#include "jet4/validator.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace jet4;

namespace {

std::function<Page(std::uint32_t)> byte_reader(const std::vector<std::uint8_t>& buf) {
    return [&buf](std::uint32_t n) {
        Page p;
        p.number = n;
        const std::size_t off = static_cast<std::size_t>(n) * PAGE_SIZE;
        if (off + PAGE_SIZE <= buf.size())
            std::memcpy(p.data.data(), buf.data() + off, PAGE_SIZE);
        return p;
    };
}

void exercise(const std::vector<std::uint8_t>& buf) {
    auto rp = byte_reader(buf);
    const std::size_t pages = buf.size() / PAGE_SIZE;
    (void)Validator::validate(rp, pages, Check::Full);

    auto cat = Table::open(2, rp);
    if (!cat.ok()) return;
    ScanOptions opts;
    opts.salvage_stale_maps = false;
    TableCursor cur(cat.value(), opts);
    Row row;
    std::vector<Row> catalog_rows;
    while (catalog_rows.size() < 64) {
        auto n = cur.next(row);
        if (!n.ok() || !n.value()) break;
        catalog_rows.push_back(row);
    }
    int tables_audited = 0;
    for (const auto& crow : catalog_rows) {
        if (tables_audited >= 4) break;
        std::int32_t type = 0, id = 0;
        if (crow.values.size() > 0 && std::holds_alternative<std::int32_t>(crow.values[0]))
            id = std::get<std::int32_t>(crow.values[0]);
        if (crow.values.size() > 3 && std::holds_alternative<std::int16_t>(crow.values[3]))
            type = std::get<std::int16_t>(crow.values[3]);
        if (type != 1 || id <= 0) continue;
        auto t = Table::open(static_cast<std::uint32_t>(id), rp);
        if (!t.ok()) continue;
        ++tables_audited;
        TableCursor tc(t.value(), opts);
        std::size_t seen = 0;
        while (seen < 2000) {
            auto n = tc.next(row);
            if (!n.ok() || !n.value()) break;
            ++seen;
        }
        if (!t.value().def.indexes.empty()) {
            (void)audit_index(t.value(), t.value().def.indexes.front(), opts);
        }
        if (!t.value().def.lval_refs.empty()) {
            (void)audit_long_values(t.value(), opts);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <seed> <iters> <seedfile...>\n", argv[0]);
        return 2;
    }
    const unsigned seed = static_cast<unsigned>(std::atoi(argv[1]));
    const int iters = std::atoi(argv[2]);
    std::vector<std::vector<std::uint8_t>> seeds;
    for (int i = 3; i < argc; ++i) {
        auto data = File::read_all(argv[i]);
        if (!data.ok()) {
            std::fprintf(stderr, "seed %s: %s\n", argv[i], data.status().message().c_str());
            return 1;
        }
        Bytes buf = std::move(data.value());
        const std::size_t cap = 8u * 1024 * 1024; // bound per-iteration work
        if (buf.size() > cap) buf.resize(cap);
        std::printf("seed %s pages=%zu\n", argv[i], buf.size() / PAGE_SIZE);
        seeds.push_back(std::move(buf));
    }
    if (seeds.empty()) return 1;

    std::mt19937 rng(seed);
    for (int iter = 0; iter < iters; ++iter) {
        std::vector<std::uint8_t> buf = seeds[rng() % seeds.size()];
        if (buf.size() >= PAGE_SIZE) {
            const int mutations = 1 + static_cast<int>(rng() % 24);
            for (int m = 0; m < mutations; ++m) {
                const std::size_t pos = rng() % buf.size();
                switch (rng() % 5) {
                    case 0:
                        buf[pos] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
                        break;
                    case 1:
                        buf[pos] = static_cast<std::uint8_t>(rng());
                        break;
                    case 2: {
                        std::uint16_t v = static_cast<std::uint16_t>(rng());
                        if (pos + 2 <= buf.size()) std::memcpy(buf.data() + pos, &v, 2);
                        break;
                    }
                    case 3: {
                        std::uint32_t v = static_cast<std::uint32_t>(rng());
                        if (pos + 4 <= buf.size()) std::memcpy(buf.data() + pos, &v, 4);
                        break;
                    }
                    default: {
                        const std::size_t len = std::min<std::size_t>(rng() % 256, buf.size() - pos);
                        std::memset(buf.data() + pos, 0, len);
                        break;
                    }
                }
            }
            if (rng() % 8 == 0) {
                const std::size_t pages = 1 + rng() % (buf.size() / PAGE_SIZE);
                buf.resize(pages * PAGE_SIZE);
            } else if (rng() % 16 == 0) {
                buf.resize(buf.size() + PAGE_SIZE, 0);
            }
        }
        exercise(buf);
        if ((iter + 1) % 200 == 0) {
            std::printf("fuzz iter=%d\n", iter + 1);
            std::fflush(stdout);
        }
    }
    std::printf("fuzz done iters=%d seed=%u\n", iters, seed);
    return 0;
}

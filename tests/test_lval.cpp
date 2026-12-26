// Phase 5 long-value parity proof.
//
// Modes:
//   probes   <fixture.mdb>         COUNT/LVAL hash lines (diffed against
//                                  Jackcess LvalHashCheck) + AUDIT lines
//   writes   <fixture.mdb> <work>  copy fixture; delete one packed-group
//                                  row, grow/shrink memos, insert deep
//                                  chains, duplicate-key insert with a huge
//                                  memo (must not leak LVAL pages), clear a
//                                  table; commit and re-emit hash lines
//   auditall <file.mdb>            audit_long_values over every table with
//                                  long-value columns
#include "jet4/database.h"
#include "jet4/file.h"
#include "jet4/lval.h"
#include "jet4/types.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace jet4;

namespace {

// --- minimal SHA-256 (FIPS 180-4), test-only -------------------------------
struct Sha256 {
    std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                          0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::uint64_t len = 0;
    std::uint8_t buf[64] = {};
    std::size_t buflen = 0;
    static std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void block(const std::uint8_t* p) {
        static const std::uint32_t K[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (std::uint32_t(p[i*4]) << 24) | (std::uint32_t(p[i*4+1]) << 16) |
                   (std::uint32_t(p[i*4+2]) << 8) | std::uint32_t(p[i*4+3]);
        for (int i = 16; i < 64; ++i) {
            std::uint32_t s0 = rotr(w[i-15],7) ^ rotr(w[i-15],18) ^ (w[i-15] >> 3);
            std::uint32_t s1 = rotr(w[i-2],17) ^ rotr(w[i-2],19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        std::uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; ++i) {
            std::uint32_t S1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25);
            std::uint32_t ch = (e & f) ^ (~e & g);
            std::uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            std::uint32_t S0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22);
            std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            std::uint32_t t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    void update(const std::uint8_t* p, std::size_t n) {
        len += n;
        while (n) {
            std::size_t take = std::min(n, 64 - buflen);
            std::memcpy(buf + buflen, p, take);
            buflen += take; p += take; n -= take;
            if (buflen == 64) { block(buf); buflen = 0; }
        }
    }
    std::string finish() {
        std::uint64_t bits = len * 8;
        std::uint8_t pad = 0x80;
        update(&pad, 1);
        std::uint8_t zero = 0;
        while (buflen != 56) update(&zero, 1);
        std::uint8_t lb[8];
        for (int i = 0; i < 8; ++i) lb[i] = static_cast<std::uint8_t>(bits >> (56 - i*8));
        // feed length without counting it in `len` bookkeeping for padding
        for (int i = 0; i < 8; ++i) {
            buf[buflen++] = lb[i];
            if (buflen == 64) { block(buf); buflen = 0; }
        }
        static const char* hex = "0123456789abcdef";
        std::string out;
        for (int i = 0; i < 8; ++i)
            for (int s = 28; s >= 0; s -= 4) out.push_back(hex[(h[i] >> s) & 0xF]);
        return out;
    }
};

std::string sha256_hex(const std::uint8_t* p, std::size_t n) {
    Sha256 s;
    if (n) s.update(p, n);
    return s.finish();
}

std::string field_hash(const Value& v, bool is_memo) {
    if (std::holds_alternative<std::monostate>(v)) return "null";
    if (is_memo) {
        const std::string& str = std::get<std::string>(v);
        return std::to_string(str.size()) + ":" +
               sha256_hex(reinterpret_cast<const std::uint8_t*>(str.data()), str.size());
        // NOTE: std::string length is bytes; Java oracle hashes UTF-8 bytes
        // of the memo string, which is exactly the decoded std::string.
    }
    const auto& bytes = std::get<std::vector<std::uint8_t>>(v);
    return std::to_string(bytes.size()) + ":" + sha256_hex(bytes.data(), bytes.size());
}

bool print_hash_lines(Database& db) {
    auto t = db.table("T_memo");
    if (!t.ok()) { std::fprintf(stderr, "T_memo: %s\n", t.status().message().c_str()); return false; }
    auto rows = t.value().scan_rows();
    if (!rows.ok()) { std::fprintf(stderr, "scan: %s\n", rows.status().message().c_str()); return false; }
    const int id_ci = t.value().column_index("Id");
    const int memo_ci = t.value().column_index("Memo");
    const int ole_ci = t.value().column_index("Ole");
    if (id_ci < 0 || memo_ci < 0 || ole_ci < 0) return false;
    std::sort(rows.value().begin(), rows.value().end(), [&](const Row& a, const Row& b) {
        auto ida = std::get<std::int32_t>(a.values[static_cast<std::size_t>(id_ci)]);
        auto idb = std::get<std::int32_t>(b.values[static_cast<std::size_t>(id_ci)]);
        return ida < idb;
    });
    std::printf("COUNT T_memo %zu\n", rows.value().size());
    for (const auto& r : rows.value()) {
        auto id = std::get<std::int32_t>(r.values[static_cast<std::size_t>(id_ci)]);
        std::printf("LVAL %d memo=%s ole=%s\n", id,
                    field_hash(r.values[static_cast<std::size_t>(memo_ci)], true).c_str(),
                    field_hash(r.values[static_cast<std::size_t>(ole_ci)], false).c_str());
    }
    auto small = db.table("T_small");
    if (!small.ok()) return false;
    auto srows = small.value().scan_rows();
    if (!srows.ok()) return false;
    std::printf("COUNT T_small %zu\n", srows.value().size());
    return true;
}

bool print_audit(Database& db, const char* tname) {
    auto t = db.table(tname);
    if (!t.ok()) return false;
    auto audit = audit_long_values(t.value(), ScanOptions{});
    if (!audit.ok()) { std::fprintf(stderr, "audit %s: %s\n", tname, audit.status().message().c_str()); return false; }
    const auto& a = audit.value();
    std::printf("AUDIT %s values=%llu inline=%llu single=%llu chained=%llu referenced=%llu owned=%llu missing=%llu unref=%llu ownedfree=%llu err=%llu ok=%d\n",
                tname,
                static_cast<unsigned long long>(a.values),
                static_cast<unsigned long long>(a.inline_values),
                static_cast<unsigned long long>(a.single_page_values),
                static_cast<unsigned long long>(a.chained_values),
                static_cast<unsigned long long>(a.referenced_pages),
                static_cast<unsigned long long>(a.owned_pages),
                static_cast<unsigned long long>(a.missing_owned),
                static_cast<unsigned long long>(a.unreferenced_owned),
                static_cast<unsigned long long>(a.owned_free_pages),
                static_cast<unsigned long long>(a.decode_errors),
                a.ok() ? 1 : 0);
    return a.ok();
}

const Row* find_by_id(const std::vector<Row>& rows, const Table& t, std::int32_t id) {
    const int ci = t.column_index("Id");
    for (const auto& r : rows) {
        if (ci >= 0 && static_cast<std::size_t>(ci) < r.values.size() &&
            std::holds_alternative<std::int32_t>(r.values[static_cast<std::size_t>(ci)]) &&
            std::get<std::int32_t>(r.values[static_cast<std::size_t>(ci)]) == id)
            return &r;
    }
    return nullptr;
}

int mode_probes(const char* path) {
    OpenOptions opts;
    opts.read_only = true;
    auto db = Database::open(path, opts);
    if (!db.ok()) { std::fprintf(stderr, "open: %s\n", db.status().message().c_str()); return 1; }
    bool ok = print_hash_lines(db.value());
    ok = print_audit(db.value(), "T_memo") && ok;
    ok = print_audit(db.value(), "T_small") && ok;
    return ok ? 0 : 1;
}

int mode_writes(const char* src, const char* work) {
    auto data = File::read_all(src);
    if (!data.ok()) return 1;
    if (!File::write_all(work, data.value()).ok()) return 1;

    // Baseline unreferenced-owned count on the pristine fixture copy
    // (Jackcess-authored): engine writes must not increase it.
    std::uint64_t baseline_unref = 0;
    {
        auto opened = Database::open(work, OpenOptions{.read_only = true});
        if (!opened.ok()) return 1;
        auto t = opened.value().table("T_memo");
        if (!t.ok()) return 1;
        auto audit = audit_long_values(t.value(), ScanOptions{});
        if (!audit.ok()) return 1;
        baseline_unref = audit.value().unreferenced_owned;
        std::printf("WRITE baseline_unref %llu\n",
                    static_cast<unsigned long long>(baseline_unref));
    }

    auto opened = Database::open(work);
    if (!opened.ok()) return 1;
    Database& db = opened.value();
    auto tx = db.begin();
    if (!tx.ok()) return 1;
    bool ok = true;

    // Packing probe: the second 100-char memo must be appended to the
    // first one's LVAL page (owned + free-space maps), not a fresh page;
    // deleting it must leave the first value intact.
    auto referenced_pages_now = [&]() -> std::uint64_t {
        auto t = db.table("T_memo");
        if (!t.ok()) return UINT64_MAX;
        auto audit = audit_long_values(t.value(), ScanOptions{});
        if (!audit.ok()) return UINT64_MAX;
        return audit.value().referenced_pages;
    };
    {
        auto t = db.table("T_memo");
        if (!t.ok()) return 1;
        const int id_ci = t.value().column_index("Id");
        const int memo_ci = t.value().column_index("Memo");
        const int ole_ci = t.value().column_index("Ole");
        auto mk = [&](std::int32_t id, const std::string& memo) {
            std::vector<Value> vals(std::max({id_ci, memo_ci, ole_ci}) + 1, std::monostate{});
            vals[static_cast<std::size_t>(id_ci)] = Value{id};
            vals[static_cast<std::size_t>(memo_ci)] = Value{memo};
            return vals;
        };
        auto st1 = t.value().insert(mk(101, std::string(100, 'r')));
        std::printf("WRITE insert101 %s\n", st1.ok() ? "OK" : "FAIL");
        ok = ok && st1.ok();
        const std::uint64_t r1 = referenced_pages_now();
        auto t2 = db.table("T_memo");
        auto st2 = t2.value().insert(mk(102, std::string(100, 's')));
        std::printf("WRITE insert102 %s\n", st2.ok() ? "OK" : "FAIL");
        ok = ok && st2.ok();
        const std::uint64_t r2 = referenced_pages_now();
        const bool packed = (r1 != UINT64_MAX && r2 == r1);
        std::printf("WRITE pack102_reused_page %d\n", packed ? 1 : 0);
        ok = ok && packed;
        // Delete the packed row; 101 must survive (verified by hashes below).
        auto t3 = db.table("T_memo");
        auto rows = t3.value().scan_rows();
        if (!rows.ok()) return 1;
        const Row* cur = find_by_id(rows.value(), t3.value(), 102);
        if (!cur) return 1;
        auto ste = t3.value().erase(RowId{cur->page_number, cur->slot_index});
        std::printf("WRITE erase102 %s\n", ste.ok() ? "OK" : "FAIL");
        ok = ok && ste.ok();
    }

    // Delete one of the same-size memo rows (Ids 20..29).
    {
        auto t = db.table("T_memo");
        if (!t.ok()) return 1;
        auto rows = t.value().scan_rows();
        if (!rows.ok()) return 1;
        const Row* victim = find_by_id(rows.value(), t.value(), 25);
        if (!victim) return 1;
        auto st = t.value().erase(RowId{victim->page_number, victim->slot_index});
        std::printf("WRITE erase25 %s\n", st.ok() ? "OK" : "FAIL");
        ok = ok && st.ok();
    }
    // Grow Id5's memo (single-page -> chained), shrink Id7 (deep chain -> tiny).
    for (auto [id, memo] : {std::pair<std::int32_t, std::string>{5, std::string(5000, 'z')},
                            std::pair<std::int32_t, std::string>{7, "tiny"}}) {
        auto t = db.table("T_memo");
        if (!t.ok()) return 1;
        auto rows = t.value().scan_rows();
        if (!rows.ok()) return 1;
        const Row* cur = find_by_id(rows.value(), t.value(), id);
        if (!cur) return 1;
        std::vector<Value> vals = cur->values;
        const int memo_ci = t.value().column_index("Memo");
        vals[static_cast<std::size_t>(memo_ci)] = Value{memo};
        auto st = t.value().update(RowId{cur->page_number, cur->slot_index}, vals);
        std::printf("WRITE update%d %s\n", id, st.ok() ? "OK" : st.message().c_str());
        ok = ok && st.ok();
    }
    // Insert deep chains, then a duplicate-key insert carrying huge values
    // (its LVAL allocations must be rolled back, not leaked).
    {
        auto t = db.table("T_memo");
        if (!t.ok()) return 1;
        const int id_ci = t.value().column_index("Id");
        const int memo_ci = t.value().column_index("Memo");
        const int ole_ci = t.value().column_index("Ole");
        std::vector<Value> vals(std::max({id_ci, memo_ci, ole_ci}) + 1, std::monostate{});
        std::vector<std::uint8_t> ole(9000);
        for (std::size_t i = 0; i < ole.size(); ++i) ole[i] = static_cast<std::uint8_t>((i * 13) & 0xFF);
        vals[static_cast<std::size_t>(id_ci)] = Value{std::int32_t{100}};
        vals[static_cast<std::size_t>(memo_ci)] = Value{std::string(100000, 'q')};
        vals[static_cast<std::size_t>(ole_ci)] = Value{ole};
        auto st = t.value().insert(vals);
        std::printf("WRITE insert100 %s\n", st.ok() ? "OK" : st.status().message().c_str());
        ok = ok && st.ok();

        vals[static_cast<std::size_t>(id_ci)] = Value{std::int32_t{5}};
        vals[static_cast<std::size_t>(memo_ci)] = Value{std::string(50000, 'd')};
        vals[static_cast<std::size_t>(ole_ci)] = Value{std::vector<std::uint8_t>(5000, 0xAB)};
        auto dup = t.value().insert(vals);
        std::printf("WRITE insert_dup %s\n",
                    dup.ok() ? "OK" : (dup.status().code() == ErrorCode::DuplicateKey ? "DuplicateKey" : "ERROR"));
        ok = ok && !dup.ok() && dup.status().code() == ErrorCode::DuplicateKey;
    }
    // Clear the small table.
    {
        auto t = db.table("T_small");
        if (!t.ok()) return 1;
        auto st = t.value().clear();
        std::printf("WRITE clear_small %s\n", st.ok() ? "OK" : "FAIL");
        ok = ok && st.ok();
    }
    auto com = tx.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }

    auto reopened = Database::open(work, OpenOptions{.read_only = true});
    if (!reopened.ok()) return 1;
    Database& d2 = reopened.value();
    ok = print_hash_lines(d2) && ok;
    auto t = d2.table("T_memo");
    if (!t.ok()) return 1;
    auto audit = audit_long_values(t.value(), ScanOptions{});
    if (!audit.ok()) return 1;
    const bool unref_ok = audit.value().unreferenced_owned == baseline_unref;
    std::printf("WRITE unref_after_eq_baseline %d\n", unref_ok ? 1 : 0);
    std::printf("WRITE audit_ok %d\n", (audit.value().ok() && unref_ok) ? 1 : 0);
    ok = ok && unref_ok && audit.value().ok();
    return ok ? 0 : 1;
}

int mode_auditall(const char* path) {
    OpenOptions opts;
    opts.read_only = true;
    auto opened = Database::open(path, opts);
    if (!opened.ok()) { std::fprintf(stderr, "open: %s\n", opened.status().message().c_str()); return 1; }
    Database& db = opened.value();
    auto tables = db.tables();
    if (!tables.ok()) return 1;
    std::uint64_t n = 0, bad = 0, referenced = 0, owned = 0, missing = 0, unref = 0, errors = 0;
    for (const auto& info : tables.value()) {
        if (info.def.lval_refs.empty()) continue;
        auto t = db.table(info.object.name);
        if (!t.ok()) continue;
        auto audit = audit_long_values(t.value(), ScanOptions{});
        ++n;
        if (!audit.ok() || !audit.value().ok()) {
            ++bad;
            if (bad <= 20)
                std::fprintf(stderr, "AUDITFAIL %s referenced=%llu owned=%llu missing=%llu unref=%llu err=%llu\n",
                             info.object.name.c_str(),
                             static_cast<unsigned long long>(audit.ok() ? audit.value().referenced_pages : 0),
                             static_cast<unsigned long long>(audit.ok() ? audit.value().owned_pages : 0),
                             static_cast<unsigned long long>(audit.ok() ? audit.value().missing_owned : 0),
                             static_cast<unsigned long long>(audit.ok() ? audit.value().unreferenced_owned : 0),
                             static_cast<unsigned long long>(audit.ok() ? audit.value().decode_errors : 0));
            continue;
        }
        referenced += audit.value().referenced_pages;
        owned += audit.value().owned_pages;
        missing += audit.value().missing_owned;
        unref += audit.value().unreferenced_owned;
        errors += audit.value().decode_errors;
    }
    std::printf("AUDITALL tables=%llu bad=%llu referenced=%llu owned=%llu missing=%llu unref=%llu errors=%llu\n",
                static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(bad),
                static_cast<unsigned long long>(referenced),
                static_cast<unsigned long long>(owned),
                static_cast<unsigned long long>(missing),
                static_cast<unsigned long long>(unref),
                static_cast<unsigned long long>(errors));
    return bad == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s probes <file> | writes <src> <work> | auditall <file>\n", argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "probes" && argc == 3) return mode_probes(argv[2]);
    if (mode == "writes" && argc == 4) return mode_writes(argv[2], argv[3]);
    if (mode == "auditall" && argc == 3) return mode_auditall(argv[2]);
    std::fprintf(stderr, "usage: %s probes <file> | writes <src> <work> | auditall <file>\n", argv[0]);
    return 2;
}

// Phase 6 write/transaction parity proofs.
//
// Modes:
//   probes     <fixture.mdb>        AUTO/CONS/UPD lines (diff vs WriteCheck)
//   writes     <fixture.mdb> <work> autonumber allocation/adjust/restore/
//                                   rollback-gap, Required/AllowZeroLength
//                                   constraints, update shrink/grow/equal/
//                                   overflow-repoint with stable RowIds
//   fuzz       <template> <work> <seed> <ops>
//                                   seeded insert/update/erase/clear loop
//                                   with model checking + audits + commits
//   atomicfail <src> <dir>        commit into a read-only directory fails
//                                   and leaves the file byte-identical
//   crashchild <work.mdb>         loop of insert+commit (used by parent)
//   crashparent <src> <work> <iters>  SIGKILL commit loops at varied delays;
//                                   the file must always open + validate
#include "jet4/database.h"
#include "jet4/file.h"
#include "jet4/index.h"
#include "jet4/lval.h"
#include "jet4/types.h"
#include "jet4/validator.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <string>
#include <vector>
#ifndef _WIN32
#include <csignal>
#include <filesystem>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace jet4;

namespace {

// --- minimal SHA-256 (test-only, FIPS 180-4) -------------------------------
struct Sha256 {
    std::uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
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
        for (int i = 0; i < 16; ++i) w[i] = (std::uint32_t(p[i*4])<<24)|(std::uint32_t(p[i*4+1])<<16)|(std::uint32_t(p[i*4+2])<<8)|std::uint32_t(p[i*4+3]);
        for (int i = 16; i < 64; ++i) {
            std::uint32_t s0 = rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3);
            std::uint32_t s1 = rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10);
            w[i] = w[i-16]+s0+w[i-7]+s1;
        }
        std::uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; ++i) {
            std::uint32_t S1 = rotr(e,6)^rotr(e,11)^rotr(e,25);
            std::uint32_t ch = (e&f)^(~e&g);
            std::uint32_t t1 = hh+S1+ch+K[i]+w[i];
            std::uint32_t S0 = rotr(a,2)^rotr(a,13)^rotr(a,22);
            std::uint32_t maj = (a&b)^(a&c)^(b&c);
            std::uint32_t t2 = S0+maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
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
        for (int i = 0; i < 8; ++i) {
            buf[buflen++] = static_cast<std::uint8_t>(bits >> (56 - i * 8));
            if (buflen == 64) { block(buf); buflen = 0; }
        }
        static const char* hex = "0123456789abcdef";
        std::string out;
        for (int i = 0; i < 8; ++i) for (int s = 28; s >= 0; s -= 4) out.push_back(hex[(h[i] >> s) & 0xF]);
        return out;
    }
};

std::string text_hash(const Value& v) {
    if (std::holds_alternative<std::monostate>(v)) return "null";
    const std::string& s = std::get<std::string>(v);
    Sha256 h;
    if (!s.empty()) h.update(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    return std::to_string(s.size()) + ":" + h.finish();
}

std::int32_t id_of(const Row& r, const Table& t) {
    const int ci = t.column_index("Id");
    return std::get<std::int32_t>(r.values[static_cast<std::size_t>(ci)]);
}

bool print_blocks(Database& db) {
    auto sorted_rows = [&](const char* name) -> std::vector<Row> {
        auto t = db.table(name);
        if (!t.ok()) return {};
        auto rows = t.value().scan_rows();
        if (!rows.ok()) return {};
        Table& tt = t.value();
        std::sort(rows.value().begin(), rows.value().end(), [&](const Row& a, const Row& b) {
            return id_of(a, tt) < id_of(b, tt);
        });
        return rows.value();
    };
    {
        auto t = db.table("T_auto");
        if (!t.ok()) return false;
        const int li = t.value().column_index("Label");
        for (const auto& r : sorted_rows("T_auto"))
            std::printf("AUTO %d %s\n", id_of(r, t.value()),
                        std::get<std::string>(r.values[static_cast<std::size_t>(li)]).c_str());
    }
    {
        auto t = db.table("T_cons");
        if (!t.ok()) return false;
        const int rq = t.value().column_index("Req"), op = t.value().column_index("Opt"), mm = t.value().column_index("Memo");
        for (const auto& r : sorted_rows("T_cons"))
            std::printf("CONS %d req=%s opt=%s memo=%s\n", id_of(r, t.value()),
                        text_hash(r.values[static_cast<std::size_t>(rq)]).c_str(),
                        text_hash(r.values[static_cast<std::size_t>(op)]).c_str(),
                        text_hash(r.values[static_cast<std::size_t>(mm)]).c_str());
    }
    {
        auto t = db.table("T_upd");
        if (!t.ok()) return false;
        const int nm = t.value().column_index("Name"), vl = t.value().column_index("Val"), mm = t.value().column_index("Memo");
        for (const auto& r : sorted_rows("T_upd"))
            std::printf("UPD %d name=%s val=%lld memo=%s\n", id_of(r, t.value()),
                        text_hash(r.values[static_cast<std::size_t>(nm)]).c_str(),
                        static_cast<long long>(std::get<std::int32_t>(r.values[static_cast<std::size_t>(vl)])),
                        text_hash(r.values[static_cast<std::size_t>(mm)]).c_str());
    }
    return true;
}

std::vector<Value> make_vals(const Table& t,
                             const std::vector<std::pair<std::string, Value>>& fields) {
    std::size_t n = 0;
    for (const auto& c : t.def.columns) n = std::max(n, static_cast<std::size_t>(c.column_number) + 1);
    std::vector<Value> vals(n, std::monostate{});
    for (const auto& [name, v] : fields) {
        const int ci = t.column_index(name);
        if (ci >= 0) vals[static_cast<std::size_t>(ci)] = v;
    }
    return vals;
}

bool find_row(Database& db, const std::string& tname, std::int32_t id, Row& out) {
    auto t = db.table(tname);
    if (!t.ok()) return false;
    auto rows = t.value().scan_rows();
    if (!rows.ok()) return false;
    for (const auto& r : rows.value())
        if (id_of(r, t.value()) == id) { out = r; return true; }
    return false;
}

std::int32_t label_id(Database& db, const std::string& label) {
    auto t = db.table("T_auto");
    if (!t.ok()) return -999;
    auto rows = t.value().scan_rows();
    if (!rows.ok()) return -999;
    const int li = t.value().column_index("Label");
    for (const auto& r : rows.value()) {
        const auto& v = r.values[static_cast<std::size_t>(li)];
        if (std::holds_alternative<std::string>(v) && std::get<std::string>(v) == label)
            return id_of(r, t.value());
    }
    return -999;
}

int mode_probes(const char* path) {
    auto db = Database::open(path, OpenOptions{.read_only = true});
    if (!db.ok()) { std::fprintf(stderr, "open: %s\n", db.status().message().c_str()); return 1; }
    return print_blocks(db.value()) ? 0 : 1;
}

int mode_writes(const char* src, const char* work) {
    auto data = File::read_all(src);
    if (!data.ok()) return 1;
    if (!File::write_all(work, data.value()).ok()) return 1;
    auto opened = Database::open(work);
    if (!opened.ok()) { std::fprintf(stderr, "open: %s\n", opened.status().message().c_str()); return 1; }
    Database& db = opened.value();
    bool ok = true;
    auto note = [&](const char* fmt_value, const Result<RowId>& st) {
        std::printf("%s %s\n", fmt_value, st.ok() ? "OK" : st.status().message().c_str());
        return st.ok();
    };

    // --- autonumber: allocate, explicit adjust, failed-add restore ---
    {
        auto tx = db.begin();
        if (!tx.ok()) return 1;
        auto t = db.table("T_auto");
        if (!t.ok()) return 1;
        ok = note("WRITE auto_insert_d", t.value().insert(make_vals(t.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("d")}}}))) && ok;
        std::printf("WRITE auto_d_id %d\n", label_id(db, "d"));
        ok = ok && label_id(db, "d") == 4;
        ok = note("WRITE auto_explicit100", t.value().insert(make_vals(t.value(), {{"Id", Value{std::int32_t{100}}}, {"Label", Value{std::string("e")}}}))) && ok;
        ok = note("WRITE auto_insert_f", t.value().insert(make_vals(t.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("f")}}}))) && ok;
        std::printf("WRITE auto_f_id %d\n", label_id(db, "f"));
        ok = ok && label_id(db, "f") == 101;
        ok = note("WRITE auto_explicit50", t.value().insert(make_vals(t.value(), {{"Id", Value{std::int32_t{50}}}, {"Label", Value{std::string("g")}}}))) && ok;
        ok = note("WRITE auto_insert_h", t.value().insert(make_vals(t.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("h")}}}))) && ok;
        std::printf("WRITE auto_h_id %d\n", label_id(db, "h"));
        ok = ok && label_id(db, "h") == 102;
        auto dup = t.value().insert(make_vals(t.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("a")}}}));
        std::printf("WRITE auto_dup_label %s\n", !dup.ok() && dup.status().code() == ErrorCode::DuplicateKey ? "DuplicateKey" : "OTHER");
        ok = ok && !dup.ok() && dup.status().code() == ErrorCode::DuplicateKey;
        ok = note("WRITE auto_insert_i", t.value().insert(make_vals(t.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("i")}}}))) && ok;
        std::printf("WRITE auto_i_id %d\n", label_id(db, "i"));
        ok = ok && label_id(db, "i") == 103; // failed allocation restored, then reused
        auto com = tx.value().commit();
        if (!com.ok()) { std::fprintf(stderr, "commit A: %s\n", com.message().c_str()); return 1; }
    }
    // --- autonumber: rollback leaves a gap (never reuse in-session) ---
    {
        auto tx = db.begin();
        if (!tx.ok()) return 1;
        auto t = db.table("T_auto");
        if (!t.ok()) return 1;
        auto st = t.value().insert(make_vals(t.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("tmp")}}}));
        ok = ok && note("WRITE auto_tmp_insert", st);
        auto rb = tx.value().rollback();
        ok = ok && rb.ok();
        auto tx2 = db.begin();
        if (!tx2.ok()) return 1;
        auto t2 = db.table("T_auto");
        ok = ok && note("WRITE auto_insert_j", t2.value().insert(make_vals(t2.value(), {{"Id", Value{std::monostate{}}}, {"Label", Value{std::string("j")}}})));
        std::printf("WRITE auto_j_id %d\n", label_id(db, "j"));
        ok = ok && label_id(db, "j") == 105; // 104 was consumed by the rolled-back tx
        auto com = tx2.value().commit();
        if (!com.ok()) { std::fprintf(stderr, "commit B: %s\n", com.message().c_str()); return 1; }
    }
    // --- column constraints ---
    {
        auto tx = db.begin();
        if (!tx.ok()) return 1;
        auto t = db.table("T_cons");
        if (!t.ok()) return 1;
        auto expect_invalid = [&](const char* label, const std::vector<Value>& vals) {
            auto st = t.value().insert(vals);
            const bool is_invalid = !st.ok() && st.status().code() == ErrorCode::InvalidArgument;
            std::printf("%s %s\n", label, is_invalid ? "InvalidArgument" : (st.ok() ? "OK" : "OTHER"));
            return is_invalid;
        };
        ok = expect_invalid("WRITE cons_req_null", make_vals(t.value(), {{"Id", Value{std::int32_t{10}}}, {"Req", Value{std::monostate{}}}, {"Opt", Value{std::string("o")}}})) && ok;
        ok = expect_invalid("WRITE cons_req_empty", make_vals(t.value(), {{"Id", Value{std::int32_t{11}}}, {"Req", Value{std::string("")}}, {"Opt", Value{std::string("o")}}})) && ok;
        ok = expect_invalid("WRITE cons_memo_empty", make_vals(t.value(), {{"Id", Value{std::int32_t{12}}}, {"Req", Value{std::string("ok")}}, {"Memo", Value{std::string("")}}})) && ok;
        auto st = t.value().insert(make_vals(t.value(), {{"Id", Value{std::int32_t{13}}}, {"Req", Value{std::string("ok2")}}, {"Opt", Value{std::string("")}}, {"Memo", Value{std::string("m")}}}));
        std::printf("WRITE cons_ok %s\n", st.ok() ? "OK" : "FAIL");
        ok = ok && st.ok();
        auto com = tx.value().commit();
        if (!com.ok()) { std::fprintf(stderr, "commit C: %s\n", com.message().c_str()); return 1; }
    }
    // --- updates: shrink / grow / shrink-overflowed / memo shrink / equal ---
    {
        auto tx = db.begin();
        if (!tx.ok()) return 1;
        auto do_update = [&](std::int32_t id,
                             const std::vector<std::pair<std::string, Value>>& changes,
                             const char* label) -> bool {
            Row cur;
            if (!find_row(db, "T_upd", id, cur)) { std::printf("%s FAIL no-row\n", label); return false; }
            const RowId before{cur.page_number, cur.slot_index};
            auto t = db.table("T_upd");
            if (!t.ok()) return false;
            std::vector<Value> vals = cur.values;
            for (const auto& [name, v] : changes) {
                const int ci = t.value().column_index(name);
                if (ci >= 0) vals[static_cast<std::size_t>(ci)] = v;
            }
            auto st = t.value().update(before, vals);
            if (!st.ok()) { std::printf("%s FAIL %s\n", label, st.message().c_str()); return false; }
            Row after;
            const bool found = find_row(db, "T_upd", id, after);
            const bool same = found && after.page_number == before.page && after.slot_index == before.row;
            std::printf("%s same_rowid=%d\n", label, same ? 1 : 0);
            return same;
        };
        ok = do_update(1, {{"Name", Value{std::string(10, 'b')}}}, "WRITE upd1_shrink") && ok;
        ok = do_update(2, {{"Name", Value{std::string(250, 'g')}}}, "WRITE upd2_grow") && ok;
        ok = do_update(2, {{"Name", Value{std::string("tiny")}}}, "WRITE upd3_shrink_overflowed") && ok;
        ok = do_update(2, {{"Name", Value{std::string(200, 'h')}}}, "WRITE upd4_regrow") && ok;
        ok = do_update(3, {{"Memo", Value{std::string(100, 'N')}}}, "WRITE upd5_memo_shrink") && ok;
        ok = do_update(4, {{"Name", Value{std::string("EQSIZE12CH")}}, {"Val", Value{std::int32_t{41}}}}, "WRITE upd6_equal") && ok;
        // Duplicate-key update must fail and leave the row intact.
        Row cur4;
        if (!find_row(db, "T_upd", 4, cur4)) return 1;
        {
            auto t = db.table("T_upd");
            std::vector<Value> vals = cur4.values;
            const int id_ci = t.value().column_index("Id");
            vals[static_cast<std::size_t>(id_ci)] = Value{std::int32_t{1}};
            auto st = t.value().update(RowId{cur4.page_number, cur4.slot_index}, vals);
            std::printf("WRITE upd7_dup %s\n", !st.ok() && st.code() == ErrorCode::DuplicateKey ? "DuplicateKey" : "OTHER");
            ok = ok && !st.ok() && st.code() == ErrorCode::DuplicateKey;
        }
        auto com = tx.value().commit();
        if (!com.ok()) { std::fprintf(stderr, "commit D: %s\n", com.message().c_str()); return 1; }
    }

    auto reopened = Database::open(work, OpenOptions{.read_only = true});
    if (!reopened.ok()) return 1;
    ok = print_blocks(reopened.value()) && ok;
    {
        auto t = reopened.value().table("T_upd");
        if (!t.ok()) return 1;
        bool audits_ok = true;
        for (const auto& idx : t.value().def.indexes) {
            auto a = audit_index(t.value(), idx, ScanOptions{});
            audits_ok = audits_ok && a.ok() && a.value().ok();
        }
        auto la = audit_long_values(t.value(), ScanOptions{});
        audits_ok = audits_ok && la.ok() && la.value().ok();
        std::printf("WRITE audits_ok %d\n", audits_ok ? 1 : 0);
        ok = ok && audits_ok;
    }
    return ok ? 0 : 1;
}

// --- fuzz -------------------------------------------------------------------
ColumnDef fuzz_col(const std::string& name, std::uint16_t num, std::uint16_t type,
                   std::uint16_t size, std::uint8_t flags, bool fixed,
                   std::uint16_t var_idx, std::uint16_t fixed_off) {
    ColumnDef c;
    c.name = name;
    c.column_number = num;
    c.type = type;
    c.size = size;
    c.flags = flags;
    c.fixed = fixed;
    c.variable_table_index = var_idx;
    c.fixed_data_offset = fixed_off;
    c.precision_scale_or_sort = 0x409;
    return c;
}

IndexDef fuzz_index(std::uint32_t phys, const std::string& name, std::uint16_t col,
                    bool unique, bool pk, bool desc) {
    IndexDef idx;
    idx.physical_index_number = phys;
    idx.name = name;
    idx.column_numbers = {col};
    idx.descending = {desc};
    idx.num_columns = 1;
    idx.unique = unique;
    idx.primary_key = pk;
    return idx;
}

int mode_fuzz(const char* tmpl, const char* work, unsigned seed, int ops) {
    std::mt19937 rng(seed);
    auto random_text = [&](std::size_t maxlen) {
        std::size_t n = rng() % (maxlen + 1);
        std::string s;
        s.reserve(n);
        for (std::size_t i = 0; i < n; ++i) s.push_back(static_cast<char>('a' + rng() % 26));
        return s;
    };
    auto created = Database::create(work, tmpl);
    if (!created.ok()) { std::fprintf(stderr, "create: %s\n", created.status().message().c_str()); return 1; }
    std::optional<Database> db = std::move(created.value());

    struct LiveRow { RowId id; std::int32_t idval; };
    std::vector<LiveRow> live;
    struct PlainRow { RowId id; std::int32_t idval; };
    std::vector<PlainRow> plain;
    std::set<std::int32_t> live_ids;
    int commits = 0;

    auto setup_tables = [&]() -> bool {
        TableDef td;
        td.name = "T_fuzz";
        td.max_columns = 4;
        td.num_variable_columns = 2;
        td.columns = {
            fuzz_col("Id", 0, 0x04, 4, 0x07, true, 0, 0),
            fuzz_col("Name", 1, 0x0A, 510, 0x02, false, 0, 0),
            fuzz_col("Val", 2, 0x04, 4, 0x03, true, 0, 4),
            fuzz_col("Memo", 3, 0x0C, 255, 0x02, false, 1, 0),
        };
        td.indexes = {
            fuzz_index(0, "IX_Id", 0, true, true, false),
            fuzz_index(1, "IX_Name", 1, false, false, false),
            fuzz_index(2, "IX_Val", 2, false, false, true),
        };
        if (!db->create_table(td).ok()) return false;
        TableDef pd;
        pd.name = "T_plain";
        pd.max_columns = 4;
        pd.num_variable_columns = 3;
        pd.columns = {
            fuzz_col("Id", 0, 0x04, 4, 0x03, true, 0, 0),
            fuzz_col("A", 1, 0x0A, 510, 0x02, false, 0, 0),
            fuzz_col("B", 2, 0x0A, 510, 0x02, false, 1, 0),
            fuzz_col("C", 3, 0x0A, 510, 0x02, false, 2, 0),
        };
        pd.indexes = {fuzz_index(0, "IX_Id", 0, false, false, false)};
        return db->create_table(pd).ok();
    };

    auto audit_now = [&]() -> bool {
        auto t = db->table("T_fuzz");
        if (!t.ok()) return false;
        auto rows = t.value().scan_rows();
        if (!rows.ok() || rows.value().size() != live.size()) return false;
        for (const auto& idx : t.value().def.indexes) {
            auto a = audit_index(t.value(), idx, ScanOptions{});
            if (!a.ok() || !a.value().ok()) return false;
        }
        auto la = audit_long_values(t.value(), ScanOptions{});
        return la.ok() && la.value().ok();
    };

    auto tx = db->begin();
    if (!tx.ok()) return 1;
    Transaction* txp = &tx.value();
    if (!setup_tables()) { std::fprintf(stderr, "setup tables failed\n"); return 1; }

    const std::size_t memo_choices[] = {0, 3, 80, 400, 5000};
    for (int op = 0; op < ops; ++op) {
        const int roll = static_cast<int>(rng() % 100);
        if (roll < 35) {
            // insert into T_fuzz (autonumber or explicit)
            auto t = db->table("T_fuzz");
            if (!t.ok()) return 1;
            const bool explicit_id = (rng() % 4 == 0);
            const std::int32_t want_id = 1 + static_cast<std::int32_t>(rng() % 400);
            auto vals = make_vals(t.value(), {
                {"Id", explicit_id ? Value{want_id} : Value{std::monostate{}}},
                {"Name", Value{random_text(120)}},
                {"Val", Value{static_cast<std::int32_t>(rng() % 1000)}},
                {"Memo", Value{random_text(memo_choices[rng() % 5])}},
            });
            auto st = t.value().insert(vals);
            const bool dup = explicit_id && live_ids.count(want_id) > 0;
            if (dup) {
                if (st.ok() || st.status().code() != ErrorCode::DuplicateKey) {
                    std::fprintf(stderr, "fuzz op %d: expected DuplicateKey, got %s\n", op, st.ok() ? "OK" : st.status().message().c_str());
                    return 1;
                }
            } else {
                if (!st.ok()) { std::fprintf(stderr, "fuzz op %d: insert failed: %s\n", op, st.status().message().c_str()); return 1; }
                // Recover the assigned id by scanning for the returned RowId.
                auto rows = t.value().scan_rows();
                bool found = false;
                for (const auto& r : rows.value()) {
                    if (r.page_number == st.value().page && r.slot_index == st.value().row) {
                        live.push_back({st.value(), id_of(r, t.value())});
                        live_ids.insert(id_of(r, t.value()));
                        found = true;
                        break;
                    }
                }
                if (!found) { std::fprintf(stderr, "fuzz op %d: inserted row not found\n", op); return 1; }
            }
        } else if (roll < 60 && !live.empty()) {
            const std::size_t i = rng() % live.size();
            Row cur;
            if (!find_row(*db, "T_fuzz", live[i].idval, cur)) { std::fprintf(stderr, "fuzz op %d: update row missing\n", op); return 1; }
            auto t = db->table("T_fuzz");
            std::vector<Value> vals = cur.values;
            const int name_ci = t.value().column_index("Name");
            const int val_ci = t.value().column_index("Val");
            const int memo_ci = t.value().column_index("Memo");
            vals[static_cast<std::size_t>(name_ci)] = Value{random_text(300)};
            vals[static_cast<std::size_t>(val_ci)] = Value{static_cast<std::int32_t>(rng() % 1000)};
            vals[static_cast<std::size_t>(memo_ci)] = Value{random_text(memo_choices[rng() % 5])};
            auto st = t.value().update(RowId{cur.page_number, cur.slot_index}, vals);
            if (!st.ok()) { std::fprintf(stderr, "fuzz op %d: update failed: %s\n", op, st.message().c_str()); return 1; }
            Row after;
            if (!find_row(*db, "T_fuzz", live[i].idval, after) ||
                after.page_number != live[i].id.page || after.slot_index != live[i].id.row) {
                std::fprintf(stderr, "fuzz op %d: update moved RowId\n", op);
                return 1;
            }
        } else if (roll < 75 && !live.empty()) {
            const std::size_t i = rng() % live.size();
            auto t = db->table("T_fuzz");
            auto st = t.value().erase(live[i].id);
            if (!st.ok()) { std::fprintf(stderr, "fuzz op %d: erase failed: %s\n", op, st.message().c_str()); return 1; }
            live_ids.erase(live[i].idval);
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(i));
        } else if (roll < 78 && live.size() > 80) {
            auto t = db->table("T_fuzz");
            auto st = t.value().clear();
            if (!st.ok()) { std::fprintf(stderr, "fuzz op %d: clear failed: %s\n", op, st.message().c_str()); return 1; }
            live.clear();
            live_ids.clear();
        } else {
            // T_plain big-row insert/update/erase.
            const int sub = static_cast<int>(rng() % 3);
            auto t = db->table("T_plain");
            if (!t.ok()) return 1;
            if (sub == 0 || plain.empty()) {
                const std::int32_t idval = 1 + static_cast<std::int32_t>(rng() % 100000);
                auto vals = make_vals(t.value(), {
                    {"Id", Value{idval}},
                    {"A", Value{random_text(400)}},
                    {"B", Value{random_text(400)}},
                    {"C", Value{random_text(400)}},
                });
                auto st = t.value().insert(vals);
                if (st.ok()) plain.push_back({st.value(), idval});
                else if (st.status().code() != ErrorCode::RowTooLarge) {
                    std::fprintf(stderr, "fuzz op %d: plain insert: %s\n", op, st.status().message().c_str());
                    return 1;
                }
            } else if (sub == 1) {
                const std::size_t i = rng() % plain.size();
                Row cur;
                if (!find_row(*db, "T_plain", plain[i].idval, cur)) return 1;
                std::vector<Value> vals = cur.values;
                const int a_ci = t.value().column_index("A");
                vals[static_cast<std::size_t>(a_ci)] = Value{random_text(400)};
                auto st = t.value().update(RowId{cur.page_number, cur.slot_index}, vals);
                if (!st.ok() && st.code() != ErrorCode::RowTooLarge) {
                    std::fprintf(stderr, "fuzz op %d: plain update: %s\n", op, st.message().c_str());
                    return 1;
                }
            } else {
                const std::size_t i = rng() % plain.size();
                auto st = t.value().erase(plain[i].id);
                if (!st.ok()) { std::fprintf(stderr, "fuzz op %d: plain erase: %s\n", op, st.message().c_str()); return 1; }
                plain.erase(plain.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
        if ((op + 1) % 20 == 0 && !audit_now()) {
            std::fprintf(stderr, "fuzz op %d: audit failed\n", op);
            return 1;
        }
        if ((op + 1) % 100 == 0) {
            auto com = txp->commit();
            if (!com.ok()) { std::fprintf(stderr, "fuzz op %d: commit: %s\n", op, com.message().c_str()); return 1; }
            ++commits;
            auto rep = Validator::validate(work, Check::Full);
            if (!rep.ok()) { std::fprintf(stderr, "fuzz op %d: validator failed\n", op); return 1; }
            auto reopened = Database::open(work);
            if (!reopened.ok()) return 1;
            db = std::move(reopened.value());
            tx = db->begin();
            if (!tx.ok()) return 1;
            txp = &tx.value();
            // Refresh RowIds from the reopened file (physical layout is
            // unchanged by commit, but model ids must match live values).
            live.clear();
            live_ids.clear();
            auto t = db->table("T_fuzz");
            auto rows = t.value().scan_rows();
            for (const auto& r : rows.value()) {
                live.push_back({{r.page_number, r.slot_index}, id_of(r, t.value())});
                live_ids.insert(id_of(r, t.value()));
            }
            plain.clear();
            auto tp = db->table("T_plain");
            auto prows = tp.value().scan_rows();
            for (const auto& r : prows.value())
                plain.push_back({{r.page_number, r.slot_index}, id_of(r, tp.value())});
        }
    }
    auto com = txp->commit();
    if (!com.ok()) { std::fprintf(stderr, "fuzz final commit: %s\n", com.message().c_str()); return 1; }
    ++commits;
    auto rep = Validator::validate(work, Check::Full);
    if (!rep.ok() || !audit_now()) { std::fprintf(stderr, "fuzz final validation failed\n"); return 1; }
    std::printf("FUZZ ops=%d live=%zu plain=%zu commits=%d ok=1\n", ops, live.size(), plain.size(), commits);
    return 0;
}

// --- crash injection ----------------------------------------------------------
int mode_crashchild(const char* work) {
    auto opened = Database::open(work);
    if (!opened.ok()) return 1;
    Database& db = opened.value();
    if (!db.table("T_crash").ok()) {
        TableDef td;
        td.name = "T_crash";
        td.max_columns = 2;
        td.num_variable_columns = 1;
        td.columns = {
            fuzz_col("Id", 0, 0x04, 4, 0x03, true, 0, 0),
            fuzz_col("Memo", 1, 0x0C, 255, 0x02, false, 0, 0),
        };
        if (!db.create_table(td).ok()) return 1;
        if (!db.commit().ok()) return 1;
    }
    for (int i = 0; i < 60; ++i) {
        auto tx = db.begin();
        if (!tx.ok()) return 1;
        auto t = db.table("T_crash");
        if (!t.ok()) return 1;
        auto vals = make_vals(t.value(), {
            {"Id", Value{i}},
            {"Memo", Value{std::string(50000, 'x')}},
        });
        if (!t.value().insert(vals).ok()) return 1;
        if (!tx.value().commit().ok()) return 1;
        std::printf("COMMITTED %d\n", i);
        std::fflush(stdout);
    }
    return 0;
}

int mode_crashparent(const char* argv0, const char* src, const char* work, int iters) {
#ifdef _WIN32
    (void)argv0; (void)src; (void)work; (void)iters;
    return 77;
#else
    auto data = File::read_all(src);
    if (!data.ok()) return 1;
    for (int iter = 0; iter < iters; ++iter) {
        if (!File::write_all(work, data.value()).ok()) return 1;
        pid_t pid = fork();
        if (pid == 0) {
            execl(argv0, argv0, "crashchild", work, static_cast<char*>(nullptr));
            _exit(127);
        }
        if (pid < 0) return 1;
        const int delay_us = 50000 + (iter * 173000) % 900000;
        usleep(static_cast<useconds_t>(delay_us));
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        // The file must be either the previous or the new valid image.
        auto rep = Validator::validate(work, Check::Full);
        bool ok = rep.ok();
        if (ok) {
            auto opened = Database::open(work, OpenOptions{.read_only = true});
            ok = opened.ok();
            if (ok && opened.value().table("T_crash").ok()) {
                auto t = opened.value().table("T_crash");
                auto rows = t.value().scan_rows();
                ok = rows.ok() && rows.value().size() <= 60;
            }
        }
        std::printf("CRASH iter=%d ok=%d\n", iter, ok ? 1 : 0);
        std::fflush(stdout);
        if (!ok) return 1;
    }
    return 0;
#endif
}

int mode_atomicfail(const char* src, const char* dir) {
#ifdef _WIN32
    (void)src; (void)dir;
    return 77;
#else
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string work = std::string(dir) + "/db.mdb";
    auto data = File::read_all(src);
    if (!data.ok()) return 1;
    if (!File::write_all(work, data.value()).ok()) return 1;
    const Bytes before = data.value();
    // Setup commit (creates T_crash) before revoking write permission.
    {
        auto opened = Database::open(work);
        if (!opened.ok()) { std::fprintf(stderr, "atomicfail open setup: %s\n", opened.status().message().c_str()); return 1; }
        TableDef td;
        td.name = "T_crash";
        td.max_columns = 2;
        td.num_variable_columns = 1;
        td.columns = {
            fuzz_col("Id", 0, 0x04, 4, 0x03, true, 0, 0),
            fuzz_col("Memo", 1, 0x0C, 255, 0x02, false, 0, 0),
        };
        auto tx = opened.value().begin();
        if (!tx.ok()) { std::fprintf(stderr, "atomicfail begin setup: %s\n", tx.status().message().c_str()); return 1; }
        if (!opened.value().create_table(td).ok()) { std::fprintf(stderr, "atomicfail create_table\n"); return 1; }
        {
            // The blank template is a 19-page file; the validator requires
            // >= 24 pages, so grow it past the threshold before committing.
            auto t = opened.value().table("T_crash");
            if (!t.ok()) return 1;
            auto vals = make_vals(t.value(), {{"Id", Value{std::int32_t{0}}}, {"Memo", Value{std::string(50000, 'x')}}});
            if (!t.value().insert(vals).ok()) { std::fprintf(stderr, "atomicfail setup insert\n"); return 1; }
        }
        auto scom = tx.value().commit(); if (!scom.ok()) { std::fprintf(stderr, "atomicfail setup commit: %s\n", scom.message().c_str());
            auto& pgvec = opened.value().pages();
            auto rep = Validator::validate([&](std::uint32_t n){ if (n >= pgvec.size()) { Page pp; pp.number=n; pp.data.fill(0); return pp; } return pgvec[n]; }, pgvec.size(), Check::Full);
            for (const auto& is : rep.issues) if (is.severity == Severity::Error || is.severity == Severity::Fatal) std::fprintf(stderr, "VALERR %s page=%u table=%s %s\n", is.code.c_str(), is.page, is.table.c_str(), is.detail.c_str());
            return 1; }
    }
    auto setup = File::read_all(work);
    if (!setup.ok()) return 1;
    const Bytes setup_bytes = setup.value();
    std::filesystem::permissions(dir, std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_exec, ec);
    bool preserved = false;
    bool commit_failed = false;
    {
        auto opened = Database::open(work);
        if (!opened.ok()) { std::fprintf(stderr, "atomicfail open setup: %s\n", opened.status().message().c_str()); return 1; }
        auto tx = opened.value().begin();
        if (!tx.ok()) { std::fprintf(stderr, "atomicfail begin setup: %s\n", tx.status().message().c_str()); return 1; }
        auto t = opened.value().table("T_crash");
        if (!t.ok()) return 1;
        auto vals = make_vals(t.value(), {{"Id", Value{std::int32_t{1}}}, {"Memo", Value{std::string("x")}}});
        auto ist = t.value().insert(vals); if (!ist.ok()) { std::fprintf(stderr, "atomicfail insert2: %s\n", ist.status().message().c_str()); return 1; }
        auto com = tx.value().commit();
        commit_failed = !com.ok();
        // Transaction must still be active after the failed commit.
        bool still_active = tx.value().active();
        auto rb = tx.value().rollback();
        std::printf("WRITE atomicfail_tx_recoverable %d\n", (still_active && rb.ok()) ? 1 : 0);
        if (!(still_active && rb.ok())) return 1;
    }
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
    auto after = File::read_all(work);
    preserved = after.ok() && after.value() == setup_bytes;
    (void)before;
    std::printf("WRITE atomicfail_commit_failed %d\n", commit_failed ? 1 : 0);
    std::printf("WRITE atomicfail_preserved %d\n", preserved ? 1 : 0);
    return (commit_failed && preserved) ? 0 : 1;
#endif
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s probes <file> | writes <src> <work> | fuzz <tmpl> <work> <seed> <ops> | atomicfail <src> <dir> | crashparent <src> <work> <iters> | crashchild <work>\n", argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "probes" && argc == 3) return mode_probes(argv[2]);
    if (mode == "writes" && argc == 4) return mode_writes(argv[2], argv[3]);
    if (mode == "fuzz" && argc == 6) return mode_fuzz(argv[2], argv[3], static_cast<unsigned>(std::atoi(argv[4])), std::atoi(argv[5]));
    if (mode == "atomicfail" && argc == 4) return mode_atomicfail(argv[2], argv[3]);
    if (mode == "crashparent" && argc == 5) return mode_crashparent(argv[0], argv[2], argv[3], std::atoi(argv[4]));
    if (mode == "crashchild" && argc == 3) return mode_crashchild(argv[2]);
    std::fprintf(stderr, "usage: %s probes <file> | writes <src> <work> | fuzz <tmpl> <work> <seed> <ops> | atomicfail <src> <dir> | crashparent <src> <work> <iters> | crashchild <work>\n", argv[0]);
    return 2;
}

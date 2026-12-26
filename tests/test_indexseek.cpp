// Phase 4 index parity proof: engine IndexCursor vs Jackcess IndexSeekCheck.
//
// Modes:
//   probes  <fixture.mdb>          canonical WALK/WALKREV/FIND/RANGE lines
//                                  (diffed against IndexSeekCheck) + AUDIT
//                                  lines; exit 1 if any audit fails
//   writes  <fixture.mdb> <work>   copy fixture, exercise unique/ignore-null
//                                  insert rules, commit, re-audit
//   rebuild <file.mdb>             reindex every fixture index in place and
//                                  commit (seek output must be unchanged)
#include "jet4/database.h"
#include "jet4/file.h"
#include "jet4/index.h"
#include "jet4/types.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace jet4;

namespace {

Value L(std::int32_t v) { return Value{v}; }
Value S(const std::string& v) { return Value{v}; }
Value NUL() { return Value{std::monostate{}}; }

std::string rid_of(const Row& r) {
    return std::to_string(r.page_number) + "/" + std::to_string(r.slot_index);
}

std::string repeat(char c, std::size_t n) { return std::string(n, c); }

const std::vector<std::pair<std::string, std::string>>& walk_list() {
    static const std::vector<std::pair<std::string, std::string>> v = {
        {"T_eq", "IX_Name"}, {"T_eq", "IX_NameDesc"}, {"T_eq", "UQ_Val"},
        {"T_mix", "IX_Mix"}, {"T_uniq", "UQ_Code"}, {"T_trail", "IX_Txt"},
        {"T_long", "IX_AB"}, {"T_bulk", "IX_Id"},
    };
    return v;
}

bool walk_lines(Database& db) {
    bool ok = true;
    for (const auto& [tname, iname] : walk_list()) {
        auto t = db.table(tname);
        if (!t.ok()) { std::fprintf(stderr, "table %s: %s\n", tname.c_str(), t.status().message().c_str()); return false; }
        auto cur = t.value().index_cursor(iname);
        if (!cur.ok()) { std::fprintf(stderr, "cursor %s.%s: %s\n", tname.c_str(), iname.c_str(), cur.status().message().c_str()); return false; }
        std::uint64_t count = 0;
        std::string first = "NONE", last = "NONE";
        Row row;
        while (true) {
            auto n = cur.value().next(row);
            if (!n.ok()) { std::fprintf(stderr, "walk next: %s\n", n.status().message().c_str()); return false; }
            if (!n.value()) break;
            if (count == 0) first = rid_of(row);
            last = rid_of(row);
            ++count;
        }
        std::printf("WALK %s %s %llu %s %s\n", tname.c_str(), iname.c_str(),
                    static_cast<unsigned long long>(count), first.c_str(), last.c_str());
        cur.value().reset_backward();
        std::string rev;
        for (int k = 0; k < 3; ++k) {
            auto n = cur.value().prev(row);
            if (!n.ok()) { std::fprintf(stderr, "walk prev: %s\n", n.status().message().c_str()); return false; }
            if (!n.value()) break;
            if (!rev.empty()) rev += ",";
            rev += rid_of(row);
        }
        std::printf("WALKREV %s %s %s\n", tname.c_str(), iname.c_str(),
                    rev.empty() ? "NONE" : rev.c_str());
    }
    return ok;
}

bool find_line(Database& db, const std::string& tname, const std::string& iname,
               const std::string& label, const std::vector<Value>& vals) {
    auto t = db.table(tname);
    if (!t.ok()) { std::fprintf(stderr, "table %s: %s\n", tname.c_str(), t.status().message().c_str()); return false; }
    auto r = t.value().find_first(iname, vals);
    if (!r.ok()) { std::fprintf(stderr, "find %s: %s\n", label.c_str(), r.status().message().c_str()); return false; }
    std::printf("FIND %s %s %s %s\n", tname.c_str(), iname.c_str(), label.c_str(),
                r.value().has_value() ? rid_of(*r.value()).c_str() : "NONE");
    return true;
}

bool range_line(Database& db, const std::string& tname, const std::string& iname,
                const std::string& label, const std::vector<Value>& start, bool sIncl,
                const std::vector<Value>& end, bool eIncl) {
    auto t = db.table(tname);
    if (!t.ok()) { std::fprintf(stderr, "table %s: %s\n", tname.c_str(), t.status().message().c_str()); return false; }
    auto rows = t.value().find_range(iname, start, sIncl, end, eIncl);
    if (!rows.ok()) { std::fprintf(stderr, "range %s: %s\n", label.c_str(), rows.status().message().c_str()); return false; }
    std::string first = rows.value().empty() ? "NONE" : rid_of(rows.value().front());
    std::string last = rows.value().empty() ? "NONE" : rid_of(rows.value().back());
    std::printf("RANGE %s %s %s %zu %s %s\n", tname.c_str(), iname.c_str(), label.c_str(),
                rows.value().size(), first.c_str(), last.c_str());
    return true;
}

int mode_probes(const char* path) {
    OpenOptions opts;
    opts.read_only = true;
    auto db = Database::open(path, opts);
    if (!db.ok()) { std::fprintf(stderr, "open: %s\n", db.status().message().c_str()); return 1; }
    Database& d = db.value();
    bool ok = walk_lines(d);
    const std::string a255 = repeat('a', 255);
    const std::string b1 = "b" + repeat('a', 254);
    ok = find_line(d, "T_eq", "IX_Name", "eq_name_same", {S("same")}) && ok;
    ok = find_line(d, "T_eq", "IX_Name", "eq_name_null", {NUL()}) && ok;
    ok = find_line(d, "T_eq", "IX_Name", "eq_name_aaaa", {S("aaaa")}) && ok;
    ok = find_line(d, "T_eq", "IX_NameDesc", "eq_desc_same", {S("same")}) && ok;
    ok = find_line(d, "T_eq", "UQ_Val", "eq_val_7", {L(7)}) && ok;
    ok = find_line(d, "T_eq", "UQ_Val", "eq_val_absent_hi", {L(999999)}) && ok;
    ok = find_line(d, "T_eq", "UQ_Val", "eq_val_absent_lo", {L(-1)}) && ok;
    ok = find_line(d, "T_mix", "IX_Mix", "mix_prefix_a", {S("a")}) && ok;
    ok = find_line(d, "T_mix", "IX_Mix", "mix_prefix_b", {S("b")}) && ok;
    ok = find_line(d, "T_mix", "IX_Mix", "mix_prefix_null", {NUL()}) && ok;
    ok = find_line(d, "T_mix", "IX_Mix", "mix_full_a5", {S("a"), L(5)}) && ok;
    ok = find_line(d, "T_mix", "IX_Mix", "mix_full_a4", {S("a"), L(4)}) && ok;
    ok = find_line(d, "T_uniq", "UQ_Code", "uniq_case", {S("ALPHA")}) && ok;
    ok = find_line(d, "T_uniq", "UQ_Code", "uniq_null", {NUL()}) && ok;
    ok = find_line(d, "T_uniq", "UQ_Code", "uniq_absent", {S("gamma")}) && ok;
    ok = find_line(d, "T_trail", "IX_Txt", "trail_a", {S("a")}) && ok;
    ok = find_line(d, "T_trail", "IX_Txt", "trail_aspace", {S("a ")}) && ok;
    ok = find_line(d, "T_long", "IX_AB", "long_b1", {S(a255), S(b1)}) && ok;
    ok = find_line(d, "T_bulk", "IX_Id", "bulk_1234", {L(1234)}) && ok;
    ok = find_line(d, "T_bulk", "IX_Id", "bulk_absent_hi", {L(3000)}) && ok;
    ok = find_line(d, "T_bulk", "IX_Id", "bulk_absent_lo", {L(-5)}) && ok;

    ok = range_line(d, "T_mix", "IX_Mix", "mix_a", {S("a")}, true, {S("a")}, true) && ok;
    ok = range_line(d, "T_bulk", "IX_Id", "bulk_100_200", {L(100)}, true, {L(200)}, false) && ok;
    ok = range_line(d, "T_bulk", "IX_Id", "bulk_100x_200", {L(100)}, false, {L(200)}, true) && ok;
    ok = range_line(d, "T_eq", "IX_NameDesc", "eq_desc_same", {S("same")}, true, {S("same")}, true) && ok;
    ok = range_line(d, "T_uniq", "UQ_Code", "uniq_nulls", {NUL()}, true, {NUL()}, true) && ok;

    // Audits (script greps these; failure must fail the process).
    for (const auto& [tname, iname] : walk_list()) {
        auto t = d.table(tname);
        if (!t.ok()) return 1;
        const IndexDef* idx = nullptr;
        for (const auto& candidate : t.value().def.indexes)
            if (candidate.name == iname) idx = &candidate;
        if (idx == nullptr) return 1;
        auto audit = audit_index(t.value(), *idx, ScanOptions{});
        if (!audit.ok()) { std::fprintf(stderr, "audit %s.%s: %s\n", tname.c_str(), iname.c_str(), audit.status().message().c_str()); return 1; }
        const auto& a = audit.value();
        std::printf("AUDIT %s %s entries=%llu expected=%llu missing=%llu dangling=%llu order=%llu keymis=%llu dup=%llu storeduniq=%u computeduniq=%u ok=%d\n",
                    tname.c_str(), iname.c_str(),
                    static_cast<unsigned long long>(a.entries),
                    static_cast<unsigned long long>(a.expected),
                    static_cast<unsigned long long>(a.missing),
                    static_cast<unsigned long long>(a.dangling),
                    static_cast<unsigned long long>(a.order_violations),
                    static_cast<unsigned long long>(a.key_mismatches),
                    static_cast<unsigned long long>(a.duplicate_violations),
                    a.stored_unique_count, a.computed_unique_count, a.ok() ? 1 : 0);
        if (!a.ok()) ok = false;
    }
    return ok ? 0 : 1;
}

std::vector<Value> make_row(const Table& table, const std::vector<std::pair<std::string, Value>>& fields) {
    std::size_t n = 0;
    for (const auto& c : table.def.columns) n = std::max(n, static_cast<std::size_t>(c.column_number) + 1);
    std::vector<Value> vals(n, std::monostate{});
    for (const auto& [name, v] : fields) {
        int ci = table.column_index(name);
        if (ci >= 0) vals[static_cast<std::size_t>(ci)] = v;
    }
    return vals;
}

const char* outcome(const Status& st) {
    if (st.ok()) return "OK";
    if (st.code() == ErrorCode::DuplicateKey) return "DuplicateKey";
    return "ERROR";
}

int mode_writes(const char* src, const char* work) {
    auto data = File::read_all(src);
    if (!data.ok()) return 1;
    if (!File::write_all(work, data.value()).ok()) return 1;
    auto opened = Database::open(work);
    if (!opened.ok()) { std::fprintf(stderr, "open work: %s\n", opened.status().message().c_str()); return 1; }
    Database& db = opened.value();
    auto tx = db.begin();
    if (!tx.ok()) return 1;
    bool ok = true;
    {
        auto t = db.table("T_uniq");
        if (!t.ok()) return 1;
        auto st = t.value().insert(make_row(t.value(), {{"Id", L(99)}, {"Code", NUL()}}));
        std::printf("WRITE uniq_null_insert %s\n", outcome(st.status()));
        ok = ok && st.ok();
        st = t.value().insert(make_row(t.value(), {{"Id", L(100)}, {"Code", S("alpha")}}));
        std::printf("WRITE uniq_dup_alpha %s\n", outcome(st.status()));
        ok = ok && st.status().code() == ErrorCode::DuplicateKey;
        st = t.value().insert(make_row(t.value(), {{"Id", L(101)}, {"Code", S("ALPHA")}}));
        std::printf("WRITE uniq_dup_case %s\n", outcome(st.status()));
        ok = ok && st.status().code() == ErrorCode::DuplicateKey;
    }
    {
        auto t = db.table("T_eq");
        if (!t.ok()) return 1;
        auto st = t.value().insert(make_row(t.value(), {{"Id", L(999)}, {"Name", S("same")}, {"Val", L(7)}}));
        std::printf("WRITE eq_dup_val %s\n", outcome(st.status()));
        ok = ok && st.status().code() == ErrorCode::DuplicateKey;
        st = t.value().insert(make_row(t.value(), {{"Id", L(998)}, {"Name", NUL()}, {"Val", L(2000)}}));
        std::printf("WRITE eq_null_name_insert %s\n", outcome(st.status()));
        ok = ok && st.ok();
    }
    auto com = tx.value().commit();
    if (!com.ok()) {
        std::fprintf(stderr, "commit: %s\n", com.message().c_str());
        return 1;
    }
    // Reopen and verify counts/finds/audits on the committed file.
    auto reopened = Database::open(work, OpenOptions{.read_only = true});
    if (!reopened.ok()) return 1;
    Database& d2 = reopened.value();
    auto t = d2.table("T_uniq");
    if (!t.ok()) return 1;
    auto rows = t.value().scan_rows();
    if (!rows.ok()) return 1;
    std::printf("WRITE uniq_count %zu\n", rows.value().size());
    ok = ok && rows.value().size() == 6;
    auto found = t.value().find_first("UQ_Code", {S("alpha")});
    if (!found.ok() || !found.value().has_value()) return 1;
    const Row& fr = *found.value();
    int id_ci = t.value().column_index("Id");
    std::int32_t id_val = (id_ci >= 0 && static_cast<std::size_t>(id_ci) < fr.values.size() &&
                           std::holds_alternative<std::int32_t>(fr.values[static_cast<std::size_t>(id_ci)]))
        ? std::get<std::int32_t>(fr.values[static_cast<std::size_t>(id_ci)]) : -1;
    std::printf("WRITE find_alpha_id %d\n", id_val);
    ok = ok && id_val == 4;
    for (const auto& [tname, iname] : walk_list()) {
        auto tt = d2.table(tname);
        if (!tt.ok()) return 1;
        const IndexDef* idx = nullptr;
        for (const auto& candidate : tt.value().def.indexes)
            if (candidate.name == iname) idx = &candidate;
        if (idx == nullptr) return 1;
        auto audit = audit_index(tt.value(), *idx, ScanOptions{});
        if (!audit.ok() || !audit.value().ok()) {
            std::fprintf(stderr, "post-write audit failed %s.%s\n", tname.c_str(), iname.c_str());
            ok = false;
        }
    }
    std::printf("WRITE audits_ok %d\n", ok ? 1 : 0);
    return ok ? 0 : 1;
}

int mode_rebuild(const char* path) {
    auto opened = Database::open(path);
    if (!opened.ok()) { std::fprintf(stderr, "open: %s\n", opened.status().message().c_str()); return 1; }
    Database& db = opened.value();
    auto tx = db.begin();
    if (!tx.ok()) return 1;
    int n = 0;
    for (const auto& [tname, iname] : walk_list()) {
        auto st = db.reindex(tname, iname);
        if (!st.ok()) {
            std::fprintf(stderr, "reindex %s.%s: %s\n", tname.c_str(), iname.c_str(), st.message().c_str());
            return 1;
        }
        ++n;
    }
    auto com = tx.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }
    std::printf("REBUILT %d\n", n);
    return 0;
}

} // namespace

int mode_rebuildall(const char* path) {
    auto opened = Database::open(path);
    if (!opened.ok()) { std::fprintf(stderr, "open: %s\n", opened.status().message().c_str()); return 1; }
    Database& db = opened.value();
    auto tables = db.tables();
    if (!tables.ok()) return 1;
    auto tx = db.begin();
    if (!tx.ok()) return 1;
    std::uint64_t n = 0;
    for (const auto& info : tables.value()) {
        for (const auto& idx : info.def.indexes) {
            if (idx.name.empty()) continue;
            auto st = db.reindex(info.object.name, idx.name);
            if (!st.ok()) {
                std::fprintf(stderr, "reindex %s.%s: %s\n", info.object.name.c_str(), idx.name.c_str(), st.message().c_str());
                return 1;
            }
            ++n;
        }
    }
    auto com = tx.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }
    std::printf("REBUILTALL %llu\n", static_cast<unsigned long long>(n));
    return 0;
}

int mode_auditall(const char* path) {
    OpenOptions opts;
    opts.read_only = true;
    auto opened = Database::open(path, opts);
    if (!opened.ok()) { std::fprintf(stderr, "open: %s\n", opened.status().message().c_str()); return 1; }
    Database& db = opened.value();
    auto tables = db.tables();
    if (!tables.ok()) return 1;
    std::uint64_t indexes = 0, bad = 0, drifts = 0;
    for (const auto& info : tables.value()) {
        auto t = db.table(info.object.name);
        if (!t.ok()) continue;
        for (const auto& idx : t.value().def.indexes) {
            auto audit = audit_index(t.value(), idx, ScanOptions{});
            ++indexes;
            if (audit.ok() && audit.value().stored_unique_count != audit.value().computed_unique_count)
                ++drifts;
            if (!audit.ok() || !audit.value().ok()) {
                ++bad;
                if (bad <= 20)
                    std::fprintf(stderr, "AUDITFAIL %s.%s entries=%llu expected=%llu missing=%llu dangling=%llu order=%llu keymis=%llu dup=%llu encerr=%llu storeduniq=%u computeduniq=%u\n",
                                 info.object.name.c_str(), idx.name.c_str(),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().entries : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().expected : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().missing : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().dangling : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().order_violations : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().key_mismatches : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().duplicate_violations : 0),
                                 static_cast<unsigned long long>(audit.ok() ? audit.value().encode_errors : 0),
                                 audit.ok() ? audit.value().stored_unique_count : 0,
                                 audit.ok() ? audit.value().computed_unique_count : 0);
            }
        }
    }
    std::printf("AUDITALL indexes=%llu bad=%llu drifts=%llu\n",
                static_cast<unsigned long long>(indexes),
                static_cast<unsigned long long>(bad),
                static_cast<unsigned long long>(drifts));
    return bad == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s probes <file> | writes <src> <work> | rebuild <file> | rebuildall <file> | auditall <file>\n", argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "probes" && argc == 3) return mode_probes(argv[2]);
    if (mode == "writes" && argc == 4) return mode_writes(argv[2], argv[3]);
    if (mode == "rebuild" && argc == 3) return mode_rebuild(argv[2]);
    if (mode == "rebuildall" && argc == 3) return mode_rebuildall(argv[2]);
    if (mode == "auditall" && argc == 3) return mode_auditall(argv[2]);
    std::fprintf(stderr, "usage: %s probes <file> | writes <src> <work> | rebuild <file> | rebuildall <file> | auditall <file>\n", argv[0]);
    return 2;
}

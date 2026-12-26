// Phase 2 write -> read -> write round-trip proof.
//
// Builds a table with the Phase 2 value types from a blank template, inserts
// boundary rows, commits, reopens, and compares every decoded value against
// what was written.  The rows read back are then written into a second fresh
// database and read again, so the proof covers read->write as well as
// write->read (a decoder/writer pair that quietly changes a value fails the
// idempotence check).
//
// EXT_DATE_TIME is not authorable by Jackcess in a Jet4 file, but the engine
// still has to round-trip it, so the table includes a synthetic 0x14 column.
// Canonical EXT_DATE_TIME bytes are covered by jet4_test_types as well.
//
// Usage: jet4_test_roundtrip <template.mdb> <output-dir>
#include "jet4/database.h"
#include "jet4/row.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/types.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using namespace jet4;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string& what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

Numeric numeric_from_decimal(const std::string& text, std::int8_t scale) {
    std::string s = text;
    Numeric n;
    n.scale = scale;
    if (!s.empty() && s[0] == '-') {
        n.negative = true;
        s.erase(0, 1);
    }
    if (s.find('.') != std::string::npos) {
        s.erase(s.find('.'), 1);
    }
    std::array<std::uint8_t, 16> mag{};
    for (char c : s) {
        if (c < '0' || c > '9') continue;
        unsigned carry = static_cast<unsigned>(c - '0');
        for (std::size_t i = mag.size(); i-- > 0;) {
            const unsigned cur = static_cast<unsigned>(mag[i]) * 10u + carry;
            mag[i] = static_cast<std::uint8_t>(cur & 0xFF);
            carry = cur >> 8;
        }
    }
    n.magnitude = mag;
    if (n.is_zero()) n.negative = false;
    return n;
}

ColumnDef fixed_col(std::uint16_t number, const std::string& name, std::uint16_t type,
                    std::uint16_t size, std::uint16_t offset, std::uint32_t pss = 0) {
    ColumnDef c;
    c.column_number = number;
    c.column_id = number;
    c.name = name;
    c.type = type;
    c.size = size;
    c.flags = 0x03;
    c.ext_flags = 0;
    c.fixed_data_offset = offset;
    c.variable_table_index = 0;
    c.precision_scale_or_sort = pss;
    return c;
}

ColumnDef var_col(std::uint16_t number, const std::string& name, std::uint16_t type,
                  std::uint16_t size, std::uint16_t var_index, std::uint32_t pss = 0) {
    ColumnDef c;
    c.column_number = number;
    c.column_id = number;
    c.name = name;
    c.type = type;
    c.size = size;
    c.flags = 0x02;
    c.ext_flags = 0;
    c.fixed_data_offset = 0;
    c.variable_table_index = var_index;
    c.precision_scale_or_sort = pss;
    return c;
}

TableDef make_table_def() {
    TableDef td;
    td.name = "Phase2";
    td.max_columns = 11;
    td.num_variable_columns = 5;
    td.row_count = 0;

    td.columns.push_back(fixed_col(0, "Id", 0x04, 4, 0));
    td.columns.push_back(fixed_col(1, "Money", 0x05, 8, 4));
    td.columns.push_back(fixed_col(2, "Gu", 0x0F, 16, 12));
    td.columns.push_back(fixed_col(3, "Dt", 0x08, 8, 28));
    td.columns.push_back(fixed_col(4, "Ext", 0x14, 42, 36));
    td.columns.push_back(fixed_col(5, "Bool", 0x01, 1, 0));
    // precision 28, scales 4 / 0 / 10
    td.columns.push_back(var_col(6, "Num4", 0x10, 17, 0, 28u | (4u << 8)));
    td.columns.push_back(var_col(7, "Num0", 0x10, 17, 1, 28u | (0u << 8)));
    td.columns.push_back(var_col(8, "Num10", 0x10, 17, 2, 28u | (10u << 8)));
    td.columns.push_back(var_col(9, "Txt", 0x0A, 510, 3, 0x00000409u));
    td.columns.push_back(var_col(10, "Bin", 0x09, 255, 4));
    return td;
}

std::vector<std::vector<Value>> make_rows() {
    std::vector<std::vector<Value>> rows;

    // 1. everything null except the key.  BOOLEAN is never null in Jet, so
    // the decoder reports false for a missing boolean bit.
    std::vector<Value> nulls(11);
    nulls[0] = std::int32_t{1};
    nulls[5] = false;
    rows.push_back(nulls);

    // 2. present zero / empty values (distinct from null).
    {
        std::vector<Value> r(11);
        r[0] = std::int32_t{2};
        r[1] = Money{0};
        r[2] = Guid{};
        r[3] = DateTime{0.0};
        ExtDateTime zero_ext;
        zero_ext.days = 0;
        r[4] = zero_ext;
        r[5] = false;
        r[6] = numeric_from_decimal("0", 4);
        r[7] = numeric_from_decimal("0", 0);
        r[8] = numeric_from_decimal("0", 10);
        r[9] = std::string{};
        r[10] = std::vector<std::uint8_t>{};
        rows.push_back(r);
    }

    // 3. boundaries, signs, multi-byte text and binary.
    {
        std::vector<Value> r(11);
        r[0] = std::int32_t{3};
        r[1] = Money{std::numeric_limits<std::int64_t>::min()};
        Guid gu{};
        const std::uint8_t gu_bytes[16] = {0x7b, 0x9b, 0xc4, 0x0f, 0x56, 0xe6,
                                           0x28, 0x42, 0xae, 0xdc, 0xdf, 0x8b,
                                           0xdf, 0x4c, 0x4a, 0x64};
        std::memcpy(gu.b, gu_bytes, 16);
        r[2] = gu;
        r[3] = DateTime{45000.5};
        ExtDateTime ext;
        ext.days = 738944; // 2024-02-29
        ext.seconds = 23 * 3600 + 59 * 60 + 58;
        ext.nanos = 123456700;
        r[4] = ext;
        r[5] = true;
        r[6] = numeric_from_decimal("-12345678901234567890.1234", 4);
        r[7] = numeric_from_decimal("-9223372036854775808", 0);
        r[8] = numeric_from_decimal("0.0000000001", 10);
        r[9] = std::string("Héllo – 世界 – 😀 – trailing   ");
        r[10] = std::vector<std::uint8_t>{0x00, 0x01, 0x7F, 0x80, 0xFF,
                                          0xDE, 0xAD, 0xBE, 0xEF};
        rows.push_back(r);
    }

    // 4. opposite money sign and a positive numeric, for ordering symmetry.
    {
        std::vector<Value> r(11);
        r[0] = std::int32_t{4};
        r[1] = Money{std::numeric_limits<std::int64_t>::max()};
        Guid ones{};
        std::memset(ones.b, 0xFF, 16);
        r[2] = ones;
        r[3] = DateTime{2.0}; // 1900-01-01
        ExtDateTime ext;
        ext.days = 3652058; // 9999-12-31
        ext.seconds = 86399;
        ext.nanos = 999999900;
        r[4] = ext;
        r[5] = false;
        r[6] = numeric_from_decimal("999999999999999999999999.9999", 4);
        r[7] = numeric_from_decimal("1234567890123456789", 0);
        r[8] = numeric_from_decimal("-0.0000000001", 10);
        r[9] = std::string("plain ASCII");
        r[10] = std::vector<std::uint8_t>(17, 0xA5);
        rows.push_back(r);
    }
    return rows;
}

bool same_double_bits(double a, double b) {
    std::uint64_t ua = 0, ub = 0;
    std::memcpy(&ua, &a, 8);
    std::memcpy(&ub, &b, 8);
    return ua == ub;
}

bool same_float_bits(float a, float b) {
    std::uint32_t ua = 0, ub = 0;
    std::memcpy(&ua, &a, 4);
    std::memcpy(&ub, &b, 4);
    return ua == ub;
}

bool same_value(const Value& a, const Value& b) {
    if (a.index() != b.index()) return false;
    if (std::holds_alternative<std::monostate>(a)) return true;
    if (auto* v = std::get_if<bool>(&a)) return *v == std::get<bool>(b);
    if (auto* v = std::get_if<std::uint8_t>(&a)) return *v == std::get<std::uint8_t>(b);
    if (auto* v = std::get_if<std::int16_t>(&a)) return *v == std::get<std::int16_t>(b);
    if (auto* v = std::get_if<std::int32_t>(&a)) return *v == std::get<std::int32_t>(b);
    if (auto* v = std::get_if<std::int64_t>(&a)) return *v == std::get<std::int64_t>(b);
    if (auto* v = std::get_if<Money>(&a)) return v->scaled == std::get<Money>(b).scaled;
    if (auto* v = std::get_if<Numeric>(&a)) {
        const Numeric& o = std::get<Numeric>(b);
        return v->negative == o.negative && v->scale == o.scale &&
               std::memcmp(v->magnitude.data(), o.magnitude.data(), 16) == 0;
    }
    if (auto* v = std::get_if<float>(&a)) return same_float_bits(*v, std::get<float>(b));
    if (auto* v = std::get_if<double>(&a)) return same_double_bits(*v, std::get<double>(b));
    if (auto* v = std::get_if<std::vector<std::uint8_t>>(&a)) {
        return *v == std::get<std::vector<std::uint8_t>>(b);
    }
    if (auto* v = std::get_if<std::string>(&a)) return *v == std::get<std::string>(b);
    if (auto* v = std::get_if<Guid>(&a)) {
        return std::memcmp(v->b, std::get<Guid>(b).b, 16) == 0;
    }
    if (auto* v = std::get_if<DateTime>(&a)) {
        return same_double_bits(v->ole, std::get<DateTime>(b).ole);
    }
    if (auto* v = std::get_if<ExtDateTime>(&a)) {
        const ExtDateTime& o = std::get<ExtDateTime>(b);
        return v->days == o.days && v->seconds == o.seconds && v->nanos == o.nanos;
    }
    return false;
}

// Create a database, add the Phase 2 table, insert `rows`, commit, and read
// the table back.
bool write_and_read(const std::string& template_path, const std::string& path,
                    const std::vector<std::vector<Value>>& rows,
                    std::vector<Row>& out) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    auto db = Database::create(path, template_path);
    if (!db.ok()) {
        std::fprintf(stderr, "create %s: %s\n", path.c_str(),
                     db.status().message().c_str());
        return false;
    }
    auto tx = db.value().begin();
    if (!tx.ok()) {
        std::fprintf(stderr, "begin: %s\n", tx.status().message().c_str());
        return false;
    }
    auto created = db.value().create_table(make_table_def());
    if (!created.ok()) {
        std::fprintf(stderr, "create_table: %s\n",
                     created.status().message().c_str());
        return false;
    }
    Table table = created.value();
    for (const auto& row : rows) {
        auto ins = table.insert(row);
        if (!ins.ok()) {
            std::fprintf(stderr, "insert: %s\n", ins.status().message().c_str());
            return false;
        }
    }
    auto commit = tx.value().commit();
    if (!commit.ok()) {
        std::fprintf(stderr, "commit: %s\n", commit.message().c_str());
        return false;
    }

    auto reopened = Database::open(path);
    if (!reopened.ok()) {
        std::fprintf(stderr, "reopen: %s\n", reopened.status().message().c_str());
        return false;
    }
    auto table_r = reopened.value().table("Phase2");
    if (!table_r.ok()) {
        std::fprintf(stderr, "reopen table: %s\n",
                     table_r.status().message().c_str());
        return false;
    }
    auto scan = table_r.value().scan_rows();
    if (!scan.ok()) {
        std::fprintf(stderr, "scan: %s\n", scan.status().message().c_str());
        return false;
    }
    out = std::move(scan.value());
    return true;
}

bool compare_rows(const std::vector<std::vector<Value>>& expected,
                  const std::vector<Row>& actual, const std::string& label) {
    if (actual.size() != expected.size()) {
        check(false, label + ": row count " + std::to_string(actual.size()) +
                         " != " + std::to_string(expected.size()));
        return false;
    }
    bool ok = true;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (actual[i].values.size() < expected[i].size()) {
            check(false, label + ": row " + std::to_string(i) + " too few columns");
            ok = false;
            continue;
        }
        for (std::size_t c = 0; c < expected[i].size(); ++c) {
            if (!same_value(expected[i][c], actual[i].values[c])) {
                check(false, label + ": row " + std::to_string(i) + " column " +
                                 std::to_string(c) + " differs");
                ok = false;
            }
        }
    }
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <template.mdb> <output-dir>\n", argv[0]);
        return 2;
    }
    std::filesystem::create_directories(argv[2]);
    const std::string dir = argv[2];
    const std::string path1 = dir + "/roundtrip1.mdb";
    const std::string path2 = dir + "/roundtrip2.mdb";

    const std::vector<std::vector<Value>> rows = make_rows();
    std::vector<Row> first;
    if (!write_and_read(argv[1], path1, rows, first)) return 1;
    check(compare_rows(rows, first, "write1->read1"), "round trip 1");
    check(first.size() == rows.size(), "round trip 1 row count");

    // Read values back out and write them again.  A rounding decode or a
    // lossy encoder shows up here even if the first comparison happened to
    // agree.
    std::vector<std::vector<Value>> second_input;
    for (const Row& r : first) second_input.push_back(r.values);
    std::vector<Row> second;
    if (!write_and_read(argv[1], path2, second_input, second)) return 1;
    check(compare_rows(second_input, second, "read1->write2->read2"), "round trip 2");

    // The second-generation rows must be value-identical to the first.
    if (second.size() == first.size()) {
        for (std::size_t i = 0; i < first.size(); ++i) {
            for (std::size_t c = 0; c < rows[i].size(); ++c) {
                check(same_value(first[i].values[c], second[i].values[c]),
                      "generation stability row " + std::to_string(i) + " col " +
                          std::to_string(c));
            }
        }
    }

    std::printf("roundtrip: %d checks, %d failures (%zu rows)\n", g_checks,
                g_failures, rows.size());
    return g_failures == 0 ? 0 : 1;
}

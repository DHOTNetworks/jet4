// Phase 2 value-layer and index-key parity tests.
//
// Covers the parts of the Phase 2 contract that should not depend on a live
// Jackcess run:
//
//   * MONEY / NUMERIC canonical decimal formatting and comparison,
//   * EXT_DATE_TIME round trips and OLE <-> EXT conversion,
//   * collation sort-order resolution,
//   * exact text index key bodies taken from Access-authored ground truth
//     (Jackcess IndexCodesTest comments note the expected keys were read back
//     out of the index pages Access built),
//   * per-type index key byte vectors (integer/float/double/money/numeric/
//     GUID/binary/date/time), checked against those same Access keys.
//
// The exhaustive byte-for-byte proof over an Access-authored database lives in
// jet4_test_indexkeys (267k+ stored entries, zero mismatches).
//
// Usage: jet4_test_types
#include "jet4/collation.h"
#include "jet4/datetime.h"
#include "jet4/index_key.h"
#include "jet4/status.h"
#include "jet4/tdef.h"
#include "jet4/types.h"

#include <cmath>
#include <cstdio>
#include <cstring>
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

std::vector<std::uint8_t> bytes(const std::string& hex) {
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<std::uint8_t>((nibble(hex[i]) << 4) |
                                                nibble(hex[i + 1])));
    }
    return out;
}

std::string hex(const std::vector<std::uint8_t>& data) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (std::uint8_t b : data) {
        out.push_back(d[b >> 4]);
        out.push_back(d[b & 0x0F]);
    }
    return out;
}

void check_hex(const std::vector<std::uint8_t>& actual, const std::string& expected,
               const std::string& what) {
    check(hex(actual) == expected, what + ": expected " + expected + " got " + hex(actual));
}

Numeric numeric_from_decimal(const std::string& text) {
    // Test helper only: parse a small decimal literal into canonical
    // big-endian magnitude using decimal string arithmetic.
    std::string s = text;
    Numeric n;
    if (!s.empty() && s[0] == '-') {
        n.negative = true;
        s.erase(0, 1);
    }
    const std::size_t dot = s.find('.');
    if (dot != std::string::npos) {
        n.scale = static_cast<std::int8_t>(s.size() - dot - 1);
        s.erase(dot, 1);
    }
    std::string digits;
    for (char c : s) {
        if (c >= '0' && c <= '9') digits.push_back(c);
    }
    while (!digits.empty() && digits[0] == '0') digits.erase(0, 1);
    if (digits.empty()) {
        n.negative = false;
        return n;
    }
    // Build the big-endian magnitude by repeated multiply-by-10/add-digit.
    std::array<std::uint8_t, 16> mag{};
    for (char c : digits) {
        unsigned carry = static_cast<unsigned>(c - '0');
        for (std::size_t i = mag.size(); i-- > 0;) {
            const unsigned cur = static_cast<unsigned>(mag[i]) * 10u + carry;
            mag[i] = static_cast<std::uint8_t>(cur & 0xFF);
            carry = cur >> 8;
        }
    }
    n.magnitude = mag;
    return n;
}

ColumnDef column(std::uint16_t type, std::uint16_t number = 1) {
    ColumnDef c;
    c.type = type;
    c.column_number = number;
    c.name = "v";
    return c;
}

IndexDef index(std::uint16_t column_number = 1, bool descending = false) {
    IndexDef i;
    i.name = "ix";
    i.column_numbers = {column_number};
    i.descending = {descending};
    i.num_columns = 1;
    return i;
}

std::vector<std::uint8_t> encode_one(ColumnDef col, Value value,
                                     bool descending = false) {
    TableDef table;
    table.name = "t";
    table.columns = {col};
    IndexDef idx = index(col.column_number, descending);
    std::vector<Value> values(static_cast<std::size_t>(col.column_number) + 1);
    values[static_cast<std::size_t>(col.column_number)] = std::move(value);
    auto result = encode_index_key(table, idx, values);
    if (!result) {
        std::fprintf(stderr, "encode_one failed: %s\n",
                     result.status().message().c_str());
        return {};
    }
    return result.value();
}

void test_money() {
    Money m;
    m.scaled = 0;
    check(money_decimal(m) == "0.0000", "money 0");
    m.scaled = -1;
    check(money_decimal(m) == "-0.0001", "money -1");
    m.scaled = 10000;
    check(money_decimal(m) == "1.0000", "money 10000");
    m.scaled = -49053453453LL;
    check(money_decimal(m) == "-4905345.3453", "money negative fraction");
    m.scaled = std::numeric_limits<std::int64_t>::max();
    check(money_decimal(m) == "922337203685477.5807", "money INT64_MAX");
    m.scaled = std::numeric_limits<std::int64_t>::min();
    check(money_decimal(m) == "-922337203685477.5808", "money INT64_MIN");
}

void test_numeric() {
    check(numeric_decimal(numeric_from_decimal("0")) == "0", "numeric zero scale 0");
    check(numeric_decimal(numeric_from_decimal("0.0000")) == "0.0000",
          "numeric zero preserves scale");
    check(numeric_decimal(numeric_from_decimal("-0.0000")) == "0.0000",
          "numeric negative zero renders unsigned");
    check(numeric_decimal(numeric_from_decimal("123.45")) == "123.45",
          "numeric small scale");
    check(numeric_decimal(numeric_from_decimal("-0.0000354560")) == "-0.0000354560",
          "numeric leading fraction zeroes");
    check(numeric_decimal(numeric_from_decimal("8540982423.453")) == "8540982423.453",
          "numeric large integral part");
    check(numeric_decimal(numeric_from_decimal("1230.0")) == "1230.0",
          "numeric trailing scale zero");

    Numeric a = numeric_from_decimal("1.5");
    Numeric b = numeric_from_decimal("1.50");
    check(numeric_equal(a, b), "numeric equal across scales");
    check(numeric_compare(a, b) == 0, "numeric compare equal across scales");
    check(numeric_compare(numeric_from_decimal("-2"), numeric_from_decimal("1")) < 0,
          "numeric negative < positive");
    check(numeric_compare(numeric_from_decimal("-2"), numeric_from_decimal("-10")) > 0,
          "numeric negatives ordered by magnitude");
    check(numeric_compare(numeric_from_decimal("0"), numeric_from_decimal("-0.000")) == 0,
          "numeric signed zero equal");
    check(numeric_compare(numeric_from_decimal("0.001"), numeric_from_decimal("0.01")) < 0,
          "numeric scale alignment ordering");
}

void test_ext_datetime() {
    ExtDateTime v;
    v.days = 738944; // 2024-02-29 relative to 0001-01-01
    v.seconds = 23 * 3600 + 59 * 60 + 58;
    v.nanos = 123456700;
    check(format_ext_datetime(v) == "2024-02-29T23:59:58.123", "format ext datetime");

    std::array<std::uint8_t, 42> encoded{};
    check(encode_ext_datetime(v, encoded), "encode ext datetime");
    char expected_ext[43];
    std::snprintf(expected_ext, sizeof(expected_ext),
                  "%019lld:%012u%07u:7", static_cast<long long>(v.days),
                  v.seconds, v.nanos / 100u);
    std::vector<std::uint8_t> expected_ext_bytes(
        reinterpret_cast<const std::uint8_t*>(expected_ext),
        reinterpret_cast<const std::uint8_t*>(expected_ext) + 41);
    expected_ext_bytes.push_back(0x00);
    check_hex(std::vector<std::uint8_t>(encoded.begin(), encoded.end()),
              hex(expected_ext_bytes), "ext datetime byte layout");

    ExtDateTime decoded;
    check(decode_ext_datetime(encoded.data(), encoded.size(), decoded),
          "decode ext datetime");
    check(decoded.days == v.days && decoded.seconds == v.seconds && decoded.nanos == v.nanos,
          "ext datetime round trip");

    ExtDateTime min;
    min.days = 0;
    check(format_ext_datetime(min) == "0001-01-01T00:00:00.000", "ext minimum date");
    ExtDateTime max;
    max.days = 3652058; // 9999-12-31
    max.seconds = 86399;
    max.nanos = 999999900;
    check(format_ext_datetime(max) == "9999-12-31T23:59:59.999", "ext maximum date");

    // OLE conversion anchors.
    check(format_ole_datetime(0.0) == "1899-12-30T00:00:00.000", "ole day zero");
    check(format_ole_datetime(2.0) == "1900-01-01T00:00:00.000", "ole 1900-01-01");
    check(format_ole_datetime(45000.0) == "2023-03-15T00:00:00.000", "ole 2023-03-15");
    check(format_ole_datetime(45000.5) == "2023-03-15T12:00:00.000", "ole noon");

    ExtDateTime from_ole;
    check(ole_to_ext_datetime(45000.5, from_ole), "ole to ext");
    check(format_ext_datetime(from_ole) == "2023-03-15T12:00:00.000",
          "ole to ext civil date");

    double ole = 0;
    check(ext_datetime_to_ole(from_ole, ole), "ext to ole");
    check(std::fabs(ole - 45000.5) < 1e-9, "ext to ole value");

    check(!ole_to_ext_datetime(std::numeric_limits<double>::infinity(), from_ole),
          "ole rejects infinity");
    check(format_ole_datetime(std::numeric_limits<double>::quiet_NaN()).empty(),
          "format rejects NaN");
}

void test_collation_resolution() {
    auto r = collation_kind(1033, 0);
    check(r.ok() && r.value() == CollationKind::GeneralLegacy, "(1033,0) legacy");
    r = collation_kind(1033, 1);
    check(r.ok() && r.value() == CollationKind::General, "(1033,1) general");
    r = collation_kind(1033, -1);
    check(r.ok() && r.value() == CollationKind::General97, "(1033,-1) general 97");
    // Jackcess readSortOrder() maps 0 to the Jet4 default (General Legacy).
    r = collation_kind(0, 0);
    check(r.ok() && r.value() == CollationKind::GeneralLegacy, "(0,0) default legacy");
    r = collation_kind(1033, 2);
    check(!r.ok() && r.status().code() == ErrorCode::UnsupportedSortOrder,
          "unknown version rejected");
    r = collation_kind(1041, 0);
    check(!r.ok() && r.status().code() == ErrorCode::UnsupportedSortOrder,
          "Simple/Unicode sort order rejected");
    check(std::string(collation_name(CollationKind::GeneralLegacy)).find("General Legacy") !=
              std::string::npos,
          "collation name");
}

void expect_text_body(const std::string& text, CollationKind kind,
                      const std::string& expected, const std::string& what) {
    auto encoded = encode_text_key(text, true, kind);
    if (!encoded) {
        check(false, what + ": " + encoded.status().message());
        return;
    }
    check_hex(encoded.value(), expected, what);
}

void test_collation_vectors() {
    // Access-authored keys from Jackcess IndexCodesTest (the "7f" start flag
    // is supplied by encode_index_key, so the bodies below omit it).
    expect_text_body("AA", CollationKind::GeneralLegacy, "4a4a0100", "legacy AA");
    expect_text_body("AA", CollationKind::General, "0e020e020100", "general AA");
    expect_text_body("AA", CollationKind::General97, "606000", "general 97 AA");
    expect_text_body("AA AA", CollationKind::GeneralLegacy, "4a4a074a4a0100",
                     "legacy AA AA");
    expect_text_body("AA AA", CollationKind::General, "0e020e0207020e020e020100",
                     "general AA AA");
    expect_text_body("-", CollationKind::General, "010101018007068200", "general dash");

    // U+3041 has the crazy flag set, U+3042 does not.
    expect_text_body("\xe3\x81\x81", CollationKind::General,
                     "7f02010101a0ff0280ff8000", "general U+3041");
    expect_text_body("\xe3\x81\x82", CollationKind::General,
                     "7f02010101ff0280ff8000", "general U+3042");

    // General surrogates: four high-surrogate runs, one with no weight.
    expect_text_body("\xf0\x90\x80\x80" "aa", CollationKind::General,
                     "b002b4f80e020e02013f3f00", "general U+10000 pair");
    expect_text_body("\xf0\x9f\x98\x80" "aa", CollationKind::General,
                     "b03fb6fc0e020e02013f3f00", "general U+1F600 pair");
    expect_text_body("\xf0\xa0\x80\x80" "aa", CollationKind::General,
                     "fe02b4f80e020e02013e3f00", "general U+20000 pair");
    expect_text_body("\xf0\xb0\x80\x80" "aa", CollationKind::General,
                     "b4f80e020e02013f00", "general U+30000 pair ignored high");
    expect_text_body("\xf3\xb0\x80\x80" "aa", CollationKind::General,
                     "ff02b4f80e020e02013e3f00", "general U+F0000 pair");
    expect_text_body("\xf4\x8f\xbf\xbf" "aa", CollationKind::General,
                     "ff81b8ff0e020e02013e3f00", "general U+10FFFF pair");
    expect_text_body("a\xf0\xa0\x80\x80" "a", CollationKind::General,
                     "0e02fe02b4f80e0201023e3f00", "general pair mid-string");

    // Legacy ignores both surrogate halves entirely.
    expect_text_body("\xf0\x90\x80\x80" "aa", CollationKind::GeneralLegacy,
                     "4a4a0100", "legacy ignores U+10000");
    expect_text_body("aa\xf4\x8f\xbf\xbf" "a", CollationKind::GeneralLegacy,
                     "4a4a4a0100", "legacy ignores U+10FFFF");
}

void test_index_vectors() {
    // Integer family.  Ground truth from the Access-built index in
    // V2000/testIndexCodesV2000.mdb (Table2/Table3/Table9/Table10).
    check_hex(encode_one(column(0x01), true), "7f00", "index boolean true asc");
    check_hex(encode_one(column(0x01), false), "7fff", "index boolean false asc");
    check_hex(encode_one(column(0x01), true, true), "80ff", "index boolean true desc");
    check_hex(encode_one(column(0x02), std::uint8_t{0}), "7f00", "index byte 0");
    check_hex(encode_one(column(0x02), std::uint8_t{42}), "7f2a", "index byte 42");
    check_hex(encode_one(column(0x03), std::int16_t{-32400}), "7f0170",
              "index int -32400");
    check_hex(encode_one(column(0x03), std::int16_t{0}), "7f8000", "index int 0");
    check_hex(encode_one(column(0x04), std::int32_t{-84533}), "7f7ffeb5cb",
              "index long -84533");
    check_hex(encode_one(column(0x04), std::int32_t{0}), "7f80000000", "index long 0");

    // Floating point.  -4905345.5 is exact in both formats.
    check_hex(encode_one(column(0x06), -4905345.5f), "7f356a4cfc",
              "index float -4905345.5");
    check_hex(encode_one(column(0x06), 0.0f), "7f80000000", "index float 0");
    check_hex(encode_one(column(0x07), -349809345.0), "7f3e4b26553effffff",
              "index double -349809345.0");
    check_hex(encode_one(column(0x07), 0.0), "7f8000000000000000", "index double 0");

    // MONEY: scaled int64, first bit flipped.
    Money money;
    money.scaled = -49053453453LL;
    check_hex(encode_one(column(0x05), money), "7f7ffffff4942fb373",
              "index money -4905345.3453");
    money.scaled = 0;
    check_hex(encode_one(column(0x05), money), "7f8000000000000000", "index money 0");

    // NUMERIC uses the Jet4 legacy descriptor.  Ground truth from Table7.
    Numeric num = numeric_from_decimal("-23.0000000000");
    check_hex(encode_one(column(0x10), num),
              "7f00ffffffffffffffffffffffca72ee83ff", "index numeric -23");
    num = numeric_from_decimal("0");
    check_hex(encode_one(column(0x10), num),
              "7fff00000000000000000000000000000000", "index numeric 0");

    // GUID: canonical component order, segmented binary encoding.
    Guid guid{};
    const std::uint8_t file_order[16] = {0x7b, 0x9b, 0xc4, 0x0f, 0x56, 0xe6, 0x28, 0x42,
                                         0xae, 0xdc, 0xdf, 0x8b, 0xdf, 0x4c, 0x4a, 0x64};
    std::memcpy(guid.b, file_order, 16);
    check_hex(encode_one(column(0x0F), guid),
              "7f0fc49b7be656422809aedcdf8bdf4c4a6408", "index guid");
    Guid zero{};
    check_hex(encode_one(column(0x0F), zero),
              "7f000000000000000009000000000000000008", "index zero guid");
    Guid ones{};
    std::memset(ones.b, 0xFF, 16);
    check_hex(encode_one(column(0x0F), ones),
              "7fffffffffffffffff09ffffffffffffffff08", "index all-FF guid");

    // Binary segmented encoding (Jackcess writeGeneralBinaryEntry).
    std::vector<std::uint8_t> empty;
    check_hex(encode_one(column(0x09), empty), "7f", "index empty binary");
    std::vector<std::uint8_t> three = {0x01, 0x02, 0x03};
    check_hex(encode_one(column(0x09), three),
              "7f010203000000000003", "index 3-byte binary");
    std::vector<std::uint8_t> nine = {0x01, 0x02, 0x03, 0x04, 0x05,
                                      0x06, 0x07, 0x08, 0x09};
    check_hex(encode_one(column(0x09), nine),
              "7f010203040506070809090000000000000001",
              "index 9-byte binary spans two segments");
    check_hex(encode_one(column(0x09), three, true),
              "80fefdfcfffffffffffc", "index 3-byte binary descending");

    // TEXT keys embed the collation body after the start flag.
    TableDef text_table;
    text_table.name = "t";
    ColumnDef text_col = column(0x0A);
    text_col.precision_scale_or_sort = 1033u; // General Legacy, version 0
    text_table.columns = {text_col};
    IndexDef text_idx = index(1);
    std::vector<Value> text_values(2);
    text_values[1] = std::string("AA");
    auto text_key = encode_index_key(text_table, text_idx, text_values);
    check(text_key.ok(), "text index key encodes");
    if (text_key.ok()) check_hex(text_key.value(), "7f4a4a0100", "text index key");

    // An unsupported sort order must fail loudly rather than emit a key whose
    // ordering we cannot guarantee.
    ColumnDef simple_col = column(0x0A);
    simple_col.precision_scale_or_sort = 1041u; // Simple sort order
    TableDef simple_table;
    simple_table.name = "t";
    simple_table.columns = {simple_col};
    auto bad = encode_index_key(simple_table, text_idx, text_values);
    check(!bad.ok() && bad.status().code() == ErrorCode::UnsupportedSortOrder,
          "unsupported text sort order rejected");

    // EXT_DATE_TIME key: five 8-byte blocks, each followed by 0x09, then the
    // final two data bytes and the ascending trailer.
    ExtDateTime ext;
    ext.days = 738944;
    ext.seconds = 0;
    ext.nanos = 0;
    std::array<std::uint8_t, 42> ext_bytes{};
    check(encode_ext_datetime(ext, ext_bytes), "ext encode for index");
    auto slice_hex = [](const std::uint8_t* data, std::size_t len) {
        return hex(std::vector<std::uint8_t>(data, data + len));
    };
    std::string expected = "7f";
    for (int block = 0; block < 5; ++block) {
        expected += slice_hex(ext_bytes.data() + block * 8, 8);
        expected += "09";
    }
    expected += slice_hex(ext_bytes.data() + 40, 2);
    expected += "00000000000002";
    check_hex(encode_one(column(0x14), ext), expected, "ext datetime index key asc");

    // Descending flips the value bytes and the trailer, never the separators.
    std::array<std::uint8_t, 42> flipped = ext_bytes;
    for (auto& b : flipped) b = static_cast<std::uint8_t>(~b);
    std::string expected_desc = "80";
    for (int block = 0; block < 5; ++block) {
        expected_desc += slice_hex(flipped.data() + block * 8, 8);
        expected_desc += "09";
    }
    expected_desc += slice_hex(flipped.data() + 40, 2);
    expected_desc += "fffffffffffffd";
    check_hex(encode_one(column(0x14), ext, true), expected_desc,
              "ext datetime index key desc");

    // Null values use the per-column null flag and no value bytes.
    check_hex(encode_one(column(0x04), std::monostate{}), "00", "index null asc");
    check_hex(encode_one(column(0x04), std::monostate{}, true), "ff", "index null desc");
}

void test_truncated_text_key() {
    // 200 x U+3041 general: Access keeps 508 bytes and appends the 2-byte
    // digest of the discarded bytes.  Expected key from Jackcess
    // IndexCodesTest.testTruncatedKey (start flag included).
    std::string text;
    for (int i = 0; i < 200; ++i) text += "\xe3\x81\x81";
    ColumnDef col = column(0x0A);
    col.precision_scale_or_sort = 1033u | (1u << 24); // General, version 1
    TableDef table;
    table.name = "t";
    table.columns = {col};
    IndexDef idx = index(1);
    std::vector<Value> values(2);
    values[1] = text;
    auto key = encode_index_key(table, idx, values);
    check(key.ok(), "truncated text key encodes");
    if (!key.ok()) return;
    check(key.value().size() == 510, "truncated key length");
    const std::string expected =
        "7f7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f02"
        "7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f"
        "027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f02"
        "7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f"
        "027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f02"
        "7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f"
        "027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f02"
        "7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f"
        "027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f02"
        "7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f"
        "027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f02"
        "7f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f027f"
        "027f027f02010101aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaa8ff0280808080808080808080808080808080808080808080"
        "80808080808080ff8080808080d06b";
    check_hex(key.value(), expected, "truncated text key");
}

} // namespace

int main() {
    test_money();
    test_numeric();
    test_ext_datetime();
    test_collation_resolution();
    test_collation_vectors();
    test_index_vectors();
    test_truncated_text_key();

    std::printf("types: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

#include "jet4/index_key.h"
#include "jet4/collation.h"
#include "jet4/datetime.h"
#include "jet4/endian.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace jet4 {

// Key truncation digest (Jackcess IndexData.truncateEntryBytes): a
// non-reflected CRC-16 step with polynomial 0x8005 over the discarded bytes,
// keeping the register in on-disk byte order.
static std::uint16_t key_digest(const std::uint8_t* data, std::size_t len) {
    static const std::array<std::uint16_t, 256> table = [] {
        std::array<std::uint16_t, 256> t{};
        for (int i = 0; i < 256; ++i) {
            unsigned reg = static_cast<unsigned>(i) << 8;
            for (int j = 0; j < 8; ++j) {
                reg = ((reg << 1) & 0xFFFFu) ^
                      (((reg & 0x8000u) != 0) ? 0x8005u : 0u);
            }
            t[static_cast<std::size_t>(i)] =
                static_cast<std::uint16_t>(((reg & 0xFFu) << 8) | (reg >> 8));
        }
        return t;
    }();
    std::uint16_t digest = 0;
    for (std::size_t i = 0; i < len; ++i) {
        digest = static_cast<std::uint16_t>(
            ((digest >> 8) ^ table[digest & 0xFF] ^ data[i]) & 0xFFFFu);
    }
    return digest;
}

static void write_be(std::vector<std::uint8_t>& out, const std::uint8_t* p, size_t n) {
    out.insert(out.end(), p, p + n);
}

static void append_u16_be(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back((v >> 8) & 0xFF);
    out.push_back(v & 0xFF);
}

static void append_u32_be(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back((v >> 24) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back(v & 0xFF);
}

static void append_u64_be(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 7; i >= 0; --i) out.push_back((v >> (i*8)) & 0xFF);
}

static void append_i64_be(std::vector<std::uint8_t>& out, std::int64_t v, bool ascending) {
    std::uint64_t u = (std::uint64_t)v;
    std::uint8_t b[8];
    for (int i = 7; i >= 0; --i) { b[i] = u & 0xFF; u >>= 8; }
    // IntegerColumnDescriptor: flip the first bit, then, for descending,
    // invert every byte.
    b[0] ^= 0x80;
    if (!ascending) {
        for (int i = 0; i < 8; ++i) b[i] = static_cast<std::uint8_t>(~b[i]);
    }
    out.insert(out.end(), b, b + 8);
}

static void append_double_be(std::vector<std::uint8_t>& out, double d, bool ascending) {
    std::uint64_t u;
    std::memcpy(&u, &d, 8);
    // big-endian
    std::uint8_t b[8];
    for (int i = 7; i >= 0; --i) { b[i] = u & 0xFF; u >>= 8; }
    bool negative = (b[0] & 0x80) != 0;
    if (!negative) b[0] ^= 0x80;
    if (negative == ascending) {
        for (int i = 0; i < 8; ++i) b[i] = (std::uint8_t)(~b[i]);
    }
    out.insert(out.end(), b, b + 8);
}

// General binary entry encoding (Jackcess writeGeneralBinaryEntry): 8-byte
// segments, each followed by a length byte (9 means "more data follows").
// Descending inverts the data bytes and the final length byte, but never the
// intermediate 0x09 marker.
static void append_binary_segmented(std::vector<std::uint8_t>& out,
                                    const std::uint8_t* data, size_t len,
                                    bool ascending) {
    size_t pos = 0;
    size_t remaining = len;
    while (remaining > 8) {
        std::uint8_t seg[9] = {0};
        std::memcpy(seg, data + pos, 8);
        if (!ascending) {
            for (int i = 0; i < 8; ++i) seg[i] = static_cast<std::uint8_t>(~seg[i]);
        }
        seg[8] = 0x09;
        out.insert(out.end(), seg, seg + 9);
        pos += 8;
        remaining -= 8;
    }
    if (remaining > 0) {
        std::uint8_t seg[9] = {0};
        std::memcpy(seg, data + pos, remaining);
        seg[8] = static_cast<std::uint8_t>(remaining);
        if (!ascending) {
            for (int i = 0; i < 9; ++i) seg[i] = static_cast<std::uint8_t>(~seg[i]);
        }
        out.insert(out.end(), seg, seg + 9);
    }
}

static Result<std::vector<std::uint8_t>> encode_index_key_impl(
        const TableDef& table, const IndexDef& index,
        const std::vector<Value>& values, std::size_t provided) {
    std::vector<std::uint8_t> key;
    auto type_error = [&]() -> Status {
        return Status(ErrorCode::InvalidArgument, "index value type mismatch",
                      ErrorContext{table.name, "", 0, 0, ""});
    };
    for (size_t ci = 0; ci < index.column_numbers.size(); ++ci) {
        std::uint16_t colnum = index.column_numbers[ci];
        bool ascending = (ci < index.descending.size()) ? !index.descending[ci] : true;
        const ColumnDef* col = nullptr;
        for (const auto& c : table.columns) if (c.column_number == colnum) { col = &c; break; }
        if (!col) return Status(ErrorCode::CorruptFile, "index column not found");
        if (ci >= provided) {
            // MIN_VALUE sentinel for a partial-key search (see header).
            key.push_back(0x00);
            continue;
        }

        Value v = std::monostate{};
        if (colnum < values.size()) v = values[colnum];

        // start flag
        bool isNull = std::holds_alternative<std::monostate>(v);
        if (col->type == 0x01) isNull = false; // boolean never null
        if (isNull) {
            key.push_back(ascending ? 0x00 : 0xFF);
            continue;
        } else {
            key.push_back(ascending ? 0x7F : 0x80);
        }

        if (col->type == 0x01) { // BOOLEAN
            const bool* bv = std::get_if<bool>(&v);
            if (!bv) return type_error();
            if (ascending) key.push_back(*bv ? 0x00 : 0xFF);
            else key.push_back(*bv ? 0xFF : 0x00);
        } else if (col->type == 0x02) { // BYTE
            const std::uint8_t* b = std::get_if<std::uint8_t>(&v);
            if (!b) return type_error();
            if (ascending) key.push_back(*b);
            else key.push_back((std::uint8_t)(0xFF - *b));
        } else if (col->type == 0x03) { // INT
            const std::int16_t* iv = std::get_if<std::int16_t>(&v);
            if (!iv) return type_error();
            std::uint8_t b[2] = { (std::uint8_t)((*iv >> 8) & 0xFF), (std::uint8_t)(*iv & 0xFF) };
            b[0] ^= 0x80;
            if (!ascending) for (int i = 0; i < 2; ++i) b[i] = (std::uint8_t)(~b[i]);
            key.insert(key.end(), b, b + 2);
        } else if (col->type == 0x04) { // LONG
            const std::int32_t* iv = std::get_if<std::int32_t>(&v);
            if (!iv) return type_error();
            std::uint8_t b[4];
            std::uint32_t u = (std::uint32_t)*iv;
            for (int i = 3; i >= 0; --i) { b[i] = u & 0xFF; u >>= 8; }
            b[0] ^= 0x80;
            if (!ascending) for (int i = 0; i < 4; ++i) b[i] = (std::uint8_t)(~b[i]);
            key.insert(key.end(), b, b + 4);
        } else if (col->type == 0x05) { // MONEY (IntegerColumnDescriptor)
            const Money* m = std::get_if<Money>(&v);
            if (!m) return type_error();
            append_i64_be(key, m->scaled, ascending);
        } else if (col->type == 0x06) { // FLOAT
            const float* fp = std::get_if<float>(&v);
            if (!fp) return type_error();
            float f = *fp;
            std::uint32_t u;
            std::memcpy(&u, &f, 4);
            // big-endian
            std::uint8_t b[4];
            for (int i = 3; i >= 0; --i) { b[i] = u & 0xFF; u >>= 8; }
            bool negative = (b[0] & 0x80) != 0;
            if (!negative) b[0] ^= 0x80;
            if (negative == ascending) for (int i = 0; i < 4; ++i) b[i] = (std::uint8_t)(~b[i]);
            key.insert(key.end(), b, b + 4);
        } else if (col->type == 0x07 || col->type == 0x08) { // DOUBLE / DATE
            double d = 0;
            if (const double* dp = std::get_if<double>(&v)) d = *dp;
            else if (const DateTime* dtp = std::get_if<DateTime>(&v)) d = dtp->ole;
            else return type_error();
            append_double_be(key, d, ascending);
        } else if (col->type == 0x09 || col->type == 0x11) { // BINARY / BIG_BINARY
            const auto* bv = std::get_if<std::vector<std::uint8_t>>(&v);
            if (!bv) return type_error();
            append_binary_segmented(key, bv->data(), bv->size(), ascending);
        } else if (col->type == 0x0A || col->type == 0x0C) { // TEXT / MEMO
            const std::string* sp = std::get_if<std::string>(&v);
            if (!sp) return type_error();
            const std::string& s = *sp;
            auto kind = collation_kind(col->sort_order(), col->sort_order_version());
            if (!kind) {
                return Status(ErrorCode::UnsupportedSortOrder,
                              kind.status().message(),
                              ErrorContext{table.name, col->name});
            }
            auto body = encode_text_key(s, ascending, kind.value());
            if (!body) {
                Status status = body.status();
                return Status(status.code(), status.message(),
                              ErrorContext{table.name, col->name});
            }
            key.insert(key.end(), body.value().begin(), body.value().end());
        } else if (col->type == 0x0F) { // GUID
            const Guid* gp = std::get_if<Guid>(&v);
            if (!gp) return type_error();
            const Guid& g = *gp;
            // The file stores the first three GUID components little-endian;
            // index entries use the canonical (textual) component order.
            std::uint8_t logical[16];
            std::memcpy(logical, g.b, 16);
            std::swap(logical[0], logical[3]);
            std::swap(logical[1], logical[2]);
            std::swap(logical[4], logical[5]);
            std::swap(logical[6], logical[7]);
            append_binary_segmented(key, logical, 16, ascending);
        } else if (col->type == 0x10) { // NUMERIC (LegacyFixedPointColumnDescriptor)
            const Numeric* np = std::get_if<Numeric>(&v);
            if (!np) return type_error();
            {
                const Numeric& n = *np;
                std::uint8_t b[17];
                b[0] = n.negative ? 0x80 : 0x00;
                for (int i = 0; i < 16; ++i) b[1 + i] = n.magnitude[static_cast<std::size_t>(i)];
                // Jet4 (V4) uses LEGACY_NUMERIC_INDEXES: invert first when the
                // sign and direction agree, then rewrite the sign byte.
                const bool is_negative = n.negative;
                if (is_negative == ascending) {
                    for (int i = 0; i < 17; ++i) b[i] = static_cast<std::uint8_t>(~b[i]);
                }
                b[0] = is_negative ? 0x00 : 0xFF;
                key.insert(key.end(), b, b + 17);
            }
        } else if (col->type == 0x13) { // BIG_INT
            const std::int64_t* ip = std::get_if<std::int64_t>(&v);
            if (!ip) return type_error();
            append_i64_be(key, *ip, ascending);
        } else if (col->type == 0x14) { // EXT_DATE_TIME
            const ExtDateTime* ep = std::get_if<ExtDateTime>(&v);
            if (!ep) return type_error();
            {
                std::array<std::uint8_t, 42> encoded{};
                if (!encode_ext_datetime(*ep, encoded)) {
                    return Status(ErrorCode::InvalidArgument,
                                  "EXT_DATE_TIME value out of range");
                }
                if (!ascending) {
                    for (auto& byte : encoded) byte = static_cast<std::uint8_t>(~byte);
                }
                for (int block = 0; block < 5; ++block) {
                    key.insert(key.end(), encoded.begin() + block * 8,
                               encoded.begin() + block * 8 + 8);
                    key.push_back(0x09);
                }
                key.push_back(encoded[40]);
                key.push_back(encoded[41]);
                if (ascending) {
                    const std::uint8_t trailer[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02};
                    key.insert(key.end(), trailer, trailer + 7);
                } else {
                    const std::uint8_t trailer[7] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFD};
                    key.insert(key.end(), trailer, trailer + 7);
                }
            }
        }
    }

    // truncation
    if (key.size() > 510) {
        std::uint16_t digest = key_digest(key.data() + 508, key.size() - 508 - 1);
        key.resize(508);
        append_u16_be(key, digest);
    }
    return key;
}

Result<std::vector<std::uint8_t>> encode_index_key(const TableDef& table,
                                                  const IndexDef& index,
                                                  const std::vector<Value>& values) {
    return encode_index_key_impl(table, index, values,
                                 static_cast<std::size_t>(-1));
}

Result<std::vector<std::uint8_t>> encode_index_key_prefix(
        const TableDef& table, const IndexDef& index,
        const std::vector<Value>& values, std::size_t prefix_count) {
    if (prefix_count == 0 || prefix_count > index.column_numbers.size()) {
        return Status(ErrorCode::InvalidArgument,
                      "prefix_count out of range for index");
    }
    return encode_index_key_impl(table, index, values, prefix_count);
}

bool index_entry_is_null(const TableDef& table, const IndexDef& index,
                         const std::vector<Value>& values) {
    if (index.column_numbers.empty()) return false;
    for (std::uint16_t colnum : index.column_numbers) {
        const ColumnDef* col = nullptr;
        for (const auto& c : table.columns)
            if (c.column_number == colnum) { col = &c; break; }
        if (col != nullptr && col->type == 0x01) return false; // BOOLEAN never null
        if (colnum < values.size() &&
            !std::holds_alternative<std::monostate>(values[colnum])) {
            return false;
        }
    }
    return true;
}

} // namespace jet4
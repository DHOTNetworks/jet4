#include "jet4/row.h"
#include "jet4/tdef.h"
#include "jet4/endian.h"
#include "jet4/page.h"
#include "jet4/bytes.h"
#include "jet4/datetime.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace jet4 {

static std::string cp1252_to_utf8(const std::uint8_t* data, std::size_t len) {
    std::string out;
    out.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        std::uint8_t c = data[i];
        if (c < 0x80) { out.push_back((char)c); }
        else if (c >= 0xA0) {
            // Latin-1 -> UTF-8
            out.push_back((char)(0xC0 | (c >> 6)));
            out.push_back((char)(0x80 | (c & 0x3F)));
        } else {
            // cp1252 special range 0x80-0x9F
            static const char* map[] = {
                "\xE2\x82\xAC", nullptr, "\xE2\x80\x9A", "\xC6\x92", "\xE2\x80\x9E",
                "\xE2\x80\xA6", "\xE2\x80\xA0", "\xE2\x80\xA1", "\xCB\x86", "\xE2\x80\xB0",
                "\xC5\xA0", "\xE2\x80\xB9", "\xC5\x92", nullptr, "\xC5\xBD", nullptr,
                nullptr, "\xE2\x80\x98", "\xE2\x80\x99", "\xE2\x80\x9C", "\xE2\x80\x9D",
                "\xE2\x80\xA2", "\xE2\x80\x93", "\xE2\x80\x94", "\xCB\x9C", "\xE2\x84\xA2",
                "\xC5\xA1", "\xE2\x80\xBA", "\xC5\x93", nullptr, "\xC5\xBE", "\xC5\xB8"
            };
            int idx = c - 0x80;
            if (map[idx]) out += map[idx];
            else out.push_back('?');
        }
    }
    return out;
}

static void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// Decode UTF-16LE, combining surrogate pairs into one code point.  Unpaired
// surrogates become U+FFFD so the output is always valid UTF-8.
static std::string utf16le_to_utf8(const std::uint8_t* data, std::size_t len) {
    std::string out;
    for (std::size_t i = 0; i + 1 < len; i += 2) {
        std::uint32_t cp = read_u16_le(data + i);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < len) {
            std::uint32_t lo = read_u16_le(data + i + 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            } else {
                cp = 0xFFFD;
            }
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        append_utf8(out, cp);
    }
    return out;
}

static bool looks_like_utf16le(const std::uint8_t* data, std::size_t len) {
    if (len < 2 || (len % 2) != 0) return false;
    bool has_nonzero = false;
    for (std::size_t i = 0; i < len; i += 2) {
        if (data[i] != 0) has_nonzero = true;
        if (data[i+1] != 0) return false;
    }
    return has_nonzero;
}

static std::string utf16le_bytes_to_utf8(const std::uint8_t* data, std::size_t len) {
    return utf16le_to_utf8(data, len);
}

static void decode_text_segment(const std::uint8_t* data, std::size_t start, std::size_t end,
                               bool compressed, std::string& out) {
    if (end <= start) return;
    if (compressed) {
        std::size_t n = end - start;
        std::vector<std::uint8_t> tmp(n * 2);
        for (std::size_t i = 0; i < n; ++i) {
            tmp[i * 2] = data[start + i];
            tmp[i * 2 + 1] = 0;
        }
        out += utf16le_bytes_to_utf8(tmp.data(), tmp.size());
    } else {
        out += utf16le_bytes_to_utf8(data + start, end - start);
    }
}

static std::string decode_jet_text(const std::uint8_t* data, std::size_t len) {
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
        std::string out;
        std::size_t dataStart = 2;
        std::size_t dataEnd = 2;
        bool inCompressed = true;
        while (dataEnd < len) {
            if (data[dataEnd] == 0x00) {
                decode_text_segment(data, dataStart, dataEnd, inCompressed, out);
                inCompressed = !inCompressed;
                ++dataEnd;
                dataStart = dataEnd;
            } else {
                ++dataEnd;
            }
        }
        decode_text_segment(data, dataStart, dataEnd, inCompressed, out);
        return out;
    }
    return utf16le_bytes_to_utf8(data, len);
}

static Result<Value> decode_fixed(const std::string& table_name,
                                 const ColumnDef& col,
                                 const std::uint8_t* p, std::size_t avail) {
    auto need = [&](std::size_t n) -> std::optional<Status> {
        if (avail < n) {
            return Status(ErrorCode::CorruptFile, "fixed value truncated",
                          ErrorContext{table_name, col.name, 0, 0, ""});
        }
        return std::nullopt;
    };
    auto truncated = [&]() -> Result<Value> {
        return Status(ErrorCode::CorruptFile, "fixed value truncated",
                      ErrorContext{table_name, col.name, 0, 0, ""});
    };

    switch (col.type) {
        case 0x01: // BOOLEAN handled via mask, not here
            return Value{false};
        case 0x02: { // BYTE
            if (need(1)) return truncated();
            return Value{*p};
        }
        case 0x03: { // INT
            if (need(2)) return truncated();
            return Value{(std::int16_t)read_u16_le(p)};
        }
        case 0x04: { // LONG
            if (need(4)) return truncated();
            return Value{(std::int32_t)read_u32_le(p)};
        }
        case 0x05: { // MONEY: signed 64-bit, scale 4
            if (need(8)) return truncated();
            std::uint64_t u = 0;
            for (int i = 0; i < 8; ++i) u |= (std::uint64_t)p[i] << (i*8);
            std::int64_t v; std::memcpy(&v, &u, 8);
            return Value{Money{v}};
        }
        case 0x06: { float f; if (need(4)) return truncated(); std::memcpy(&f, p, 4); return Value{f}; }
        case 0x07: { double d; if (need(8)) return truncated(); std::memcpy(&d, p, 8); return Value{d}; }
        case 0x08: { double d; if (need(8)) return truncated(); std::memcpy(&d, p, 8); return Value{DateTime{d}}; }
        case 0x09: { // BINARY fixed
            if (need(col.size)) return truncated();
            std::vector<std::uint8_t> v(p, p + col.size);
            return Value{v};
        }
        case 0x0A: { // TEXT fixed
            // Jet pads fixed text to the declared width.  Jackcess returns the
            // padded value verbatim; do not trim here, or round-tripping and
            // canonical comparison silently lose the padding.
            if (need(col.size)) return truncated();
            return Value{decode_jet_text(p, col.size)};
        }
        case 0x0F: { // GUID
            if (need(16)) return truncated();
            Guid g; std::memcpy(g.b, p, 16); return Value{g};
        }
        case 0x10: { // NUMERIC: sign byte + 16-byte magnitude, 4-byte LE groups
            if (need(17)) return truncated();
            Numeric n;
            n.negative = p[0] != 0;
            for (int group = 0; group < 4; ++group) {
                const std::uint8_t* g = p + 1 + group * 4;
                n.magnitude[group * 4 + 0] = g[3];
                n.magnitude[group * 4 + 1] = g[2];
                n.magnitude[group * 4 + 2] = g[1];
                n.magnitude[group * 4 + 3] = g[0];
            }
            n.scale = col.scale();
            return Value{n};
        }
        case 0x11: { // BIG_BINARY
            std::size_t n = col.size ? col.size : 3992;
            if (need(n)) return truncated();
            std::vector<std::uint8_t> v(p, p + n);
            return Value{v};
        }
        case 0x12: { // COMPLEX_TYPE
            return Status(ErrorCode::UnsupportedComplexType,
                          "COMPLEX_TYPE values are not supported",
                          ErrorContext{table_name, col.name, 0, 0, ""});
        }
        case 0x13: { // BIG_INT
            if (need(8)) return truncated();
            std::uint64_t u = 0;
            for (int i = 0; i < 8; ++i) u |= (std::uint64_t)p[i] << (i*8);
            std::int64_t v; std::memcpy(&v, &u, 8);
            return Value{v};
        }
        case 0x14: { // EXT_DATE_TIME (42 bytes, ASCII fields)
            if (need(42)) return truncated();
            ExtDateTime value;
            if (!decode_ext_datetime(p, 42, value)) {
                return Status(ErrorCode::CorruptFile, "invalid EXT_DATE_TIME value",
                              ErrorContext{table_name, col.name, 0, 0, ""});
            }
            return Value{value};
        }
        default:
            return Status(ErrorCode::CorruptFile, "unsupported fixed column type",
                          ErrorContext{table_name, col.name, 0, 0, ""});
    }
}

static Result<Value> decode_var(const TableDef& table, const ColumnDef& col,
                        const std::uint8_t* data, std::size_t len,
                        const std::function<Page(std::uint32_t)>& read_page,
                        std::vector<LvalPage>* lval_pages,
                        std::vector<LvalValueInfo>* lval_values = nullptr) {
    if (col.type == 0x0C || col.type == 0x0B) { // MEMO/OLE -> LVAL
        // LVAL definition layout (Jackcess LongValueColumnImpl):
        //   bytes 0-3: length | (type << 24), type 0x80 = inline on this
        //     page, 0x40 = single other page, 0x00 = chained other pages;
        //   byte 4: first row on first LVAL page; bytes 5-7: page number
        //     (24-bit big-endian); bytes 8-11: write stamp (ignored here);
        //   inline values follow at byte 12.
        // Unlike Jackcess (which warns and returns partial data on a short
        // read), truncated definitions/chains are hard errors here so a
        // corrupt value can never masquerade as a short valid one.
        if (len < 12) {
            return Status(ErrorCode::TruncatedLongValue, "long-value definition truncated",
                          ErrorContext{table.name, col.name, 0, 0, ""});
        }
        std::uint32_t lwf = read_u32_le(data);
        std::uint8_t type = (lwf >> 24) & 0xC0;
        std::uint32_t length = lwf & 0x3FFFFFFF;
        std::uint8_t first_row = data[4];
        std::uint32_t first_page = read_u24_le(data + 5);
        // write_stamp at 8 (ignore)
        if (lval_values) {
            LvalValueInfo info;
            info.column_number = col.column_number;
            info.kind = (type == 0x80) ? 0 : (type == 0x40) ? 1 : 2;
            info.length = length;
            info.first_page = (info.kind == 0) ? 0 : first_page;
            info.first_row = first_row;
            lval_values->push_back(info);
        }
        // A zero-length long value is a present-but-empty value, not null:
        // null is expressed solely by the row's null mask.  Decoding it as
        // null would silently turn "" into NULL on a read/write round trip.
        if (length == 0) {
            if (col.type == 0x0C) return Value{std::string{}};
            return Value{std::vector<std::uint8_t>{}};
        }
        auto lval_error = [&](ErrorCode code, const char* msg) -> Result<Value> {
            return Status(code, msg, ErrorContext{table.name, col.name, 0, 0, ""});
        };
        Bytes payload;
        if (type == 0x80) { // THIS_PAGE inline
            if (12 + (std::size_t)length > len) {
                return lval_error(ErrorCode::TruncatedLongValue, "inline long value truncated");
            }
            payload.assign(data + 12, data + 12 + length);
        } else if (type == 0x40) { // OTHER_PAGE single
            if (first_page == 0) return lval_error(ErrorCode::TruncatedLongValue, "long value page missing");
            if (lval_pages) lval_pages->push_back({col.column_number, first_page, first_row});
            Page pg = read_page(first_page);
            if (pg.type() != 0x01) return lval_error(ErrorCode::TruncatedLongValue, "long value page is not a data page");
            if (pg.num_rows() > (PAGE_SIZE - 14) / 2 || first_row >= pg.num_rows())
                return lval_error(ErrorCode::TruncatedLongValue, "long value row out of range");
            std::uint16_t s = pg.slot_offset(first_row);
            std::uint16_t e = (first_row == 0) ? 4096 : pg.slot_offset(first_row - 1);
            if (s >= e || e > 4096) return lval_error(ErrorCode::TruncatedLongValue, "long value row bounds bad");
            std::vector<std::uint8_t> body(pg.data.begin() + s, pg.data.begin() + e);
            if (body.size() < length) return lval_error(ErrorCode::TruncatedLongValue, "single-page long value truncated");
            payload.assign(body.begin(), body.begin() + length);
        } else { // OTHER_PAGES chain
            std::uint32_t cur_page = first_page;
            std::uint8_t cur_row = first_row;
            std::uint32_t remaining = length;
            std::set<std::pair<std::uint32_t,std::uint8_t>> seen;
            while (remaining > 0) {
                if (cur_page == 0) return lval_error(ErrorCode::TruncatedLongValue, "long value chain ended early");
                if (!seen.insert({cur_page, cur_row}).second)
                    return lval_error(ErrorCode::LongValueCycle, "long value chain cycle");
                if (lval_pages) lval_pages->push_back({col.column_number, cur_page, cur_row});
                Page pg = read_page(cur_page);
                if (pg.type() != 0x01) return lval_error(ErrorCode::TruncatedLongValue, "long value page is not a data page");
                if (pg.num_rows() > (PAGE_SIZE - 14) / 2 || cur_row >= pg.num_rows())
                    return lval_error(ErrorCode::TruncatedLongValue, "long value row out of range");
                std::uint16_t s = pg.slot_offset(cur_row);
                std::uint16_t e = (cur_row == 0) ? 4096 : pg.slot_offset(cur_row - 1);
                if (e <= s || e > 4096) return lval_error(ErrorCode::TruncatedLongValue, "long value row bounds bad");
                std::vector<std::uint8_t> body(pg.data.begin() + s, pg.data.begin() + e);
                if (body.size() < 4) return lval_error(ErrorCode::TruncatedLongValue, "long value fragment too short");
                std::uint8_t next_row = body[0];
                std::uint32_t next_page = read_u24_le(body.data() + 1);
                std::size_t chunk = body.size() - 4;
                if (chunk > remaining) chunk = remaining;
                payload.insert(payload.end(), body.begin() + 4, body.begin() + 4 + chunk);
                remaining -= (std::uint32_t)chunk;
                cur_row = next_row;
                cur_page = next_page;
            }
        }
        if (col.type == 0x0C) { // MEMO -> text
            return Value{decode_jet_text(payload.data(), payload.size())};
        }
        return Value{payload}; // OLE -> binary
    }
    if (col.type == 0x0A) { // TEXT variable
        return Value{decode_jet_text(data, len)};
    }
    if (col.type == 0x09) { // BINARY variable
        std::vector<std::uint8_t> v(data, data + len);
        return Value{v};
    }
    // Fixed-width types can still be marked variable-length in some system
    // tables (MSysCompactError.ErrorCode is a variable LONG).  Decode them
    // with the fixed reader instead of falling back to raw bytes.
    std::size_t need = col.size;
    if (col.type == 0x0F) need = 16;
    if (col.type == 0x10) need = 17;
    if (col.type == 0x14) need = 42;
    if (need != 0) return decode_fixed(table.name, col, data, len);
    // fallback: raw bytes
    std::vector<std::uint8_t> v(data, data + len);
    return Value{v};
}

Result<Row> RowCodec::decode(const TableDef& table, const Page& page, std::uint16_t slot_index,
    const std::function<Page(std::uint32_t)>& read_page, bool ignore_deleted,
    std::vector<LvalPage>* lval_pages) {
    DecodeOptions opts;
    opts.ignore_deleted = ignore_deleted;
    opts.lval_pages = lval_pages;
    return decode(table, page, slot_index, read_page, opts);
}

Result<Row> RowCodec::decode(const TableDef& table, const Page& page, std::uint16_t slot_index,
    const std::function<Page(std::uint32_t)>& read_page, const DecodeOptions& opts) {
    Row row;
    row.slot_index = slot_index;
    if (opts.overflow_hops) *opts.overflow_hops = 0;

    if (page.type() != 0x01) {
        return Status(ErrorCode::CorruptFile, "row page is not a data page",
                      ErrorContext{table.name, "", page.number, slot_index, ""});
    }
    if (page.num_rows() > (PAGE_SIZE - 14) / 2 || slot_index >= page.num_rows()) {
        return Status(ErrorCode::CorruptFile, "row slot index out of range",
                      ErrorContext{table.name, "", page.number, slot_index, ""});
    }

    std::uint16_t slot = page.slot_raw(slot_index);
    if (slot == 0) {
        return Status(ErrorCode::CorruptFile, "empty slot");
    }
    if ((slot & Page::DELETED_ROW_MASK) && !opts.ignore_deleted) {
        return Status(ErrorCode::CorruptFile, "deleted row");
    }

    std::uint16_t start = static_cast<std::uint16_t>(slot & 0x1FFF);
    std::uint16_t end = (slot_index == 0)
        ? static_cast<std::uint16_t>(PAGE_SIZE)
        : static_cast<std::uint16_t>(page.slot_offset(slot_index - 1));

    // Slot offsets are 13-bit and can exceed the page size in a corrupt
    // file; bound-check BEFORE the overflow walk reads the pointer bytes
    // at `start` (fuzzer-found stack-buffer-overflow).
    if (start >= end || end > PAGE_SIZE) {
        return Status(ErrorCode::CorruptFile, "bad row bounds",
                      ErrorContext{table.name, "", page.number, slot_index, ""});
    }

    // Resolve the overflow-pointer chain (Jackcess positionAtRowData).  Each
    // overflow slot holds {next_row:u8, next_page:u24}; the chain ends at a
    // slot without 0x4000.  Deleted bits on overflow targets are ignored: Jet
    // always marks overflow target rows deleted.
    Page storage;
    const Page* body_page = &page;
    std::set<std::pair<std::uint32_t, std::uint16_t>> seen;
    if ((slot & Page::OVERFLOW_ROW_MASK) && opts.follow_overflow) {
        seen.insert({page.number, slot_index});
        std::size_t hops = 0;
        while (true) {
            if (start + 4 > end) {
                return Status(ErrorCode::CorruptFile, "overflow header too short");
            }
            const std::uint8_t next_row = body_page->data[start];
            const std::uint32_t next_page = read_u24_le(body_page->data.data() + start + 1);
            if (next_page == 0) {
                return Status(ErrorCode::CorruptFile, "overflow missing final");
            }
            if (!seen.insert({next_page, next_row}).second) {
                return Status(ErrorCode::OverflowCycle, "overflow pointer cycle");
            }
            if (++hops > opts.max_overflow_hops) {
                return Status(ErrorCode::OverflowTooLong, "overflow chain exceeds hop cap");
            }
            Page next = read_page(next_page);
            if (next.type() != 0x01) {
                return Status(ErrorCode::CorruptFile, "overflow target is not a data page");
            }
            if (next_row >= next.num_rows()) {
                return Status(ErrorCode::CorruptFile, "overflow target row out of range");
            }
            start = next.slot_offset(next_row);
            end = (next_row == 0)
                ? static_cast<std::uint16_t>(PAGE_SIZE)
                : static_cast<std::uint16_t>(next.slot_offset(next_row - 1));
            if (start < 14 + 2 * next.num_rows()) {
                return Status(ErrorCode::CorruptFile, "overflow row start before slot array");
            }
            if (start >= end || end > PAGE_SIZE) {
                return Status(ErrorCode::CorruptFile, "bad overflow row bounds");
            }
            storage = std::move(next);
            body_page = &storage;
            if (opts.overflow_hops) *opts.overflow_hops = hops;
            if (!(storage.slot_raw(next_row) & Page::OVERFLOW_ROW_MASK)) break;
        }
    }

    if (start < 14 + 2 * body_page->num_rows()) {
        return Status(ErrorCode::CorruptFile, "row start before slot array");
    }
    if (start >= end || end > PAGE_SIZE) {
        return Status(ErrorCode::CorruptFile, "bad row bounds");
    }

    const std::uint8_t* body = body_page->data.data() + start;
    std::size_t body_len = end - start;

    std::uint16_t column_count = read_u16_le(body);
    if (column_count > table.max_columns) {
        return Status(ErrorCode::CorruptFile, "column_count > max_columns");
    }
    std::size_t mask_size = (column_count + 7) / 8;
    // (debug removed)
    if (body_len < 2 + mask_size) {
        return Status(ErrorCode::CorruptFile, "row too short for mask");
    }
    const std::uint8_t* mask = body + body_len - mask_size;

    // fixed region
    std::uint16_t fixed_len = 0;
    for (const auto& c : table.columns) {
        if (!(c.flags & 0x01)) continue; // not fixed
        std::uint16_t endoff = c.fixed_data_offset + c.size;
        if (endoff > fixed_len) fixed_len = endoff;
    }

    // variable region
    // (num_var computed below from actual row)

    // offsets
    std::vector<std::uint16_t> offsets;
    std::uint16_t eod = 0;
    std::uint16_t actual_num_var = 0;
    if (table.num_variable_columns > 0 && body_len >= 2 + mask_size + 4) {
        actual_num_var = read_u16_le(body + body_len - mask_size - 2);
        if (actual_num_var > table.num_variable_columns) actual_num_var = table.num_variable_columns;
        // eod is before offsets
        std::size_t off_pos = body_len - mask_size - 2 - (actual_num_var + 1) * 2;
        // layout: eod (2) + offsets[actual_num_var-1..0] (2*actual_num_var) + num_var(2) + mask
        // off_pos points at eod
        if (off_pos + 2 <= body_len) {
            eod = read_u16_le(body + off_pos);
        }
        offsets.resize(actual_num_var + 1);
        offsets[actual_num_var] = eod;
        // (debug removed)
        for (int i = 0; i < actual_num_var; ++i) {
            // offset[i] stored at array position (n-1-i); byte pos = body_len - mask_size - 4 - 2*i
            std::size_t idx = body_len - mask_size - 4 - 2 * i;
            if (idx + 2 <= body_len) {
                offsets[i] = read_u16_le(body + idx);
            }
        }
        // (debug removed)
    }

    // (debug removed)
    // helper to get null bit
    auto is_null = [&](int colnum) -> bool {
        if (colnum >= column_count) return true;
        int byte = colnum / 8;
        int bit = colnum % 8;
        if (byte >= (int)mask_size) return true;
        return !((mask[byte] >> bit) & 1);
    };

    // Values are addressed by TDEF column_number (which can be sparse when
    // columns were deleted), so size the vector to the highest column number
    // instead of the number of live columns.
    std::size_t ncols = table.columns.size();
    for (const auto& col : table.columns)
        if (static_cast<std::size_t>(col.column_number) + 1 > ncols)
            ncols = static_cast<std::size_t>(col.column_number) + 1;
    row.values.assign(ncols, std::monostate{});

    for (const auto& col : table.columns) {
        int cn = col.column_number;
        if (cn >= (int)ncols) continue;
        if (opts.project_mask != nullptr &&
            (static_cast<std::size_t>(cn) >= opts.project_mask->size() ||
             !(*opts.project_mask)[static_cast<std::size_t>(cn)]))
            continue; // projected out: stays null, value bytes not decoded
        if (col.type == 0x01) { // BOOLEAN
            row.values[cn] = (cn < (int)column_count) && ((mask[cn/8] >> (cn%8)) & 1);
            continue;
        }
        if (is_null(cn)) {
            row.values[cn] = std::monostate{};
            continue;
        }
        if (col.type == 0x12) { // COMPLEX_TYPE: never guess at a foreign-key id
            return Status(ErrorCode::UnsupportedComplexType,
                          "COMPLEX_TYPE values are not supported",
                          ErrorContext{table.name, col.name, page.number,
                                       slot_index, ""});
        }
        if (col.flags & 0x01) { // fixed
            std::size_t pos = 2 + col.fixed_data_offset;
            if (pos > body_len) {
                return Status(ErrorCode::CorruptFile, "fixed value beyond row body",
                              ErrorContext{table.name, col.name, page.number, slot_index, ""});
            }
            auto decoded = decode_fixed(table.name, col, body + pos, body_len - pos);
            if (!decoded) return decoded.status();
            row.values[cn] = decoded.unwrap();
        } else {
            // variable
            int vi = col.variable_table_index;
            if (vi >= 0 && vi < (int)offsets.size() - 1) {
                std::uint16_t s = offsets[vi];
                std::uint16_t e = offsets[vi + 1];
                if (s > e || e > body_len) {
                    return Status(ErrorCode::CorruptFile, "variable offset out of bounds",
                                  ErrorContext{table.name, col.name, page.number, slot_index, ""});
                }
                auto decoded = decode_var(table, col, body + s, e - s,
                                          read_page, opts.lval_pages, opts.lval_values);
                if (!decoded) return decoded.status();
                row.values[cn] = decoded.unwrap();
            }
        }
    }

    return row;
}

} // namespace jet4
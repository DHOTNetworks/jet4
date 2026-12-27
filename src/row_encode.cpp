#include "jet4/row.h"
#include "jet4/tdef.h"
#include "jet4/allocator.h"
#include "jet4/endian.h"
#include "jet4/types.h"
#include "jet4/datetime.h"
#include "jet4/usage_map.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace jet4 {

static void put_u16(std::vector<std::uint8_t>& b, std::size_t off, std::uint16_t v) {
    write_u16_le(b.data() + off, v);
}
static void put_u32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
    write_u32_le(b.data() + off, v);
}

static int append_row(Page& pg, const Bytes& body) {
    std::uint16_t nr = pg.num_rows();
    std::uint16_t new_start = (nr == 0) ? 4096 : (pg.slot_raw(nr - 1) & 0x1FFF);
    if (new_start < body.size()) return -1;
    new_start = (std::uint16_t)(new_start - body.size());
    if (new_start < 14 + 2 * (nr + 1)) return -1;
    std::memcpy(pg.data.data() + new_start, body.data(), body.size());
    write_u16_le(pg.data.data() + 14 + 2 * nr, new_start);
    write_u16_le(pg.data.data() + 12, (std::uint16_t)(nr + 1));
    write_u16_le(pg.data.data() + 2, (std::uint16_t)(new_start - (14 + 2 * (nr + 1))));
    return nr;
}

static std::vector<std::uint8_t> utf8ToUtf16Bytes(const std::string& s);

// LVAL sizing constants (Jackcess JetFormat for V2000/Jet4:
// MAX_INLINE_LONG_VALUE_SIZE = 64, MAX_LONG_VALUE_ROW_SIZE = 4076;
// chained fragments carry MAX_LONG_VALUE_ROW_SIZE - 4 = 4072 payload bytes
// after the 4-byte next-page pointer).  Maximum encoded payload is
// DataType.MEMO/OLE max size 0x3FFFFFFF (the length field's low 30 bits).
constexpr std::size_t kMaxInlineLongValue = 64;
constexpr std::size_t kMaxLongValueRow = 4076;
constexpr std::size_t kLongValueChunk = kMaxLongValueRow - 4;
constexpr std::size_t kMaxLongValuePayload = 0x3FFFFFFF;

// Highest page present in one usage map (in-memory writer image), if any.
static bool map_contains_page(const std::vector<Page>& pages, const UsageMap& m,
                              std::uint32_t page_no) {
    if (!m.is_reference) {
        if (page_no < m.start_page) return false;
        const std::uint32_t off = page_no - m.start_page;
        if (off / 8 >= m.bitmap.size()) return false;
        return ((m.bitmap[off / 8] >> (off % 8)) & 1) != 0;
    }
    const std::uint32_t seg = page_no / 32736u;
    if (seg >= m.map_pages.size()) return false;
    const std::uint32_t mp = m.map_pages[seg];
    if (mp == 0 || mp >= pages.size()) return false;
    const std::uint32_t local = page_no - seg * 32736u;
    return ((pages[mp].data[4 + local / 8] >> (local % 8)) & 1) != 0;
}

// The highest-numbered page in the column's owned map that is also in its
// free-space map — the single packing candidate, mirroring Jackcess
// TableImpl.findFreeRowSpace (last owned page with free space).  Scans
// bitmaps from the top down and stops at the first hit; building full
// page sets per row made bulk memo inserts quadratic.
static bool last_owned_free_page(const std::vector<Page>& pages, const LvalRef& lr,
                                 std::uint32_t& out_page) {
    if (lr.owned_page == 0 || lr.owned_page >= pages.size() ||
        lr.free_page == 0 || lr.free_page >= pages.size())
        return false;
    auto owned_r = read_usage_map(pages[lr.owned_page], lr.owned_row, false);
    auto free_r = read_usage_map(pages[lr.free_page], lr.free_row, false);
    if (!owned_r.ok() || !free_r.ok()) return false;
    const UsageMap& owned = owned_r.value();
    const UsageMap& free_space = free_r.value();
    auto try_candidate = [&](std::uint32_t cand) -> bool {
        if (cand >= 2 && cand < pages.size() && map_contains_page(pages, free_space, cand)) {
            out_page = cand;
            return true;
        }
        return false;
    };
    if (!owned.is_reference) {
        const std::size_t total_bits = owned.bitmap.size() * 8;
        for (std::size_t k = total_bits; k-- > 0;) {
            if (((owned.bitmap[k / 8] >> (k % 8)) & 1) == 0) continue;
            if (try_candidate(owned.start_page + static_cast<std::uint32_t>(k))) return true;
        }
        return false;
    }
    for (std::size_t seg = owned.map_pages.size(); seg-- > 0;) {
        const std::uint32_t mp = owned.map_pages[seg];
        if (mp == 0 || mp >= pages.size()) continue;
        const Page& mpg = pages[mp];
        for (int i = 4095; i >= 4; --i) {
            const std::uint8_t b = mpg.data[static_cast<std::size_t>(i)];
            if (b == 0) continue;
            for (int bit = 7; bit >= 0; --bit) {
                if (((b >> bit) & 1) == 0) continue;
                const std::uint32_t cand = static_cast<std::uint32_t>(
                    seg * 32736 + static_cast<std::size_t>(i - 4) * 8 + static_cast<std::size_t>(bit));
                if (try_candidate(cand)) return true;
            }
        }
    }
    return false;
}

// Write one long value and return its 12-byte (or inline-extended)
// definition: u32 LE length|(type<<24) with type 0x80 inline / 0x40 single
// other page / 0x00 chained, byte 4 first row, bytes 5-7 page (24-bit BE),
// bytes 8-11 write stamp (0).  `packed_page` (when non-null) receives the
// pre-existing page a single-page value was packed onto, so the caller can
// refresh its free-space bit; newly allocated pages are reported through
// the pages vector growth instead.
// Jet4 compressed-Unicode text encoding (Jackcess ColumnImpl.encodeTextValue):
// when the column's compressed-Unicode ext flag (0x01) is set and every
// character is in 1..255, text is stored as an FF FE header followed by
// single bytes; otherwise plain UTF-16LE.  Our decoder already handles both
// forms.  Writing only UTF-16LE (the previous behaviour) doubled every text
// value, bloating rebuilt tables to ~2x their native page count - which in
// turn blew Bahi-Khata's Jet lock budget on voucher save.
static Bytes encode_text_payload(const ColumnDef& col, const std::string& s) {
    if (col.ext_flags & 0x01) {
        // Decode UTF-8 to code points (same tolerant parsing as
        // utf8ToUtf16Bytes); bail out to UTF-16LE on any char outside
        // 1..255, on <=2 chars (header would not save space), or >1024.
        std::vector<std::uint32_t> cps;
        size_t i = 0;
        bool ok = true;
        while (i < s.size()) {
            unsigned char c = (unsigned char)s[i];
            char32_t cp;
            auto cont = [&](size_t k) -> bool {
                return k < s.size() && ((static_cast<unsigned char>(s[k]) >> 6) == 0x02);
            };
            if (c < 0x80) { cp = c; ++i; }
            else if ((c >> 5) == 0x06 && cont(i + 1)) { cp = ((c & 0x1F) << 6) | (s[i+1] & 0x3F); i += 2; }
            else if ((c >> 4) == 0x0E && cont(i + 1) && cont(i + 2)) { cp = ((c & 0x0F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F); i += 3; }
            else if ((c >> 3) == 0x1E && cont(i + 1) && cont(i + 2) && cont(i + 3)) { cp = ((c & 0x07) << 18) | ((s[i+1] & 0x3F) << 12) | ((s[i+2] & 0x3F) << 6) | (s[i+3] & 0x3F); i += 4; }
            else { ok = false; break; }
            if (cp < 1 || cp > 255) { ok = false; break; }
            cps.push_back(cp);
            if (cps.size() > 1024) { ok = false; break; }
        }
        if (ok && cps.size() > 2) {
            Bytes out;
            out.reserve(cps.size() + 2);
            out.push_back(0xFF);
            out.push_back(0xFE);
            for (auto cp : cps) out.push_back((std::uint8_t)cp);
            return out;
        }
    }
    return utf8ToUtf16Bytes(s);
}

static Result<Bytes> write_long_value(const ColumnDef& col, const Value& v,
                                      std::vector<Page>& pages,
                                      const LvalRef* lr = nullptr,
                                      std::uint32_t* packed_page = nullptr,
                                      std::uint16_t* packed_row = nullptr,
                                      std::vector<EncodeOptions::AllocatedLval>* allocated = nullptr) {
    Bytes payload;
    if (col.type == 0x0C && std::holds_alternative<std::string>(v)) {
        payload = encode_text_payload(col, std::get<std::string>(v));
    } else if (col.type == 0x0B && std::holds_alternative<std::vector<std::uint8_t>>(v)) {
        payload = std::get<std::vector<std::uint8_t>>(v);
    } else {
        return Bytes{};
    }
    if (payload.size() > kMaxLongValuePayload) {
        return Status(ErrorCode::LongValueTooLarge,
                      "long value exceeds maximum size",
                      ErrorContext{"", col.name, 0, 0, ""});
    }

    // inline
    if (payload.size() <= kMaxInlineLongValue) {
        Bytes def(12, 0);
        std::uint32_t lwf = (std::uint32_t)payload.size() | 0x80000000u;
        write_u32_le(def.data(), lwf);
        def.insert(def.end(), payload.begin(), payload.end());
        return def;
    }

    if (pages.empty()) {
        return Status(ErrorCode::RowTooLarge, "memo/ole too large for inline encoding without page store");
    }

    if (payload.size() <= kMaxLongValueRow) {
        // Pack onto an existing owned LVAL page with room when possible
        // (Access/Jackcess do the same); fall back to a fresh page.
        if (lr != nullptr && packed_page != nullptr) {
            // Single candidate (Jackcess findFreeRowSpace semantics):
            // trial-append is check-then-write, so a miss mutates nothing.
            std::uint32_t pno = 0;
            if (last_owned_free_page(pages, *lr, pno)) {
                Page& pg = pages[pno];
                if (pg.type() == 0x01 && pg.tdef_page() == 0x4C41564C &&
                    pg.num_rows() < 255) {
                    int row = append_row(pg, payload);
                    if (row >= 0) {
                        *packed_page = pno;
                        if (packed_row) *packed_row = static_cast<std::uint16_t>(row);
                        Bytes def(12, 0);
                        std::uint32_t lwf = (std::uint32_t)payload.size() | 0x40000000u;
                        write_u32_le(def.data(), lwf);
                        def[4] = (std::uint8_t)row;
                        write_u24_le(def.data() + 5, pno);
                        return def;
                    }
                }
            }
        }
        std::uint32_t pno = alloc_page(pages);
        if (pno == 0) return Status(ErrorCode::DatabaseFull, "no page for long value");
        if (allocated) allocated->push_back({col.column_number, pno});
        Page& pg = pages[pno];
        pg.data[0] = 0x01; pg.data[1] = 0x01;
        write_u16_le(pg.data.data() + 2, 4082);
        write_u32_le(pg.data.data() + 4, 0x4C41564C); // LVAL
        pg.data[12] = 0; pg.data[13] = 0;
        int row = append_row(pg, payload);
        if (row < 0) return Status(ErrorCode::InternalError, "failed to append long value");
        Bytes def(12, 0);
        std::uint32_t lwf = (std::uint32_t)payload.size() | 0x40000000u;
        write_u32_le(def.data(), lwf);
        def[4] = (std::uint8_t)row;
        write_u24_le(def.data() + 5, pno);
        return def;
    }

    // chained
    std::vector<std::pair<std::uint32_t, std::uint8_t>> frags;
    size_t offset = 0;
    while (offset < payload.size()) {
        size_t chunk = std::min<size_t>(kLongValueChunk, payload.size() - offset);
        std::uint32_t pno = alloc_page(pages);
        if (pno == 0) return Status(ErrorCode::DatabaseFull, "no page for long value");
        if (allocated) allocated->push_back({col.column_number, pno});
        Page& pg = pages[pno];
        pg.data[0] = 0x01; pg.data[1] = 0x01;
        write_u16_le(pg.data.data() + 2, 4082);
        write_u32_le(pg.data.data() + 4, 0x4C41564C);
        pg.data[12] = 0; pg.data[13] = 0;
        Bytes body(chunk + 4, 0);
        int row = append_row(pg, body);
        if (row < 0) return Status(ErrorCode::InternalError, "failed to append long value fragment");
        frags.push_back({pno, (std::uint8_t)row});
        offset += chunk;
    }
    for (size_t i = 0; i < frags.size(); ++i) {
        Page& pg = pages[frags[i].first];
        std::uint16_t slot = pg.slot_offset(frags[i].second);
        if (i + 1 < frags.size()) {
            pg.data[slot] = frags[i + 1].second;
            write_u24_le(pg.data.data() + slot + 1, frags[i + 1].first);
        } else {
            pg.data[slot] = 0;
            write_u24_le(pg.data.data() + slot + 1, 0);
        }
        size_t chunk = std::min<size_t>(kLongValueChunk, payload.size() - i * kLongValueChunk);
        std::memcpy(pg.data.data() + slot + 4, payload.data() + i * kLongValueChunk, chunk);
    }
    Bytes def(12, 0);
    std::uint32_t lwf = (std::uint32_t)payload.size(); // type 0x00
    write_u32_le(def.data(), lwf);
    def[4] = frags[0].second;
    write_u24_le(def.data() + 5, frags[0].first);
    return def;
}

static std::vector<std::uint8_t> utf8ToUtf16Bytes(const std::string& s) {
    // simple UTF-8 -> UTF-16LE
    std::vector<char16_t> cps;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        char32_t cp;
        auto cont = [&](size_t k) -> bool {
            return k < s.size() && ((static_cast<unsigned char>(s[k]) >> 6) == 0x02);
        };
        if (c < 0x80) { cp = c; ++i; }
        else if ((c >> 5) == 0x06 && cont(i + 1)) { cp = ((c & 0x1F) << 6) | (s[i+1] & 0x3F); i += 2; }
        else if ((c >> 4) == 0x0E && cont(i + 1) && cont(i + 2)) { cp = ((c & 0x0F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F); i += 3; }
        else if ((c >> 3) == 0x1E && cont(i + 1) && cont(i + 2) && cont(i + 3)) { cp = ((c & 0x07) << 18) | ((s[i+1] & 0x3F) << 12) | ((s[i+2] & 0x3F) << 6) | (s[i+3] & 0x3F); i += 4; }
        else { cp = 0xFFFD; ++i; }
        if (cp <= 0xFFFF) cps.push_back((char16_t)cp);
        else {
            cp -= 0x10000;
            cps.push_back((char16_t)(0xD800 + (cp >> 10)));
            cps.push_back((char16_t)(0xDC00 + (cp & 0x3FF)));
        }
    }
    std::vector<std::uint8_t> out;
    out.resize(cps.size() * 2);
    for (size_t j = 0; j < cps.size(); ++j) {
        write_u16_le(out.data() + j * 2, cps[j]);
    }
    return out;
}

static Result<Bytes> encodeVar(const ColumnDef& col, const Value& v, std::vector<Page>* pages,
                               const LvalRef* lr = nullptr,
                               std::uint32_t* packed_page = nullptr,
                               std::uint16_t* packed_row = nullptr,
                               std::vector<EncodeOptions::AllocatedLval>* allocated = nullptr) {
    if (col.type == 0x0A) { // TEXT
        if (std::holds_alternative<std::string>(v)) {
            return encode_text_payload(col, std::get<std::string>(v));
        }
        return Bytes{};
    }
    if (col.type == 0x09) { // BINARY
        if (std::holds_alternative<std::vector<std::uint8_t>>(v)) {
            return std::get<std::vector<std::uint8_t>>(v);
        }
        return Bytes{};
    }
    if (col.type == 0x10) { // NUMERIC: Jet4 stores these as variable-length
        // values whose payload is still the fixed sign byte + 16-byte
        // magnitude.  Writing zero bytes here would make the decoder read the
        // next column's data, so the layout has to be emitted exactly.
        if (std::holds_alternative<Numeric>(v)) {
            const Numeric& n = std::get<Numeric>(v);
            Bytes out(17, 0);
            out[0] = n.negative ? 0x80 : 0x00;
            for (int group = 0; group < 4; ++group) {
                out[1 + group * 4 + 0] = n.magnitude[group * 4 + 3];
                out[1 + group * 4 + 1] = n.magnitude[group * 4 + 2];
                out[1 + group * 4 + 2] = n.magnitude[group * 4 + 1];
                out[1 + group * 4 + 3] = n.magnitude[group * 4 + 0];
            }
            return out;
        }
        return Bytes{};
    }
    // Fixed-width types can still be marked variable-length (system tables
    // such as MSysCompactError store a variable LONG).  Encode them with their
    // natural width so the decoder's fixed-reader fallback gets a full value.
    auto fixed_bytes = [&](std::size_t n) -> Result<Bytes> {
        Bytes out(n, 0);
        switch (col.type) {
            case 0x01:
                if (std::holds_alternative<bool>(v)) out[0] = std::get<bool>(v) ? 1 : 0;
                break;
            case 0x02:
                if (std::holds_alternative<std::uint8_t>(v)) out[0] = std::get<std::uint8_t>(v);
                break;
            case 0x03:
                if (std::holds_alternative<std::int16_t>(v))
                    write_u16_le(out.data(), (std::uint16_t)std::get<std::int16_t>(v));
                break;
            case 0x04:
                if (std::holds_alternative<std::int32_t>(v))
                    write_u32_le(out.data(), (std::uint32_t)std::get<std::int32_t>(v));
                break;
            case 0x05:
                if (std::holds_alternative<Money>(v)) {
                    std::int64_t iv = std::get<Money>(v).scaled;
                    for (int i = 0; i < 8; ++i) out[i] = (std::uint8_t)((iv >> (i * 8)) & 0xFF);
                }
                break;
            case 0x06:
                if (std::holds_alternative<float>(v)) {
                    float f = std::get<float>(v);
                    std::memcpy(out.data(), &f, 4);
                }
                break;
            case 0x07:
                if (std::holds_alternative<double>(v)) {
                    double d = std::get<double>(v);
                    std::memcpy(out.data(), &d, 8);
                }
                break;
            case 0x08: {
                double d = 0;
                if (std::holds_alternative<DateTime>(v)) d = std::get<DateTime>(v).ole;
                else if (std::holds_alternative<double>(v)) d = std::get<double>(v);
                std::memcpy(out.data(), &d, 8);
                break;
            }
            case 0x0F:
                if (std::holds_alternative<Guid>(v))
                    std::memcpy(out.data(), std::get<Guid>(v).b, 16);
                break;
            case 0x13:
                if (std::holds_alternative<std::int64_t>(v)) {
                    std::int64_t iv = std::get<std::int64_t>(v);
                    for (int i = 0; i < 8; ++i) out[i] = (std::uint8_t)((iv >> (i * 8)) & 0xFF);
                }
                break;
            case 0x14:
                if (std::holds_alternative<ExtDateTime>(v)) {
                    std::array<std::uint8_t, 42> encoded{};
                    if (!encode_ext_datetime(std::get<ExtDateTime>(v), encoded)) {
                        return Status(ErrorCode::InvalidArgument,
                                      "EXT_DATE_TIME value out of range",
                                      ErrorContext{"", col.name, 0, 0, ""});
                    }
                    std::memcpy(out.data(), encoded.data(), 42);
                }
                break;
            default:
                break;
        }
        return out;
    };

    switch (col.type) {
        case 0x02: return fixed_bytes(1);
        case 0x03: return fixed_bytes(2);
        case 0x04: return fixed_bytes(4);
        case 0x05: return fixed_bytes(8);
        case 0x06: return fixed_bytes(4);
        case 0x07: return fixed_bytes(8);
        case 0x08: return fixed_bytes(8);
        case 0x0F: return fixed_bytes(16);
        case 0x13: return fixed_bytes(8);
        case 0x14: return fixed_bytes(42);
        case 0x12:
            return Status(ErrorCode::UnsupportedComplexType,
                          "COMPLEX_TYPE values cannot be encoded",
                          ErrorContext{"", col.name, 0, 0, ""});
        default:
            break;
    }
    if (col.type == 0x11) { // variable BIG_BINARY
        if (std::holds_alternative<std::vector<std::uint8_t>>(v))
            return std::get<std::vector<std::uint8_t>>(v);
        return Bytes{};
    }
    if (col.type == 0x0C || col.type == 0x0B) { // MEMO / OLE
        if (pages) return write_long_value(col, v, *pages, lr, packed_page, packed_row, allocated);
        Bytes payload;
        if (col.type == 0x0C && std::holds_alternative<std::string>(v)) {
            payload = encode_text_payload(col, std::get<std::string>(v));
        } else if (col.type == 0x0B && std::holds_alternative<std::vector<std::uint8_t>>(v)) {
            payload = std::get<std::vector<std::uint8_t>>(v);
        } else {
            return Bytes{};
        }
        if (payload.size() <= 64) {
            Bytes def(12, 0);
            std::uint32_t lwf = (std::uint32_t)payload.size() | 0x80000000u;
            write_u32_le(def.data(), lwf);
            def.insert(def.end(), payload.begin(), payload.end());
            return def;
        }
        return Status(ErrorCode::RowTooLarge, "memo/ole too large for inline encoding");
    }
    return Bytes{};
}

Result<Bytes> RowCodec::encode(const TableDef& table, const std::vector<Value>& values, std::vector<Page>& pages) {
    EncodeOptions opts;
    return encode(table, values, pages, opts);
}

Result<Bytes> RowCodec::encode(const TableDef& table, const std::vector<Value>& values,
                               std::vector<Page>& pages, EncodeOptions& options) {
    std::size_t maxcols = table.max_columns;
    std::vector<Value> vals = values;
    if (vals.size() < table.columns.size()) vals.resize(table.columns.size());
    // fixed len
    std::uint16_t fixed_len = 0;
    for (const auto& c : table.columns) {
        if (!(c.flags & 0x01)) continue;
        std::uint16_t endoff = c.fixed_data_offset + c.size;
        if (endoff > fixed_len) fixed_len = endoff;
    }
    std::size_t mask_size = (maxcols + 7) / 8;
    std::vector<std::uint8_t> mask(mask_size, 0);

    // map var index -> column
    std::vector<const ColumnDef*> varCols(table.num_variable_columns, nullptr);
    for (const auto& c : table.columns) {
        if (c.flags & 0x01) continue;
        if (c.variable_table_index < varCols.size()) varCols[c.variable_table_index] = &c;
    }

    // fixed values
    for (const auto& c : table.columns) {
        if (!(c.flags & 0x01)) continue;
        if (c.column_number >= vals.size()) continue;
        const Value& v = vals[c.column_number];
        if (c.type == 0x01) { // BOOLEAN
            bool bv = false;
            if (std::holds_alternative<bool>(v)) bv = std::get<bool>(v);
            if (bv) mask[c.column_number / 8] |= (1 << (c.column_number % 8));
            continue;
        }
        if (std::holds_alternative<std::monostate>(v)) continue; // null
        mask[c.column_number / 8] |= (1 << (c.column_number % 8));
        // write fixed
        std::size_t pos = 2 + c.fixed_data_offset;
        // BYTE handled in fixed write loop below
    }

    // We'll build buffer with fixed region
    std::vector<std::uint8_t> buf;
    buf.resize(2 + fixed_len, 0);
    put_u16(buf, 0, (std::uint16_t)maxcols);

    // write fixed values properly
    for (const auto& c : table.columns) {
        if (!(c.flags & 0x01)) continue;
        if (c.column_number >= vals.size()) continue;
        const Value& v = vals[c.column_number];
        if (std::holds_alternative<std::monostate>(v)) continue;
        if (c.type == 0x01) continue; // boolean in mask only
        std::size_t pos = 2 + c.fixed_data_offset;
        if (c.type == 0x02 && std::holds_alternative<std::uint8_t>(v)) {
            buf[pos] = std::get<std::uint8_t>(v);
        } else if (c.type == 0x03 && std::holds_alternative<std::int16_t>(v)) {
            put_u16(buf, pos, (std::uint16_t)std::get<std::int16_t>(v));
        } else if (c.type == 0x04 && std::holds_alternative<std::int32_t>(v)) {
            put_u32(buf, pos, (std::uint32_t)std::get<std::int32_t>(v));
        } else if (c.type == 0x05 && std::holds_alternative<Money>(v)) {
            std::int64_t iv = std::get<Money>(v).scaled;
            for (int i = 0; i < 8; ++i) buf[pos + i] = (std::uint8_t)((iv >> (i * 8)) & 0xFF);
        } else if (c.type == 0x06 && std::holds_alternative<float>(v)) {
            float f = std::get<float>(v);
            std::memcpy(buf.data() + pos, &f, 4);
        } else if (c.type == 0x07 && std::holds_alternative<double>(v)) {
            double d = std::get<double>(v);
            std::memcpy(buf.data() + pos, &d, 8);
        } else if (c.type == 0x08) {
            double d = 0;
            if (std::holds_alternative<double>(v)) d = std::get<double>(v);
            else if (std::holds_alternative<DateTime>(v)) d = std::get<DateTime>(v).ole;
            std::memcpy(buf.data() + pos, &d, 8);
        } else if (c.type == 0x0A && std::holds_alternative<std::string>(v)) {
            // Jet 4 fixed-length TEXT is stored as UTF-16LE and padded with
            // spaces (0x20 0x00), not NULs.  NUL padding makes other readers
            // see a run of NUL characters instead of the expected blank fill.
            std::size_t n = c.size;
            for (std::size_t k = 0; k + 1 < n; k += 2) {
                buf[pos + k] = 0x20;
                buf[pos + k + 1] = 0x00;
            }
            if (n & 1) buf[pos + n - 1] = 0x00;
            Bytes enc = utf8ToUtf16Bytes(std::get<std::string>(v));
            std::size_t limit = n & ~static_cast<std::size_t>(1);
            for (std::size_t k = 0; k < enc.size() && k < limit; ++k) buf[pos + k] = enc[k];
        } else if (c.type == 0x0F && std::holds_alternative<Guid>(v)) {
            const Guid& g = std::get<Guid>(v);
            std::memcpy(buf.data() + pos, g.b, 16);
        } else if ((c.type == 0x09 || c.type == 0x11) && std::holds_alternative<std::vector<std::uint8_t>>(v)) {
            const auto& bv = std::get<std::vector<std::uint8_t>>(v);
            for (size_t k = 0; k < bv.size() && k < c.size; ++k) buf[pos + k] = bv[k];
        } else if (c.type == 0x13 && std::holds_alternative<std::int64_t>(v)) {
            std::int64_t iv = std::get<std::int64_t>(v);
            for (int i = 0; i < 8; ++i) buf[pos + i] = (std::uint8_t)((iv >> (i * 8)) & 0xFF);
        } else if (c.type == 0x10 && std::holds_alternative<Numeric>(v)) {
            const Numeric& n = std::get<Numeric>(v);
            buf[pos] = n.negative ? 0x80 : 0x00;
            for (int group = 0; group < 4; ++group) {
                std::uint8_t* g = buf.data() + pos + 1 + group * 4;
                g[3] = n.magnitude[group * 4 + 0];
                g[2] = n.magnitude[group * 4 + 1];
                g[1] = n.magnitude[group * 4 + 2];
                g[0] = n.magnitude[group * 4 + 3];
            }
        } else if (c.type == 0x12) {
            return Status(ErrorCode::UnsupportedComplexType,
                          "COMPLEX_TYPE values cannot be encoded",
                          ErrorContext{table.name, c.name, 0, 0, ""});
        } else if (c.type == 0x14 && std::holds_alternative<ExtDateTime>(v)) {
            std::array<std::uint8_t, 42> encoded{};
            if (!encode_ext_datetime(std::get<ExtDateTime>(v), encoded)) {
                return Status(ErrorCode::InvalidArgument,
                              "EXT_DATE_TIME value out of range",
                              ErrorContext{table.name, c.name, 0, 0, ""});
            }
            for (std::size_t k = 0; k < encoded.size() && pos + k < buf.size(); ++k) {
                buf[pos + k] = encoded[k];
            }
        }
    }

    // boolean mask bits
    for (const auto& c : table.columns) {
        if (!(c.flags & 0x01)) continue;
        if (c.type != 0x01) continue;
        if (c.column_number >= vals.size()) continue;
        const Value& v = vals[c.column_number];
        bool bv = false;
        if (std::holds_alternative<bool>(v)) bv = std::get<bool>(v);
        if (bv) mask[c.column_number / 8] |= (1 << (c.column_number % 8));
    }

    // variable
    std::vector<std::uint16_t> offsets(table.num_variable_columns + 1, 0);
    std::vector<std::uint8_t> var_data;
    // Long-value pages allocated while encoding a MEMO/OLE column are owned by
    // that column; Jackcess records them in the column's owned/free-space maps.
    // Mark exactly the pages this encode allocated (recorded explicitly -
    // with free-page reuse they are no longer a [before, EOF) range).
    // Callers that roll back failed encodes pass their own list via
    // options; other callers (catalog appends) get a local list so the
    // ownership marking below always runs.
    std::vector<EncodeOptions::AllocatedLval> local_allocated;
    std::vector<EncodeOptions::AllocatedLval>* alloc_list =
        options.allocated_lvals ? options.allocated_lvals : &local_allocated;
    auto mark_lval_pages = [&](std::uint16_t col_no, std::size_t from) {
        const LvalRef* lr = nullptr;
        for (const auto& r : table.lval_refs) {
            if (r.column_number == col_no) { lr = &r; break; }
        }
        if (lr == nullptr || lr->owned_page == 0) return;
        for (std::size_t i = from; i < alloc_list->size(); ++i) {
            const std::uint32_t p = (*alloc_list)[i].page;
            if (p < 2 || p >= pages.size()) continue;
            const Page& pg = pages[p];
            if (pg.type() != 0x01 || pg.tdef_page() != 0x4C41564C) continue;
            (void)usage_map_set(pages, lr->owned_page, lr->owned_row, p, true);
            if (lr->free_page != 0) {
                bool has_room = pages[p].free_space() >= 32;
                (void)usage_map_set(pages, lr->free_page, lr->free_row, p, has_room);
            }
        }
    };
    for (std::size_t vi = 0; vi < table.num_variable_columns; ++vi) {
        const ColumnDef* col = varCols[vi];
        offsets[vi] = (std::uint16_t)(2 + fixed_len + var_data.size());
        if (col == nullptr) continue;
        if (col->column_number >= vals.size()) continue;
        const Value& v = vals[col->column_number];
        if (std::holds_alternative<std::monostate>(v)) continue; // null
        if (col->type == 0x01) continue; // bool fixed only
        mask[col->column_number / 8] |= (1 << (col->column_number % 8));
        const std::size_t alloc_before = alloc_list->size();
        const LvalRef* lr = nullptr;
        if (col->type == 0x0B || col->type == 0x0C) {
            for (const auto& r : table.lval_refs)
                if (r.column_number == col->column_number) { lr = &r; break; }
        }
        std::uint32_t packed_page = 0;
        std::uint16_t packed_row = 0;
        auto enc = encodeVar(*col, v, &pages, lr, &packed_page, &packed_row,
                             alloc_list);
        if (packed_page != 0 && options.packed_lvals) {
            options.packed_lvals->push_back(
                {col->column_number, packed_page, packed_row});
        }
        if (!enc.ok()) return enc.status();
        if (col->type == 0x0B || col->type == 0x0C) {
            mark_lval_pages(col->column_number, alloc_before);
            if (packed_page != 0 && lr != nullptr && lr->free_page != 0 &&
                packed_page < pages.size()) {
                // Refresh the reused page's free-space bit after appending.
                bool has_room = pages[packed_page].free_space() >= 32;
                (void)usage_map_set(pages, lr->free_page, lr->free_row,
                                    packed_page, has_room);
            }
        }
        var_data.insert(var_data.end(), enc.value().begin(), enc.value().end());
    }
    offsets[table.num_variable_columns] = (std::uint16_t)(2 + fixed_len + var_data.size());

    // append var data
    buf.insert(buf.end(), var_data.begin(), var_data.end());

    std::uint16_t eod = (std::uint16_t)(2 + fixed_len + var_data.size());
    if (table.num_variable_columns > 0) {
        // eod
        std::vector<std::uint8_t> tmp(2);
        write_u16_le(tmp.data(), eod);
        buf.insert(buf.end(), tmp.begin(), tmp.end());
        // offsets in reverse order: offset[num-1]..offset[0]
        for (int i = (int)table.num_variable_columns - 1; i >= 0; --i) {
            std::vector<std::uint8_t> tmp2(2);
            write_u16_le(tmp2.data(), offsets[i]);
            buf.insert(buf.end(), tmp2.begin(), tmp2.end());
        }
        // num_var
        std::vector<std::uint8_t> tmp3(2);
        write_u16_le(tmp3.data(), (std::uint16_t)table.num_variable_columns);
        buf.insert(buf.end(), tmp3.begin(), tmp3.end());
    }

    // mask
    buf.insert(buf.end(), mask.begin(), mask.end());

    if (buf.size() > 4060) {
        return Status(ErrorCode::RowTooLarge, "encoded row exceeds 4060 bytes");
    }
    return buf;
}

Result<Bytes> RowCodec::encode(const TableDef& table, const std::vector<Value>& values) {
    std::vector<Page> dummy;
    return encode(table, values, dummy);
}

} // namespace jet4
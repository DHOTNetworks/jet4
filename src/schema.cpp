#include "jet4/schema.h"
#include "jet4/datetime.h"
#include "jet4/endian.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <vector>

namespace jet4 {
namespace {

std::string ascii_upper(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

bool iequals(const std::string& a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i], cb = b[i];
        if (ca >= 'a' && ca <= 'z') ca = static_cast<char>(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z') cb = static_cast<char>(cb - 'a' + 'A');
        if (ca != cb) return false;
    }
    return true;
}

// Windows-1252 code points for the 0x80..0x9F range.  0 means "use the byte
// value directly" for the C1 controls that CP1252 leaves undefined.
constexpr char32_t CP1252_HIGH[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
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

// Decode CP1252 bytes.  Jet4 property text is always stored uncompressed in
// the database charset (windows-1252), never as UTF-16.
std::string cp1252_to_utf8(const std::uint8_t* data, std::size_t len) {
    std::string out;
    out.reserve(len);
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t b = data[i];
        if (b < 0x80) out.push_back(static_cast<char>(b));
        else if (b < 0xA0) append_utf8(out, CP1252_HIGH[b - 0x80]);
        else append_utf8(out, static_cast<char32_t>(b));
    }
    return out;
}

// Decode little-endian UTF-16 into UTF-8.  Jet4 stores every string in the
// database charset, and Jet4's charset is UTF-16LE (JetFormat.Jet4Format
// defineCharset).  Property names and uncompressed property text are therefore
// UTF-16LE, not Windows-1252.
std::string utf16le_to_utf8(const std::uint8_t* data, std::size_t len) {
    std::string out;
    out.reserve(len);
    for (std::size_t i = 0; i + 1 < len; i += 2) {
        std::uint16_t cp = static_cast<std::uint16_t>(data[i] | (data[i + 1] << 8));
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < len) {
            const std::uint16_t lo =
                static_cast<std::uint16_t>(data[i + 2] | (data[i + 3] << 8));
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                const char32_t full =
                    0x10000 + ((static_cast<char32_t>(cp) - 0xD800) << 10) +
                    (static_cast<char32_t>(lo) - 0xDC00);
                append_utf8(out, full);
                i += 2;
                continue;
            }
        }
        append_utf8(out, cp);
    }
    return out;
}

Bytes utf8_to_utf16le(const std::string& text) {
    Bytes out;
    out.reserve(text.size() * 2);
    std::size_t i = 0;
    auto put_unit = [&](std::uint16_t u) {
        out.push_back(static_cast<std::uint8_t>(u & 0xFF));
        out.push_back(static_cast<std::uint8_t>((u >> 8) & 0xFF));
    };
    while (i < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        char32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80) {
            cp = c;
        } else if ((c >> 5) == 0x06 && i + 1 < text.size()) {
            cp = ((c & 0x1F) << 6) | (text[i + 1] & 0x3F);
            extra = 1;
        } else if ((c >> 4) == 0x0E && i + 2 < text.size()) {
            cp = ((c & 0x0F) << 12) | ((text[i + 1] & 0x3F) << 6) | (text[i + 2] & 0x3F);
            extra = 2;
        } else if ((c >> 3) == 0x1E && i + 3 < text.size()) {
            cp = ((c & 0x07) << 18) | ((text[i + 1] & 0x3F) << 12) |
                 ((text[i + 2] & 0x3F) << 6) | (text[i + 3] & 0x3F);
            extra = 3;
        } else {
            cp = 0xFFFD;
        }
        i += extra + 1;
        if (cp <= 0xFFFF) {
            put_unit(static_cast<std::uint16_t>(cp));
        } else {
            const char32_t v = cp - 0x10000;
            put_unit(static_cast<std::uint16_t>(0xD800 + (v >> 10)));
            put_unit(static_cast<std::uint16_t>(0xDC00 + (v & 0x3FF)));
        }
    }
    return out;
}

std::uint16_t ru16(const std::uint8_t* p) { return read_u16_le(p); }
std::uint32_t ru32(const std::uint8_t* p) { return read_u32_le(p); }

struct Reader {
    const Bytes& data;
    std::size_t pos = 0;
    bool utf16 = true; // Jet4 property blobs use the UTF-16LE database charset
    bool ok = true;

    explicit Reader(const Bytes& d) : data(d) {}
    bool need(std::size_t n) {
        if (!ok || pos + n > data.size()) { ok = false; return false; }
        return true;
    }
    std::uint8_t u8() { if (!need(1)) return 0; return data[pos++]; }
    std::uint16_t u16() { if (!need(2)) return 0; std::uint16_t v = ru16(data.data() + pos); pos += 2; return v; }
    std::uint32_t u32() { if (!need(4)) return 0; std::uint32_t v = ru32(data.data() + pos); pos += 4; return v; }
    Bytes bytes(std::size_t n) {
        if (!need(n)) return {};
        Bytes out(data.begin() + pos, data.begin() + pos + n);
        pos += n;
        return out;
    }
    std::string string(std::size_t n) {
        if (!need(n)) return {};
        std::string out = utf16 ? utf16le_to_utf8(data.data() + pos, n)
                                : cp1252_to_utf8(data.data() + pos, n);
        pos += n;
        return out;
    }
};

std::string read_prop_name(Reader& r) {
    const std::uint16_t len = r.u16();
    return r.string(len);
}

Result<PropertyValue> decode_property_value(std::uint8_t type, const Bytes& data,
                                            bool utf16) {
    switch (type) {
        case 0x01: // BOOLEAN
            return PropertyValue{data.empty() ? false : data[0] != 0};
        case 0x02: // BYTE
            return PropertyValue{data.empty() ? std::uint8_t{0} : data[0]};
        case 0x03: // INT
            if (data.size() < 2) return Status(ErrorCode::CorruptFile, "property INT truncated");
            return PropertyValue{static_cast<std::int16_t>(ru16(data.data()))};
        case 0x04: // LONG
            if (data.size() < 4) return Status(ErrorCode::CorruptFile, "property LONG truncated");
            return PropertyValue{static_cast<std::int32_t>(ru32(data.data()))};
        case 0x05: { // MONEY
            if (data.size() < 8) return Status(ErrorCode::CorruptFile, "property MONEY truncated");
            std::uint64_t u = 0;
            for (int i = 7; i >= 0; --i) u = (u << 8) | data[static_cast<std::size_t>(i)];
            return PropertyValue{Money{static_cast<std::int64_t>(u)}};
        }
        case 0x06: { // FLOAT
            if (data.size() < 4) return Status(ErrorCode::CorruptFile, "property FLOAT truncated");
            float f = 0;
            std::memcpy(&f, data.data(), 4);
            return PropertyValue{f};
        }
        case 0x07: { // DOUBLE
            if (data.size() < 8) return Status(ErrorCode::CorruptFile, "property DOUBLE truncated");
            double d = 0;
            std::memcpy(&d, data.data(), 8);
            return PropertyValue{d};
        }
        case 0x08: { // SHORT_DATE_TIME
            if (data.size() < 8) return Status(ErrorCode::CorruptFile, "property date truncated");
            double d = 0;
            std::memcpy(&d, data.data(), 8);
            return PropertyValue{DateTime{d}};
        }
        case 0x09: case 0x11: // BINARY / BIG_BINARY
            return PropertyValue{data};
        case 0x0A: case 0x0C: // TEXT / MEMO
            // Property text is uncompressed, but honour the standard 0xFF 0xFE
            // compressed-Unicode form if an authoring tool ever emits it.
            if (data.size() >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
                std::string out;
                std::size_t start = 2, end = 2;
                bool compressed = true;
                auto segment = [&](std::size_t s, std::size_t e, bool comp) {
                    if (e <= s) return;
                    if (comp) {
                        for (std::size_t i = s; i < e; ++i) {
                            append_utf8(out, data[i]);
                        }
                    } else {
                        // UTF-16LE
                        for (std::size_t i = s; i + 1 < e; i += 2) {
                            std::uint16_t cp = static_cast<std::uint16_t>(data[i] | (data[i + 1] << 8));
                            if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < e) {
                                std::uint16_t lo = static_cast<std::uint16_t>(data[i + 2] | (data[i + 3] << 8));
                                char32_t full = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                append_utf8(out, full);
                                i += 2;
                            } else {
                                append_utf8(out, cp);
                            }
                        }
                    }
                };
                while (end < data.size()) {
                    if (data[end] == 0x00) {
                        segment(start, end, compressed);
                        compressed = !compressed;
                        ++end;
                        start = end;
                    } else {
                        ++end;
                    }
                }
                segment(start, end, compressed);
                return PropertyValue{out};
            }
            return PropertyValue{utf16 ? utf16le_to_utf8(data.data(), data.size())
                                        : cp1252_to_utf8(data.data(), data.size())};
        case 0x0B: // OLE
            return PropertyValue{data};
        case 0x0F: { // GUID
            if (data.size() < 16) return Status(ErrorCode::CorruptFile, "property GUID truncated");
            Guid g;
            std::memcpy(g.b, data.data(), 16);
            return PropertyValue{g};
        }
        case 0x10: { // NUMERIC
            if (data.size() < 17) return Status(ErrorCode::CorruptFile, "property NUMERIC truncated");
            Numeric n;
            n.negative = data[0] != 0;
            for (int group = 0; group < 4; ++group) {
                const std::uint8_t* g = data.data() + 1 + group * 4;
                n.magnitude[static_cast<std::size_t>(group) * 4 + 0] = g[3];
                n.magnitude[static_cast<std::size_t>(group) * 4 + 1] = g[2];
                n.magnitude[static_cast<std::size_t>(group) * 4 + 2] = g[1];
                n.magnitude[static_cast<std::size_t>(group) * 4 + 3] = g[0];
            }
            // Property numeric values carry no per-column scale; Jackcess uses
            // the owning column's scale, which does not exist here.  Keep the
            // raw magnitude and scale 0; the value round-trips byte-exactly.
            n.scale = 0;
            return PropertyValue{n};
        }
        case 0x13: { // BIG_INT
            if (data.size() < 8) return Status(ErrorCode::CorruptFile, "property BIG_INT truncated");
            std::uint64_t u = 0;
            for (int i = 7; i >= 0; --i) u = (u << 8) | data[static_cast<std::size_t>(i)];
            return PropertyValue{static_cast<std::int64_t>(u)};
        }
        case 0x14: { // EXT_DATE_TIME
            ExtDateTime e;
            if (!decode_ext_datetime(data.data(), data.size(), e)) {
                return Status(ErrorCode::CorruptFile, "property EXT_DATE_TIME malformed");
            }
            return PropertyValue{e};
        }
        default:
            return PropertyValue{data};
    }
}

// Decode the values of a property block into `map`.  The caller has already
// consumed the block header and the map-name block.
Status read_values(Reader& r, std::size_t end,
                   const std::vector<std::string>& names, PropertyMap& map) {
    while (r.pos < end) {
        const std::uint16_t value_len = r.u16();
        if (!r.ok) return Status(ErrorCode::CorruptFile, "property value length truncated");
        if (value_len < 8) return Status(ErrorCode::CorruptFile, "property value length too small");
        const std::size_t value_end = r.pos + value_len - 2;
        if (value_end > end) {
            return Status(ErrorCode::CorruptFile, "property value overruns block");
        }
        Property prop;
        prop.flags = r.u8();
        prop.type = r.u8();
        const std::uint16_t name_idx = r.u16();
        const std::uint16_t data_size = r.u16();
        if (!r.ok) return Status(ErrorCode::CorruptFile, "property value header truncated");
        if (name_idx >= names.size()) {
            return Status(ErrorCode::CorruptFile,
                          "property name index out of range: " + std::to_string(name_idx));
        }
        prop.name = names[name_idx];
        Bytes data = r.bytes(data_size);
        if (!r.ok) return Status(ErrorCode::CorruptFile, "property value data truncated");
        auto decoded = decode_property_value(prop.type, data, r.utf16);
        if (!decoded.ok()) return decoded.status();
        prop.value = std::move(decoded.value());
        map.add(std::move(prop));
        r.pos = value_end;
    }
    if (!r.ok) return Status(ErrorCode::CorruptFile, "property value block truncated");
    return Status::Ok();
}

void append_u8(Bytes& out, std::uint8_t v) { out.push_back(v); }
void append_u16(Bytes& out, std::uint16_t v) {
    std::uint8_t b[2];
    write_u16_le(b, v);
    out.insert(out.end(), b, b + 2);
}
void append_u32(Bytes& out, std::uint32_t v) {
    std::uint8_t b[4];
    write_u32_le(b, v);
    out.insert(out.end(), b, b + 4);
}
void append_u64(Bytes& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}
void append_name(Bytes& out, const std::string& name) {
    Bytes enc = utf8_to_utf16le(name);
    append_u16(out, static_cast<std::uint16_t>(enc.size()));
    out.insert(out.end(), enc.begin(), enc.end());
}

Result<Bytes> encode_property_data(std::uint8_t type, const PropertyValue& value) {
    Bytes out;
    switch (type) {
        case 0x01:
            append_u8(out, (std::holds_alternative<bool>(value) && std::get<bool>(value)) ? 1 : 0);
            break;
        case 0x02:
            append_u8(out, std::holds_alternative<std::uint8_t>(value) ? std::get<std::uint8_t>(value) : 0);
            break;
        case 0x03: {
            std::int16_t v = std::holds_alternative<std::int16_t>(value) ? std::get<std::int16_t>(value) : 0;
            append_u16(out, static_cast<std::uint16_t>(v));
            break;
        }
        case 0x04: {
            std::int32_t v = std::holds_alternative<std::int32_t>(value) ? std::get<std::int32_t>(value) : 0;
            append_u32(out, static_cast<std::uint32_t>(v));
            break;
        }
        case 0x05: {
            std::int64_t v = std::holds_alternative<Money>(value) ? std::get<Money>(value).scaled : 0;
            append_u64(out, static_cast<std::uint64_t>(v));
            break;
        }
        case 0x06: {
            float f = std::holds_alternative<float>(value) ? std::get<float>(value) : 0.0f;
            std::uint8_t b[4];
            std::memcpy(b, &f, 4);
            out.insert(out.end(), b, b + 4);
            break;
        }
        case 0x07: {
            double d = std::holds_alternative<double>(value) ? std::get<double>(value) : 0.0;
            std::uint8_t b[8];
            std::memcpy(b, &d, 8);
            out.insert(out.end(), b, b + 8);
            break;
        }
        case 0x08: {
            double d = 0.0;
            if (std::holds_alternative<DateTime>(value)) d = std::get<DateTime>(value).ole;
            else if (std::holds_alternative<double>(value)) d = std::get<double>(value);
            std::uint8_t b[8];
            std::memcpy(b, &d, 8);
            out.insert(out.end(), b, b + 8);
            break;
        }
        case 0x09: case 0x0B: case 0x11:
            if (std::holds_alternative<Bytes>(value)) out = std::get<Bytes>(value);
            break;
        case 0x0A: case 0x0C: {
            std::string s;
            if (std::holds_alternative<std::string>(value)) s = std::get<std::string>(value);
            out = utf8_to_utf16le(s);
            break;
        }
        case 0x0F:
            if (std::holds_alternative<Guid>(value)) {
                const Guid& g = std::get<Guid>(value);
                out.assign(g.b, g.b + 16);
            }
            break;
        case 0x10:
            if (std::holds_alternative<Numeric>(value)) {
                const Numeric& n = std::get<Numeric>(value);
                append_u8(out, n.negative ? 0x80 : 0x00);
                for (int group = 0; group < 4; ++group) {
                    append_u8(out, n.magnitude[static_cast<std::size_t>(group) * 4 + 3]);
                    append_u8(out, n.magnitude[static_cast<std::size_t>(group) * 4 + 2]);
                    append_u8(out, n.magnitude[static_cast<std::size_t>(group) * 4 + 1]);
                    append_u8(out, n.magnitude[static_cast<std::size_t>(group) * 4 + 0]);
                }
            }
            break;
        case 0x13:
            append_u64(out, static_cast<std::uint64_t>(
                                std::holds_alternative<std::int64_t>(value) ? std::get<std::int64_t>(value) : 0));
            break;
        case 0x14: {
            ExtDateTime e;
            if (std::holds_alternative<ExtDateTime>(value)) e = std::get<ExtDateTime>(value);
            std::array<std::uint8_t, 42> encoded{};
            if (!encode_ext_datetime(e, encoded)) {
                return Status(ErrorCode::InvalidArgument, "property EXT_DATE_TIME out of range");
            }
            out.assign(encoded.begin(), encoded.end());
            break;
        }
        default:
            if (std::holds_alternative<Bytes>(value)) out = std::get<Bytes>(value);
            break;
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// PropertyMap
// ---------------------------------------------------------------------------

const Property* PropertyMap::find(const std::string& name) const {
    return find(std::string_view(name));
}

const Property* PropertyMap::find(std::string_view name) const {
    for (const auto& p : properties_) {
        if (iequals(p.name, name)) return &p;
    }
    return nullptr;
}

const PropertyValue* PropertyMap::value(const std::string& name) const {
    const Property* p = find(name);
    return p ? &p->value : nullptr;
}

std::string PropertyMap::text(const std::string& name, const std::string& fallback) const {
    const PropertyValue* v = value(name);
    if (v && std::holds_alternative<std::string>(*v)) return std::get<std::string>(*v);
    return fallback;
}

bool PropertyMap::boolean(const std::string& name, bool fallback) const {
    const PropertyValue* v = value(name);
    if (v && std::holds_alternative<bool>(*v)) return std::get<bool>(*v);
    return fallback;
}

std::optional<std::int64_t> PropertyMap::integer(const std::string& name) const {
    const PropertyValue* v = value(name);
    if (!v) return std::nullopt;
    if (std::holds_alternative<std::uint8_t>(*v)) return std::get<std::uint8_t>(*v);
    if (std::holds_alternative<std::int16_t>(*v)) return std::get<std::int16_t>(*v);
    if (std::holds_alternative<std::int32_t>(*v)) return std::get<std::int32_t>(*v);
    if (std::holds_alternative<std::int64_t>(*v)) return std::get<std::int64_t>(*v);
    return std::nullopt;
}

void PropertyMap::add(Property prop) {
    const std::string key = ascii_upper(prop.name);
    for (auto& existing : properties_) {
        if (ascii_upper(existing.name) == key) {
            existing = std::move(prop);
            return;
        }
    }
    properties_.push_back(std::move(prop));
}

const PropertyMap* PropertyMaps::column(const std::string& name) const {
    auto it = columns_.find(ascii_upper(name));
    return it == columns_.end() ? nullptr : &it->second;
}

const PropertyMap* PropertyMaps::index(const std::string& name) const {
    auto it = indexes_.find(ascii_upper(name));
    return it == indexes_.end() ? nullptr : &it->second;
}

PropertyMap& PropertyMaps::column(const std::string& name) {
    return columns_[ascii_upper(name)];
}

PropertyMap& PropertyMaps::index(const std::string& name) {
    return indexes_[ascii_upper(name)];
}

namespace {

bool rename_map_key(std::map<std::string, PropertyMap>& maps,
                    const std::string& from, const std::string& to) {
    auto it = maps.find(ascii_upper(from));
    if (it == maps.end()) return false;
    PropertyMap value = std::move(it->second);
    maps.erase(it);
    maps[ascii_upper(to)] = std::move(value);
    return true;
}

} // anon

bool PropertyMaps::rename_column(const std::string& from, const std::string& to) {
    return rename_map_key(columns_, from, to);
}

bool PropertyMaps::erase_column(const std::string& name) {
    return columns_.erase(ascii_upper(name)) != 0;
}

bool PropertyMaps::rename_index(const std::string& from, const std::string& to) {
    return rename_map_key(indexes_, from, to);
}

bool PropertyMaps::erase_index(const std::string& name) {
    return indexes_.erase(ascii_upper(name)) != 0;
}

std::string decode_cp1252(const std::uint8_t* data, std::size_t len) {
    return cp1252_to_utf8(data, len);
}

Bytes encode_cp1252(const std::string& text) {
    Bytes out;
    out.reserve(text.size());
    // Reverse lookup for the 0x80..0x9F block.
    auto reverse = [](char32_t cp) -> int {
        for (int i = 0; i < 32; ++i) {
            if (CP1252_HIGH[i] == cp) return 0x80 + i;
        }
        return -1;
    };
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        char32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80) { cp = c; }
        else if ((c >> 5) == 0x06 && i + 1 < text.size()) {
            cp = ((c & 0x1F) << 6) | (text[i + 1] & 0x3F);
            extra = 1;
        } else if ((c >> 4) == 0x0E && i + 2 < text.size()) {
            cp = ((c & 0x0F) << 12) | ((text[i + 1] & 0x3F) << 6) | (text[i + 2] & 0x3F);
            extra = 2;
        } else if ((c >> 3) == 0x1E && i + 3 < text.size()) {
            cp = ((c & 0x07) << 18) | ((text[i + 1] & 0x3F) << 12) |
                 ((text[i + 2] & 0x3F) << 6) | (text[i + 3] & 0x3F);
            extra = 3;
        } else {
            cp = 0xFFFD;
        }
        i += extra + 1;
        if (cp < 0x80) out.push_back(static_cast<std::uint8_t>(cp));
        else if (cp >= 0xA0 && cp <= 0xFF) out.push_back(static_cast<std::uint8_t>(cp));
        else {
            int mapped = reverse(cp);
            out.push_back(static_cast<std::uint8_t>(mapped >= 0 ? mapped : '?'));
        }
    }
    return out;
}

Result<PropertyMaps> decode_property_maps(const Bytes& blob) {
    PropertyMaps maps;
    if (blob.empty()) return maps;
    if (blob.size() < 4) {
        return Status(ErrorCode::CorruptFile, "property map header truncated");
    }
    if (!((blob[0] == 'M' && blob[1] == 'R' && blob[2] == '2' && blob[3] == 0) ||
          (blob[0] == 'K' && blob[1] == 'K' && blob[2] == 'D' && blob[3] == 0))) {
        return Status(ErrorCode::CorruptFile, "unknown property map type");
    }

    Reader r(blob);
    // MR2 = Jet4 (UTF-16LE charset); KKD = Jet3 (platform charset / CP1252
    // fallback).
    r.utf16 = (blob[0] == 'M');
    r.pos = 4;
    std::vector<std::string> names;
    while (r.pos < blob.size()) {
        const std::uint32_t len = r.u32();
        if (!r.ok) return Status(ErrorCode::CorruptFile, "property block length truncated");
        if (len < 6) return Status(ErrorCode::CorruptFile, "property block length invalid");
        const std::size_t end = r.pos + len - 4;
        if (end > blob.size()) return Status(ErrorCode::CorruptFile, "property block overruns blob");
        const std::uint16_t type = r.u16();
        if (!r.ok) return Status(ErrorCode::CorruptFile, "property block type truncated");

        if (type == 0x80) {
            names.clear();
            while (r.pos < end) {
                names.push_back(read_prop_name(r));
                if (!r.ok) return Status(ErrorCode::CorruptFile, "property name truncated");
            }
        } else if (type == 0x00 || type == 0x01 || type == 0x02) {
            // The value block starts with u32 length, then a name when the
            // block is longer than 6 bytes.  That name selects the map.
            PropertyMap* target = &maps.default_map();
            if (r.pos < end) {
                const std::size_t name_block_start = r.pos;
                const std::uint32_t name_len = r.u32();
                if (!r.ok) return Status(ErrorCode::CorruptFile, "property map name truncated");
                if (name_len < 4 || name_block_start + name_len > end) {
                    return Status(ErrorCode::CorruptFile, "property map name overruns block");
                }
                if (name_len > 6) {
                    const std::string map_name = read_prop_name(r);
                    if (!r.ok) return Status(ErrorCode::CorruptFile, "property map name truncated");
                    if (type == 0x01) target = &maps.column(map_name);
                    else if (type == 0x02) target = &maps.index(map_name);
                }
                r.pos = name_block_start + name_len;
            }
            Status st = read_values(r, end, names, *target);
            if (!st.ok()) return st;
        }
        r.pos = end;
    }
    if (!r.ok) return Status(ErrorCode::CorruptFile, "property map truncated");
    return maps;
}

Result<Bytes> encode_property_maps(const PropertyMaps& maps) {
    // Collect names in first-seen order across all maps.
    std::vector<std::string> names;
    std::set<std::string> seen;
    auto note = [&](const PropertyMap& m) {
        for (const auto& p : m.properties()) {
            const std::string key = ascii_upper(p.name);
            if (seen.insert(key).second) names.push_back(p.name);
        }
    };
    note(maps.default_map());
    for (const auto& [_, m] : maps.columns()) note(m);
    for (const auto& [_, m] : maps.indexes()) note(m);
    if (names.empty()) return Bytes{};

    Bytes out = {'M', 'R', '2', 0};

    // Name list block.
    {
        const std::size_t start = out.size();
        append_u32(out, 0);
        append_u16(out, 0x80);
        for (const auto& n : names) append_name(out, n);
        const std::uint32_t len = static_cast<std::uint32_t>(out.size() - start);
        out[start + 0] = static_cast<std::uint8_t>(len & 0xFF);
        out[start + 1] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
        out[start + 2] = static_cast<std::uint8_t>((len >> 16) & 0xFF);
        out[start + 3] = static_cast<std::uint8_t>((len >> 24) & 0xFF);
    }

    auto write_block = [&](const PropertyMap& map, std::uint16_t block_type,
                           const std::string& map_name) {
        const std::size_t start = out.size();
        append_u32(out, 0);
        append_u16(out, block_type);

        // Name block: always written, even for the default map (length 4).
        {
            const std::size_t name_start = out.size();
            append_u32(out, 0);
            if (!map_name.empty()) append_name(out, map_name);
            const std::uint32_t name_len = static_cast<std::uint32_t>(out.size() - name_start);
            for (int i = 0; i < 4; ++i) {
                out[name_start + static_cast<std::size_t>(i)] =
                    static_cast<std::uint8_t>((name_len >> (8 * i)) & 0xFF);
            }
        }

        for (std::size_t idx = 0; idx < names.size(); ++idx) {
            const Property* prop = map.find(names[idx]);
            if (prop == nullptr) continue;
            auto data = encode_property_data(prop->type, prop->value);
            if (!data.ok()) continue;
            const std::size_t value_start = out.size();
            append_u16(out, 0);
            append_u8(out, prop->flags);
            append_u8(out, prop->type);
            append_u16(out, static_cast<std::uint16_t>(idx));
            append_u16(out, static_cast<std::uint16_t>(data.value().size()));
            out.insert(out.end(), data.value().begin(), data.value().end());
            const std::uint16_t value_len =
                static_cast<std::uint16_t>(out.size() - value_start);
            out[value_start + 0] = static_cast<std::uint8_t>(value_len & 0xFF);
            out[value_start + 1] = static_cast<std::uint8_t>((value_len >> 8) & 0xFF);
        }
        const std::uint32_t len = static_cast<std::uint32_t>(out.size() - start);
        for (int i = 0; i < 4; ++i) {
            out[start + static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((len >> (8 * i)) & 0xFF);
        }
    };

    if (!maps.default_map().empty()) write_block(maps.default_map(), 0x00, "");
    for (const auto& [name, m] : maps.columns()) {
        if (!m.empty()) write_block(m, 0x01, name);
    }
    for (const auto& [name, m] : maps.indexes()) {
        if (!m.empty()) write_block(m, 0x02, name);
    }
    return out;
}

} // namespace jet4

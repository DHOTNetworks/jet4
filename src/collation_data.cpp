// Jet 4 text collation (index key bodies).
//
// Behavioural oracle: Jackcess GeneralLegacyIndexCodes, GeneralIndexCodes and
// General97IndexCodes.  The weight tables are embedded verbatim from the
// Jackcess resources by jet4/tools/gen_collation_tables.py.
//
// Supported sort orders are exactly the three Jackcess implements:
//   General Legacy (1033,  0)
//   General        (1033,  1)
//   General 97     (1033, -1)
// Anything else is reported as UnsupportedSortOrder rather than silently
// producing an index key whose ordering we cannot guarantee.

#include "jet4/collation.h"

#include "collation_tables.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace jet4 {
namespace {

constexpr std::uint16_t GENERAL_SORT_ORDER = 1033;

constexpr std::uint8_t END_TEXT = 0x01;
constexpr std::uint8_t END_EXTRA_TEXT = 0x00;

constexpr std::uint8_t UNPRINTABLE_COUNT_START = 7;
constexpr std::uint8_t UNPRINTABLE_COUNT_MULTIPLIER = 4;
constexpr std::uint16_t UNPRINTABLE_OFFSET_FLAGS = 0x8000;
constexpr std::uint8_t UNPRINTABLE_MIDFIX = 0x06;

constexpr std::uint8_t INTERNATIONAL_EXTRA_PLACEHOLDER = 0x02;

constexpr std::uint8_t CRAZY_CODE_START = 0x80;
constexpr std::uint8_t CRAZY_CODE_1 = 0x02;
constexpr std::uint8_t CRAZY_CODE_2 = 0x03;
constexpr std::uint8_t CRAZY_CODES_SUFFIX_START = 0xFF;
constexpr std::uint8_t CRAZY_CODES_SUFFIX_MIDFIX = 0x02;
constexpr std::uint8_t CRAZY_CODES_SUFFIX_SEPARATOR = 0xFF;
constexpr std::uint8_t CRAZY_CODES_SUFFIX_REPEAT = 0x80;
constexpr int CRAZY_CODES_PER_SUFFIX_REPEAT = 7;
constexpr std::uint8_t CRAZY_CODES_UNPRINT_SUFFIX = 0xFF;

constexpr int MAX_TEXT_INDEX_CHAR_LENGTH = 255;

// Jackcess General 97 extended mapping range.
constexpr std::uint16_t FIRST_MAP_CHAR = 338;
constexpr std::uint16_t LAST_MAP_CHAR = 8482;

enum class HandlerType : std::uint8_t {
    Simple,
    International,
    Unprintable,
    UnprintableExt,
    InternationalExt,
    Significant,
    Surrogate,
    Ignored,
};

struct Handler {
    HandlerType type = HandlerType::Ignored;
    std::vector<std::uint8_t> inlineBytes;
    std::vector<std::uint8_t> extraBytes;
    std::vector<std::uint8_t> unprintBytes;
    std::int8_t extraModifier = 0;
    std::uint8_t crazyFlag = 0;
};

std::vector<std::uint8_t> codesToBytes(std::string_view codes, bool required) {
    if (codes.empty()) {
        if (required) throw std::runtime_error("empty code bytes");
        return {};
    }
    std::string hex(codes);
    if (hex.size() % 2 != 0) hex.insert(hex.begin(), '0');
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        char* end = nullptr;
        // Keep the substring alive in a named variable: taking c_str() of
        // a temporary and dereferencing `end` after the full expression is
        // use-after-scope (caught by ASan).
        const std::string pair = hex.substr(i, 2);
        const long value = std::strtol(pair.c_str(), &end, 16);
        if (end == nullptr || *end != '\0') {
            throw std::runtime_error("bad hex code");
        }
        out.push_back(static_cast<std::uint8_t>(value));
    }
    return out;
}

std::vector<std::string> splitFields(std::string_view line) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t pos = line.find(',', start);
        if (pos == std::string_view::npos) {
            parts.emplace_back(line.substr(start));
            break;
        }
        parts.emplace_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

Handler parseHandler(std::string_view line) {
    if (line.empty()) throw std::runtime_error("empty code line");
    const char prefix = line[0];
    const std::vector<std::string> parts = splitFields(line.substr(1));
    Handler h;
    switch (prefix) {
        case 'S':
            if (parts.size() != 1) throw std::runtime_error("bad S code");
            h.type = HandlerType::Simple;
            h.inlineBytes = codesToBytes(parts[0], true);
            break;
        case 'I':
            if (parts.size() != 2) throw std::runtime_error("bad I code");
            h.type = HandlerType::International;
            h.inlineBytes = codesToBytes(parts[0], true);
            h.extraBytes = codesToBytes(parts[1], true);
            break;
        case 'U':
            if (parts.size() != 1) throw std::runtime_error("bad U code");
            h.type = HandlerType::Unprintable;
            h.unprintBytes = codesToBytes(parts[0], true);
            break;
        case 'P': {
            if (parts.size() != 1) throw std::runtime_error("bad P code");
            h.type = HandlerType::UnprintableExt;
            const auto bytes = codesToBytes(parts[0], true);
            if (bytes.size() != 1) throw std::runtime_error("bad P code length");
            h.extraModifier = static_cast<std::int8_t>(bytes[0]);
            break;
        }
        case 'Z':
            if (parts.size() != 3) throw std::runtime_error("bad Z code");
            h.type = HandlerType::InternationalExt;
            h.inlineBytes = codesToBytes(parts[0], true);
            h.extraBytes = codesToBytes(parts[1], false);
            h.crazyFlag = (parts[2] == "1") ? CRAZY_CODE_1 : CRAZY_CODE_2;
            break;
        case 'G':
            if (parts.size() != 1) throw std::runtime_error("bad G code");
            h.type = HandlerType::Significant;
            h.inlineBytes = codesToBytes(parts[0], true);
            break;
        case 'X':
            h.type = HandlerType::Ignored;
            break;
        default:
            throw std::runtime_error(std::string("unknown code prefix ") + prefix);
    }
    return h;
}

bool isSurrogate(std::uint16_t c) { return c >= 0xD800 && c <= 0xDFFF; }

Handler generalSurrogateHandler(std::uint16_t c) {
    Handler h;
    h.type = HandlerType::Surrogate;
    int idx = 0;
    std::uint8_t extra = 0x3F;
    if (c >= 0xDC00) {
        const int off = (c - 0xDC00) % 1024;
        int idxOffset = 0;
        if (off < 8) {
            idxOffset = 9992;
        } else if (off < 8 + 254) {
            idxOffset = 9990;
        } else if (off < 8 + 254 + 254) {
            idxOffset = 9988;
        } else if (off < 8 + 254 + 254 + 254) {
            idxOffset = 9986;
        } else {
            idxOffset = 9984;
        }
        idx = c - idxOffset;
    } else if (c < 0xD840) {
        idx = c - 10238;
    } else if (c < 0xD880) {
        idx = c + 9666;
        extra = 0x3E;
    } else if (c < 0xDB80) {
        // The weight table gives this run no weight at all.
        h.type = HandlerType::Ignored;
        return h;
    } else {
        idx = c + 9090;
        extra = 0x3E;
    }
    h.inlineBytes = {static_cast<std::uint8_t>((idx >> 8) & 0xFF),
                     static_cast<std::uint8_t>(idx & 0xFF)};
    h.extraBytes = {extra};
    return h;
}

enum class SurrogateMode { Ignore, General };

// Parse `last - first + 1` handlers from a Jackcess codes file.  The ext files
// omit the two surrogate runs, so those positions are reconstructed instead of
// consuming a line; assigning lines sequentially would shift every high code
// point by 2048 entries.
std::vector<Handler> loadCodes(const char* text, int first, int last,
                               SurrogateMode mode) {
    std::vector<Handler> out(static_cast<std::size_t>(last - first + 1));
    const char* cursor = text;
    for (int code = first; code <= last; ++code) {
        if (isSurrogate(static_cast<std::uint16_t>(code))) {
            out[static_cast<std::size_t>(code - first)] =
                (mode == SurrogateMode::General)
                    ? generalSurrogateHandler(static_cast<std::uint16_t>(code))
                    : Handler{};
            continue;
        }
        const char* nl = std::strchr(cursor, '\n');
        const std::size_t len =
            (nl != nullptr) ? static_cast<std::size_t>(nl - cursor)
                            : std::strlen(cursor);
        out[static_cast<std::size_t>(code - first)] =
            parseHandler(std::string_view(cursor, len));
        cursor = (nl != nullptr) ? nl + 1 : cursor + len;
    }
    while (*cursor == '\n') ++cursor;
    if (*cursor != '\0') {
        throw std::runtime_error("unconsumed code table data");
    }
    return out;
}

std::vector<std::uint16_t> loadMappings(const char* text, int first, int last) {
    std::vector<std::uint16_t> out(static_cast<std::size_t>(last - first + 1), 0);
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const std::size_t comma = line.find(',');
        if (comma == std::string::npos) {
            throw std::runtime_error("bad mapping line");
        }
        const int from = std::atoi(line.substr(0, comma).c_str());
        const int to = std::atoi(line.substr(comma + 1).c_str());
        if (from < first || from > last) {
            throw std::runtime_error("mapping out of range");
        }
        out[static_cast<std::size_t>(from - first)] =
            static_cast<std::uint16_t>(to);
    }
    return out;
}

struct CollationData {
    std::vector<Handler> base;    // 0x0000..0x00FF
    std::vector<Handler> ext;     // 0x0100..0xFFFF (legacy/general only)
    std::vector<std::uint16_t> mapping; // General 97 ext remap
};

const CollationData& legacyData() {
    static const CollationData data = [] {
        CollationData d;
        d.base = loadCodes(collation_tables::GENLEG_CODES, 0x00, 0xFF,
                           SurrogateMode::Ignore);
        d.ext = loadCodes(collation_tables::GENLEG_EXT_CODES, 0x100, 0xFFFF,
                          SurrogateMode::Ignore);
        return d;
    }();
    return data;
}

const CollationData& generalData() {
    static const CollationData data = [] {
        CollationData d;
        d.base = loadCodes(collation_tables::GEN_CODES, 0x00, 0xFF,
                           SurrogateMode::Ignore);
        d.ext = loadCodes(collation_tables::GEN_EXT_CODES, 0x100, 0xFFFF,
                          SurrogateMode::General);
        return d;
    }();
    return data;
}

const CollationData& general97Data() {
    static const CollationData data = [] {
        CollationData d;
        d.base = loadCodes(collation_tables::GEN97_CODES, 0x00, 0xFF,
                           SurrogateMode::Ignore);
        d.mapping = loadMappings(collation_tables::GEN97_MAPPINGS,
                                 FIRST_MAP_CHAR, LAST_MAP_CHAR);
        return d;
    }();
    return data;
}

const Handler& getHandler(const CollationData& data, CollationKind kind,
                          std::uint16_t c) {
    if (c <= 0xFF) return data.base[c];
    if (kind == CollationKind::General97) {
        if (c < FIRST_MAP_CHAR || c > LAST_MAP_CHAR) {
            static const Handler ignored;
            return ignored;
        }
        const std::uint16_t mapped =
            data.mapping[static_cast<std::size_t>(c - FIRST_MAP_CHAR)];
        return data.base[mapped];
    }
    return data.ext[static_cast<std::size_t>(c - 0x100)];
}

bool utf8ToUtf16(const std::string& in, std::u16string& out) {
    out.clear();
    out.reserve(in.size());
    std::size_t i = 0;
    while (i < in.size()) {
        const auto c = static_cast<unsigned char>(in[i]);
        char32_t cp = 0;
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= in.size() ||
                (static_cast<unsigned char>(in[i + 1]) & 0xC0) != 0x80) {
                return false;
            }
            cp = (static_cast<char32_t>(c & 0x1F) << 6) |
                 (static_cast<unsigned char>(in[i + 1]) & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= in.size() ||
                (static_cast<unsigned char>(in[i + 1]) & 0xC0) != 0x80 ||
                (static_cast<unsigned char>(in[i + 2]) & 0xC0) != 0x80) {
                return false;
            }
            cp = (static_cast<char32_t>(c & 0x0F) << 12) |
                 (static_cast<char32_t>(static_cast<unsigned char>(in[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(in[i + 2]) & 0x3F);
            if (cp < 0x800) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= in.size() ||
                (static_cast<unsigned char>(in[i + 1]) & 0xC0) != 0x80 ||
                (static_cast<unsigned char>(in[i + 2]) & 0xC0) != 0x80 ||
                (static_cast<unsigned char>(in[i + 3]) & 0xC0) != 0x80) {
                return false;
            }
            cp = (static_cast<char32_t>(c & 0x07) << 18) |
                 (static_cast<char32_t>(static_cast<unsigned char>(in[i + 1]) & 0x3F) << 12) |
                 (static_cast<char32_t>(static_cast<unsigned char>(in[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(in[i + 3]) & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return true;
}

// Applies Jackcess toIndexCharSequence: cap at 255 UTF-16 units, then drop
// trailing spaces.
std::u16string indexCharSequence(const std::string& utf8, bool& ok) {
    std::u16string str;
    ok = utf8ToUtf16(utf8, str);
    if (!ok) return {};
    if (str.size() > MAX_TEXT_INDEX_CHAR_LENGTH) {
        str.resize(MAX_TEXT_INDEX_CHAR_LENGTH);
    }
    while (!str.empty() && str.back() == u' ') str.pop_back();
    return str;
}

struct ExtraStream {
    std::vector<std::uint8_t> bytes;
    int numChars = 0;
    int unprintablePrefixLen = 0;
    void fill(int n, std::uint8_t b) { bytes.insert(bytes.end(), n, b); }
    void write(const std::vector<std::uint8_t>& v) {
        bytes.insert(bytes.end(), v.begin(), v.end());
    }
    void trimTrailing(std::uint8_t minc, std::uint8_t maxc) {
        int idx = static_cast<int>(bytes.size()) - 1;
        while (idx >= 0 && bytes[static_cast<std::size_t>(idx)] >= minc &&
               bytes[static_cast<std::size_t>(idx)] <= maxc) {
            --idx;
        }
        bytes.resize(static_cast<std::size_t>(idx + 1));
    }
};

void writeExtraCodes(int charOffset, const std::vector<std::uint8_t>& bytes,
                     std::int8_t extraCodeModifier, ExtraStream& extra) {
    if (extra.numChars < charOffset) {
        const int fillChars = charOffset - extra.numChars;
        extra.fill(fillChars, INTERNATIONAL_EXTRA_PLACEHOLDER);
        extra.numChars += fillChars;
    }
    if (!bytes.empty()) {
        extra.write(bytes);
        extra.numChars += 1;
    } else if (extraCodeModifier != 0) {
        const int lastIdx = static_cast<int>(extra.bytes.size()) - 1;
        if (lastIdx >= 0) {
            extra.bytes[static_cast<std::size_t>(lastIdx)] =
                static_cast<std::uint8_t>(
                    extra.bytes[static_cast<std::size_t>(lastIdx)] +
                    extraCodeModifier);
        } else {
            extra.bytes.push_back(
                static_cast<std::uint8_t>(extraCodeModifier));
            extra.unprintablePrefixLen = 1;
        }
    }
}

void writeUnprintableCodes(int charOffset,
                           const std::vector<std::uint8_t>& bytes,
                           std::vector<std::uint8_t>& unprintable,
                           const ExtraStream* extra) {
    int unprintCharOffset = charOffset;
    if (extra != nullptr) {
        unprintCharOffset = static_cast<int>(extra->bytes.size()) +
                            (charOffset - extra->numChars) -
                            extra->unprintablePrefixLen;
    }
    const int offset =
        (UNPRINTABLE_COUNT_START + (UNPRINTABLE_COUNT_MULTIPLIER * unprintCharOffset)) |
        UNPRINTABLE_OFFSET_FLAGS;
    unprintable.push_back(static_cast<std::uint8_t>((offset >> 8) & 0xFF));
    unprintable.push_back(static_cast<std::uint8_t>(offset & 0xFF));
    unprintable.push_back(UNPRINTABLE_MIDFIX);
    unprintable.insert(unprintable.end(), bytes.begin(), bytes.end());
}

void writeCrazyCodes(const std::vector<std::uint8_t>& crazyIn,
                     std::vector<std::uint8_t>& out) {
    std::vector<std::uint8_t> crazy = crazyIn;
    while (!crazy.empty() && crazy.back() == CRAZY_CODE_2) crazy.pop_back();
    const int numCrazyChars = static_cast<int>(crazyIn.size());
    if (!crazy.empty()) {
        std::uint8_t cur = CRAZY_CODE_START;
        int idx = 0;
        for (std::uint8_t value : crazy) {
            const std::uint8_t next =
                static_cast<std::uint8_t>(value << ((2 - idx) * 2));
            cur = static_cast<std::uint8_t>(cur | next);
            ++idx;
            if (idx == 3) {
                out.push_back(cur);
                cur = CRAZY_CODE_START;
                idx = 0;
            }
        }
        if (idx > 0) out.push_back(cur);
    }
    const int numRepeats =
        (numCrazyChars + CRAZY_CODES_PER_SUFFIX_REPEAT - 1) /
        CRAZY_CODES_PER_SUFFIX_REPEAT;
    out.push_back(CRAZY_CODES_SUFFIX_START);
    out.push_back(CRAZY_CODES_SUFFIX_MIDFIX);
    out.insert(out.end(), static_cast<std::size_t>(numRepeats),
               CRAZY_CODES_SUFFIX_REPEAT);
    out.push_back(CRAZY_CODES_SUFFIX_SEPARATOR);
    out.insert(out.end(), static_cast<std::size_t>(numRepeats),
               CRAZY_CODES_SUFFIX_REPEAT);
}

std::vector<std::uint8_t> encodeLegacyOrGeneral(const std::u16string& str,
                                               bool ascending,
                                               CollationKind kind) {
    const CollationData& data = (kind == CollationKind::General)
                                    ? generalData()
                                    : legacyData();
    std::vector<std::uint8_t> out;
    out.reserve(str.size() * 2 + 8);
    ExtraStream extra;
    bool haveExtra = false;
    std::vector<std::uint8_t> unprintable;
    std::vector<std::uint8_t> crazy;
    int charOffset = 0;

    for (char16_t ch : str) {
        const Handler& h = getHandler(data, kind, ch);
        const int curCharOffset = charOffset;
        if (!h.inlineBytes.empty()) {
            out.insert(out.end(), h.inlineBytes.begin(), h.inlineBytes.end());
            ++charOffset;
        }
        if (h.type == HandlerType::Simple) continue;
        if (!h.extraBytes.empty() || h.extraModifier != 0) {
            haveExtra = true;
            writeExtraCodes(curCharOffset, h.extraBytes, h.extraModifier, extra);
        }
        if (!h.unprintBytes.empty()) {
            writeUnprintableCodes(curCharOffset, h.unprintBytes, unprintable,
                                  haveExtra ? &extra : nullptr);
        }
        if (h.crazyFlag != 0) crazy.push_back(h.crazyFlag);
    }

    out.push_back(END_TEXT);

    if (haveExtra) extra.trimTrailing(0, INTERNATIONAL_EXTRA_PLACEHOLDER);
    const bool hasExtraCodes = haveExtra && !extra.bytes.empty();
    const bool hasUnprintable = !unprintable.empty();
    const bool hasCrazy = !crazy.empty();

    if (hasExtraCodes || hasUnprintable || hasCrazy) {
        if (hasExtraCodes) {
            out.insert(out.end(), extra.bytes.begin(), extra.bytes.end());
        }
        if (hasCrazy || hasUnprintable) {
            out.push_back(END_TEXT);
            out.push_back(END_TEXT);
            if (hasCrazy) {
                writeCrazyCodes(crazy, out);
                if (hasUnprintable) out.push_back(CRAZY_CODES_UNPRINT_SUFFIX);
            }
            if (hasUnprintable) {
                out.push_back(END_TEXT);
                out.insert(out.end(), unprintable.begin(), unprintable.end());
            }
        }
    }

    if (!ascending) {
        const std::size_t marker = out.size();
        out.push_back(END_EXTRA_TEXT);
        for (std::size_t i = 0; i <= marker; ++i) {
            out[i] = static_cast<std::uint8_t>(~out[i]);
        }
        out.push_back(END_EXTRA_TEXT);
    } else {
        out.push_back(END_EXTRA_TEXT);
    }
    return out;
}

struct NibbleStream {
    std::vector<std::uint8_t> bytes;
    int nibbleLen = 0;
    bool nextIsHi() const { return (nibbleLen % 2) == 0; }
    void writeNibble(std::uint8_t value) {
        const std::uint8_t nibble = static_cast<std::uint8_t>(value & 0x0F);
        if (nextIsHi()) {
            bytes.push_back(static_cast<std::uint8_t>(nibble << 4));
        } else {
            bytes.back() = static_cast<std::uint8_t>(bytes.back() | nibble);
        }
        ++nibbleLen;
    }
    void fillNibbles(int count, std::uint8_t value) {
        for (int i = 0; i < count; ++i) writeNibble(value);
    }
};

std::vector<std::uint8_t> encodeGeneral97(const std::u16string& str,
                                         bool ascending) {
    const CollationData& data = general97Data();
    std::vector<std::uint8_t> out;
    out.reserve(str.size() + 8);
    NibbleStream extra;
    bool haveExtra = false;
    int sigCharCount = 0;

    for (char16_t ch : str) {
        const Handler& h = getHandler(data, CollationKind::General97, ch);
        if (!h.inlineBytes.empty()) {
            out.insert(out.end(), h.inlineBytes.begin(), h.inlineBytes.end());
        }
        if (h.type == HandlerType::Simple) continue;
        if (h.type == HandlerType::Significant) {
            ++sigCharCount;
            continue;
        }
        if (!h.extraBytes.empty()) {
            if (!haveExtra) {
                haveExtra = true;
                extra.writeNibble(0x00); // EXT_CODES_BOUNDS_NIBBLE
            }
            extra.fillNibbles(sigCharCount, INTERNATIONAL_EXTRA_PLACEHOLDER);
            sigCharCount = 0;
            extra.writeNibble(h.extraBytes[0]);
        }
    }

    if (haveExtra) {
        extra.writeNibble(0x00);
        out.insert(out.end(), extra.bytes.begin(), extra.bytes.end());
    } else {
        out.push_back(END_EXTRA_TEXT);
    }

    if (!ascending) {
        for (std::uint8_t& byte : out) byte = static_cast<std::uint8_t>(~byte);
    }
    return out;
}

} // namespace

Result<CollationKind> collation_kind(std::uint16_t sort_order,
                                     std::int8_t version) {
    // Jackcess readSortOrder(): a zero value means "pre-sort-order-field" and
    // falls back to the format default, which is General Legacy for Jet4.
    if (sort_order == 0) return CollationKind::GeneralLegacy;
    if (sort_order == GENERAL_SORT_ORDER) {
        if (version == 0) return CollationKind::GeneralLegacy;
        if (version == 1) return CollationKind::General;
        if (version == -1) return CollationKind::General97;
    }
    return Status(ErrorCode::UnsupportedSortOrder,
                  "unsupported collating sort order " +
                      std::to_string(sort_order) + " v" +
                      std::to_string(static_cast<int>(version)) +
                      " for text index");
}

const char* collation_name(CollationKind kind) {
    switch (kind) {
        case CollationKind::GeneralLegacy: return "General Legacy (1033,0)";
        case CollationKind::General: return "General (1033,1)";
        case CollationKind::General97: return "General 97 (1033,-1)";
    }
    return "unknown";
}

Result<std::vector<std::uint8_t>> encode_text_key(const std::string& utf8,
                                                  bool ascending,
                                                  CollationKind kind) {
    bool ok = false;
    const std::u16string str = indexCharSequence(utf8, ok);
    if (!ok) {
        return Status(ErrorCode::TextNotRepresentable,
                      "text value is not valid UTF-8");
    }
    try {
        if (kind == CollationKind::General97) {
            return encodeGeneral97(str, ascending);
        }
        return encodeLegacyOrGeneral(str, ascending, kind);
    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError,
                      std::string("collation table error: ") + e.what());
    }
}

} // namespace jet4

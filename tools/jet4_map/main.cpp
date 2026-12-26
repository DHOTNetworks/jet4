// jet4_map — mapping-driven ERP (SQLite) <-> Bahi-Khata (Jet 4) bridge.
//
// The table/column contract comes from schema_mapping.json.  Each mapping
// entry names a Jet table in "source" and one or more ERP tables in "target".
// Entries normally describe the import direction (Jet -> ERP); the few
// entries that carry "position"/"jet_type" describe the export direction
// (ERP -> Jet).  This tool resolves orientation per column by looking at the
// live schemas, so both styles are accepted.
//
// Subcommands:
//   inspect  show the resolved export contract and any gaps
//   export   build a new Bahi-Khata Data.xxx from SQLite using a blank seed
//   insert   transactionally merge SQLite rows into a copy of an existing file
//   verify   compare exported table row counts/hashes with the ERP source and
//            (optionally) with a reference Jet file
//
// Safety model: every write happens inside Database::begin()/commit().  The
// Jet4 commit validates the complete image (Validator::Check::Full) before it
// writes "<path>.tmp" and renames it over the destination.  The original file
// passed to `insert --target` is never opened for writing.

#include "jet4/database.h"
#include "jet4/file.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/schema.h"
#include "jet4/types.h"
#include "jet4/datetime.h"
#include "jet4/validator.h"
#include "mini_json.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// small utilities
// ---------------------------------------------------------------------------

static std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string trim(std::string s) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

static std::vector<std::string> split(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == delim) { out.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    out.push_back(cur);
    return out;
}

static bool starts_with(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

static std::string fmt_double(double v) {
    if (!std::isfinite(v)) return "0";
    std::ostringstream os;
    os << std::setprecision(17) << v;
    return os.str();
}

static double round2_half_away(double v) {
    if (!std::isfinite(v)) return 0.0;  // corrupt/huge ERP values must not UB below
    if (v >= 0) return std::floor(v * 100.0 + 0.5) / 100.0;
    return std::ceil(v * 100.0 - 0.5) / 100.0;
}

static bool parse_double(const std::string& raw, double& out) {
    std::string s = trim(raw);
    if (s.empty()) return false;
    // Tolerate Indian digit grouping and a trailing percent sign.
    std::string clean;
    clean.reserve(s.size());
    for (char c : s) {
        if (c == ',') continue;
        if (c == '%') break;
        clean.push_back(c);
    }
    char* end = nullptr;
    out = std::strtod(clean.c_str(), &end);
    return end && *end == '\0' && std::isfinite(out);
}

static bool parse_int64(const std::string& raw, std::int64_t& out) {
    double d = 0;
    if (!parse_double(raw, d)) return false;
    if (d > static_cast<double>(std::numeric_limits<std::int64_t>::max()))
        d = static_cast<double>(std::numeric_limits<std::int64_t>::max());
    if (d < static_cast<double>(std::numeric_limits<std::int64_t>::min()))
        d = static_cast<double>(std::numeric_limits<std::int64_t>::min());
    out = static_cast<std::int64_t>(std::llround(d));
    return true;
}

// Days since 1899-12-30 (OLE automation date), proleptic Gregorian.
static std::int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

static bool parse_iso_date(const std::string& raw, double& ole) {
    std::string s = trim(raw);
    if (s.empty()) return false;
    // Already numeric OLE value?
    double numeric = 0;
    bool only_number = true;
    for (char c : s)
        if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '+')) {
            only_number = false;
            break;
        }
    if (only_number && parse_double(s, numeric) && numeric < 200000.0 && numeric > -200000.0) {
        ole = numeric;
        return true;
    }
    // Split date and optional time.
    std::string date_part = s;
    std::string time_part;
    auto space = s.find_first_of(" T");
    if (space != std::string::npos) {
        date_part = s.substr(0, space);
        time_part = trim(s.substr(space + 1));
    }
    int y = 0, mo = 0, d = 0;
    bool iso = false;
    if (std::sscanf(date_part.c_str(), "%d-%d-%d", &y, &mo, &d) == 3) iso = true;
    else if (std::sscanf(date_part.c_str(), "%d/%d/%d", &y, &mo, &d) == 3) iso = false;
    else return false;
    if (!iso) std::swap(d, y); // DD/MM/YYYY
    int hh = 0, mm = 0, ss = 0;
    if (!time_part.empty()) {
        if (std::sscanf(time_part.c_str(), "%d:%d:%d", &hh, &mm, &ss) < 2) return false;
    }
    std::int64_t days = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) -
                        days_from_civil(1899, 12, 30);
    ole = static_cast<double>(days) +
          (static_cast<double>(hh) * 3600.0 + mm * 60.0 + ss) / 86400.0;
    return true;
}

// Extract the legacy voucher number: text between the first '-' after the
// series prefix and the next non-digit.  "2425/ChPt-1824" -> 1824,
// "2324/Sale-1/20231101" -> 1, "Manu-1" -> 1.
static int extract_voucher_number(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty()) return 0;
    std::size_t dash = s.find('-');
    std::size_t start = std::string::npos;
    if (dash != std::string::npos) start = dash + 1;
    else {
        // No '-' — use the last run of digits.
        for (std::size_t i = 0; i < s.size(); ++i)
            if (std::isdigit(static_cast<unsigned char>(s[i]))) start = i;
        while (start != std::string::npos && start > 0 &&
               std::isdigit(static_cast<unsigned char>(s[start - 1]))) --start;
    }
    if (start == std::string::npos || start >= s.size()) return 0;
    std::size_t end = start;
    while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) ++end;
    if (end == start) return 0;
    std::int64_t v = 0;
    parse_int64(s.substr(start, end - start), v);
    return static_cast<int>(std::clamp<std::int64_t>(v, 0, std::numeric_limits<std::int32_t>::max()));
}

static std::string normalize_trans_type(const std::string& raw) {
    std::string t = trim(raw);
    std::string lt = lower(t);
    if (lt == "slrn") return "SlRn";
    if (lt == "prrn") return "PrRn";
    if (lt == "contra" || lt == "tds") return "Jrnl";
    if (t.size() > 5) t.resize(5);
    return t;
}

// FNV-1a 64 for table/column digests.
static std::uint64_t fnv1a(const std::string& s, std::uint64_t h = 1469598103934665603ull) {
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

static std::string hex64(std::uint64_t v) {
    std::ostringstream os;
    os << std::hex << std::setw(16) << std::setfill('0') << v;
    return os.str();
}

// ---------------------------------------------------------------------------
// SQLite reader
// ---------------------------------------------------------------------------

struct Cell {
    enum class Type { Null, Int, Real, Text } type = Type::Null;
    std::int64_t i = 0;
    double d = 0;
    std::string s;

    bool is_null() const { return type == Type::Null; }
    std::string as_text() const {
        if (type == Type::Text) return s;
        if (type == Type::Int) return std::to_string(i);
        if (type == Type::Real) return fmt_double(d);
        return {};
    }
    double as_double() const {
        if (type == Type::Real) return d;
        if (type == Type::Int) return static_cast<double>(i);
        if (type == Type::Text) { double v = 0; return parse_double(s, v) ? v : 0.0; }
        return 0.0;
    }
    std::int64_t as_int() const {
        if (type == Type::Int) return i;
        if (type == Type::Real) return static_cast<std::int64_t>(std::llround(d));
        if (type == Type::Text) { std::int64_t v = 0; return parse_int64(s, v) ? v : 0; }
        return 0;
    }
};

// One query result: column names shared once, rows as flat cell vectors.
// (Previously each row was an unordered_map: ~600MB peak on corpus
// exports.  Views below keep the find_cell() call-site shape unchanged.)
struct RowSet {
    std::vector<std::string> names;
    std::unordered_map<std::string, int> index;
    std::vector<std::vector<Cell>> rows;
    bool empty() const { return rows.empty(); }
    std::size_t size() const { return rows.size(); }
};

struct CellMap {
    const RowSet* set = nullptr;
    const std::vector<Cell>* cells = nullptr;
};

static CellMap row_at(const RowSet& rs, std::size_t i) {
    return CellMap{&rs, &rs.rows[i]};
}

class SqliteDb {
public:
    SqliteDb() = default;
    ~SqliteDb() { if (db_) sqlite3_close(db_); }
    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;

    bool open(const std::string& path, std::string& err) {
        // Fail loud on a missing file instead of lazily producing an empty
        // schema (open is lazy; first prepare would be the error otherwise).
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            err = "cannot open sqlite database (missing): " + path;
            return false;
        }
        // READWRITE (without CREATE), never written by this tool: a plain
        // READONLY open of a WAL-mode database can see an empty schema
        // because the WAL index cannot be recovered read-only (verified:
        // every table reported absent).  Read-write lets SQLite recover
        // the WAL; the exporter only ever SELECTs.
        int rc = sqlite3_open_v2(path.c_str(), &db_,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr);
        if (rc != SQLITE_OK) {
            err = db_ ? sqlite3_errmsg(db_) : "cannot open sqlite database";
            return false;
        }
        return true;
    }

    bool table_exists(const std::string& table) {
        sqlite3_stmt* st = nullptr;
        std::string sql = "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1";
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_text(st, 1, table.c_str(), -1, SQLITE_TRANSIENT);
        bool found = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        return found;
    }

    std::vector<std::string> columns(const std::string& table) {
        std::vector<std::string> out;
        std::string sql = "PRAGMA table_info(\"" + table + "\")";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return out;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(st, 1);
            if (name) out.emplace_back(reinterpret_cast<const char*>(name));
        }
        sqlite3_finalize(st);
        return out;
    }

    bool query(const std::string& sql, RowSet& out, std::string& err) {
        out = RowSet{};
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
            err = sqlite3_errmsg(db_);
            return false;
        }
        const int n = sqlite3_column_count(st);
        out.names.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            out.names.emplace_back(sqlite3_column_name(st, i));
            out.index.emplace(out.names.back(), i);
        }
        while (true) {
            const int rc = sqlite3_step(st);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) {
                err = sqlite3_errmsg(db_);
                sqlite3_finalize(st);
                return false;
            }
            std::vector<Cell> row;
            row.reserve(static_cast<std::size_t>(n));
            for (int i = 0; i < n; ++i) {
                Cell c;
                switch (sqlite3_column_type(st, i)) {
                    case SQLITE_INTEGER: c.type = Cell::Type::Int; c.i = sqlite3_column_int64(st, i); break;
                    case SQLITE_FLOAT: c.type = Cell::Type::Real; c.d = sqlite3_column_double(st, i); break;
                    case SQLITE_TEXT: {
                        const unsigned char* p = sqlite3_column_text(st, i);
                        const int len = sqlite3_column_bytes(st, i);
                        c.type = Cell::Type::Text;
                        if (p && len > 0) c.s.assign(reinterpret_cast<const char*>(p), static_cast<std::size_t>(len));
                        break;
                    }
                    default: c.type = Cell::Type::Null; break;
                }
                row.push_back(std::move(c));
            }
            out.rows.push_back(std::move(row));
        }
        sqlite3_finalize(st);
        return true;
    }

    RowSet rows(const std::string& table, std::string& err) {
        RowSet out;
        query("SELECT * FROM \"" + table + "\"", out, err);
        return out;
    }

    // Column-subset load with SELECT * fallback (older/minimal schemas
    // missing a listed column degrade to a full load, never to failure).
    RowSet rows_cols(const std::string& table, const std::string& cols, std::string& err) {
        RowSet out;
        if (query("SELECT " + cols + " FROM \"" + table + "\"", out, err))
            return out;
        err.clear();
        return rows(table, err);
    }

private:
    sqlite3* db_ = nullptr;
};

static const Cell* find_cell(const CellMap& m, const std::string& name) {
    if (m.set == nullptr || m.cells == nullptr) return nullptr;
    const auto it = m.set->index.find(name);
    if (it == m.set->index.end() ||
        it->second < 0 || static_cast<std::size_t>(it->second) >= m.cells->size())
        return nullptr;
    return &(*m.cells)[static_cast<std::size_t>(it->second)];
}

// ---------------------------------------------------------------------------
// schema_mapping.json model
// ---------------------------------------------------------------------------

struct MapColumn {
    std::string source;
    std::string target;
    std::string transform;
    bool logical = false;
    int position = -1;
    bool has_default = false;
    std::string default_value;
};

struct MapEntry {
    std::string source;   // Jet table (or a view name such as "Busy:Tran1")
    std::string target;   // ERP table(s), '+' separated
    std::string direction;
    std::string provider;
    std::vector<MapColumn> columns;
};

static bool load_mapping(const std::string& path, std::vector<MapEntry>& out,
                         std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { err = "cannot open " + path; return false; }
    std::ostringstream buf;
    buf << in.rdbuf();
    minijson::Value root;
    if (!minijson::parse(buf.str(), root, err)) return false;
    const minijson::Value* tables = root.find("tables");
    if (!tables || !tables->is_array()) { err = "schema_mapping: missing tables[]"; return false; }
    for (const auto& tv : tables->array) {
        if (!tv.is_object()) continue;
        MapEntry e;
        e.source = minijson::get_string(tv, "source");
        e.target = minijson::get_string(tv, "target");
        e.direction = minijson::get_string(tv, "direction");
        e.provider = minijson::get_string(tv, "provider");
        const minijson::Value* cols = tv.find("columns");
        if (cols && cols->is_array()) {
            for (const auto& cv : cols->array) {
                if (!cv.is_object()) continue;
                MapColumn c;
                c.source = minijson::get_string(cv, "source");
                c.target = minijson::get_string(cv, "target");
                c.transform = minijson::get_string(cv, "transform");
                c.logical = minijson::get_bool(cv, "logical", false);
                if (const minijson::Value* def = cv.find("default");
                    def && def->type == minijson::Value::Type::String) {
                    c.has_default = true;
                    c.default_value = def->string;
                }
                if (const minijson::Value* pos = cv.find("position");
                    pos && pos->type == minijson::Value::Type::Number)
                    c.position = static_cast<int>(pos->number);
                e.columns.push_back(std::move(c));
            }
        }
        out.push_back(std::move(e));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Jet table helpers
// ---------------------------------------------------------------------------

static bool jet_type_is_text(std::uint16_t t) { return t == 0x0A || t == 0x0C; }
static bool jet_type_is_date(std::uint16_t t) { return t == 0x08 || t == 0x14; }
static bool jet_type_is_int(std::uint16_t t) {
    return t == 0x01 || t == 0x02 || t == 0x03 || t == 0x04 || t == 0x13;
}
static bool jet_type_is_money(std::uint16_t t) { return t == 0x05; }
static bool jet_type_is_numeric(std::uint16_t t) { return t == 0x10; }
static bool jet_type_is_float(std::uint16_t t) { return t == 0x06 || t == 0x07; }
static bool jet_type_is_number(std::uint16_t t) {
    return jet_type_is_int(t) || jet_type_is_money(t) ||
           jet_type_is_numeric(t) || jet_type_is_float(t);
}

static int jet_column_index(const jet4::TableDef& td, const std::string& name) {
    for (std::size_t i = 0; i < td.columns.size(); ++i)
        if (td.columns[i].name == name) return static_cast<int>(i);
    // case-insensitive fallback
    for (std::size_t i = 0; i < td.columns.size(); ++i)
        if (lower(td.columns[i].name) == lower(name)) return static_cast<int>(i);
    return -1;
}

// Default row for insert, indexed by column_number (the engine's
// convention; position != column_number on tables such as CompanyInfo).
// Numeric/bool columns default to zero.  Text stays null unless the column
// carries the Access Required property, in which case it defaults to the
// empty string (Access column-default semantics); application-specific
// meanings for such columns belong in the caller's mapping, not here.
// Dates, binary, OLE and GUID stay null.
static std::vector<jet4::Value> default_values(const jet4::Table& table) {
    const jet4::TableDef& td = table.def;
    std::size_t n = td.columns.size();
    for (const auto& col : td.columns)
        n = std::max(n, static_cast<std::size_t>(col.column_number) + 1);
    std::vector<jet4::Value> vals(n, jet4::Value{std::monostate{}});
    for (const auto& col : td.columns) {
        const auto t = col.type;
        jet4::Value& slot = vals[static_cast<std::size_t>(col.column_number)];
        if (t == 0x01) slot = false;
        else if (jet_type_is_int(t)) slot = static_cast<std::int32_t>(0);
        else if (jet_type_is_money(t)) slot = jet4::Money{0};
        else if (jet_type_is_numeric(t)) {
            jet4::Numeric num;
            num.scale = col.scale();
            slot = num;
        } else if (jet_type_is_float(t)) slot = 0.0;
        else if (jet_type_is_text(t) && table.has_properties) {
            const jet4::PropertyMap* props = table.properties.column(col.name);
            if (props != nullptr && props->boolean("Required", false))
                slot = std::string{};
        }
    }
    return vals;
}

static void set_value(std::vector<jet4::Value>& vals, const jet4::TableDef& td,
                      const std::string& name, jet4::Value v) {
    int pos = jet_column_index(td, name);
    if (pos < 0) return;
    const std::size_t num = td.columns[static_cast<std::size_t>(pos)].column_number;
    if (num >= vals.size()) vals.resize(num + 1, jet4::Value{std::monostate{}});
    vals[num] = std::move(v);
}

static jet4::Numeric make_numeric(unsigned __int128 magnitude, bool negative,
                                   std::int8_t scale) {
    jet4::Numeric n;
    n.negative = negative && magnitude != 0;
    n.scale = scale;
    for (int i = 15; i >= 0; --i) {
        n.magnitude[static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>(magnitude & 0xFFu);
        magnitude >>= 8;
    }
    return n;
}

static jet4::Numeric numeric_from_double(double v, std::int8_t scale) {
    if (!std::isfinite(v)) v = 0.0;
    long double scaled = static_cast<long double>(v);
    for (int i = 0; i < scale; ++i) scaled *= 10.0L;
    long double rounded = std::round(scaled);
    bool negative = rounded < 0.0L;
    if (negative) rounded = -rounded;
    long double limit = 340282366920938463463374607431768211455.0L; // 2^128-1
    if (rounded > limit) rounded = limit;
    unsigned __int128 magnitude = static_cast<unsigned __int128>(rounded);
    return make_numeric(magnitude, negative, scale);
}

static jet4::Value make_int_value(std::uint16_t type, std::int64_t v) {
    switch (type) {
        case 0x01: return v != 0;
        case 0x02: return static_cast<std::uint8_t>(std::clamp<std::int64_t>(v, 0, 255));
        case 0x03: return static_cast<std::int16_t>(std::clamp<std::int64_t>(v, -32768, 32767));
        case 0x04: return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, INT32_MIN, INT32_MAX));
        case 0x13: return static_cast<std::int64_t>(v);
        case 0x05: return jet4::Money{v * 10000};
        case 0x10: {
            bool negative = v < 0;
            unsigned long long magnitude = negative
                ? static_cast<unsigned long long>(-(v + 1)) + 1
                : static_cast<unsigned long long>(v);
            return make_numeric(magnitude, negative, 0);
        }
        case 0x06:
        case 0x07: return static_cast<double>(v);
        default: return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, INT32_MIN, INT32_MAX));
    }
}

static std::string truncate_utf8(const std::string& s, std::size_t max_chars) {
    std::size_t chars = 0;
    std::size_t i = 0;
    while (i < s.size() && chars < max_chars) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t len = 1;
        if ((c & 0x80) == 0) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) break;
        i += len;
        ++chars;
    }
    return s.substr(0, i);
}

static jet4::Value to_jet_value(const Cell& c, const jet4::ColumnDef& col,
                                const std::string& transform, bool preserve_null) {
    const std::uint16_t t = col.type;
    if (c.is_null()) {
        if (preserve_null || jet_type_is_date(t)) return jet4::Value{std::monostate{}};
        if (jet_type_is_text(t)) return std::string{};
        if (jet_type_is_int(t)) return make_int_value(t, 0);
        if (jet_type_is_money(t)) return jet4::Money{0};
        if (jet_type_is_numeric(t)) {
            jet4::Numeric n;
            n.scale = col.scale();
            return n;
        }
        if (jet_type_is_float(t)) return 0.0;
        return jet4::Value{std::monostate{}};
    }
    if (jet_type_is_date(t)) {
        double ole = 0;
        bool have_ole = false;
        if (c.type == Cell::Type::Text) have_ole = parse_iso_date(c.s, ole);
        else if (c.type == Cell::Type::Int) { ole = static_cast<double>(c.i); have_ole = true; }
        else if (c.type == Cell::Type::Real) { ole = c.d; have_ole = true; }
        if (!have_ole) return jet4::Value{std::monostate{}};
        if (t == 0x14) {
            jet4::ExtDateTime ext;
            if (!jet4::ole_to_ext_datetime(ole, ext)) return jet4::Value{std::monostate{}};
            return ext;
        }
        return jet4::DateTime{ole};
    }
    if (jet_type_is_text(t)) {
        std::string s = c.as_text();
        if (transform == "trim") s = trim(s);
        std::size_t max_chars = col.size ? static_cast<std::size_t>(col.size / 2) : s.size();
        if (max_chars > 0 && s.size() > max_chars) s = truncate_utf8(s, max_chars);
        return s;
    }
    if (jet_type_is_int(t)) {
        std::int64_t v = 0;
        if (c.type == Cell::Type::Text) {
            if (!parse_int64(c.s, v)) v = 0;
        } else {
            v = c.as_int();
        }
        if (transform == "round2_half_away") v = static_cast<std::int64_t>(std::llround(round2_half_away(static_cast<double>(v))));
        return make_int_value(t, v);
    }
    if (jet_type_is_money(t)) {
        double v = c.as_double();
        if (!std::isfinite(v)) v = 0.0;
        const double scaled = v * 10000.0;
        const double clamped = std::clamp(scaled,
            static_cast<double>(std::numeric_limits<std::int64_t>::min()),
            static_cast<double>(std::numeric_limits<std::int64_t>::max()));
        return jet4::Money{static_cast<std::int64_t>(std::llround(clamped))};
    }
    if (jet_type_is_numeric(t)) {
        double v = c.as_double();
        if (transform == "round2_half_away") v = round2_half_away(v);
        return numeric_from_double(v, col.scale());
    }
    if (jet_type_is_float(t)) {
        double v = c.as_double();
        if (transform == "round2_half_away" || transform == "double") v = round2_half_away(v);
        if (t == 0x06) return static_cast<float>(v);
        return v;
    }
    return jet4::Value{std::monostate{}};
}

static std::string value_repr(const jet4::Value& v) {
    if (std::holds_alternative<std::monostate>(v)) return "<null>";
    if (auto p = std::get_if<bool>(&v)) return *p ? "1" : "0";
    if (auto p = std::get_if<std::uint8_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<std::int16_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<std::int32_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<std::int64_t>(&v)) return std::to_string(*p);
    if (auto p = std::get_if<jet4::Money>(&v)) return jet4::money_decimal(*p);
    if (auto p = std::get_if<jet4::Numeric>(&v)) return jet4::numeric_decimal(*p);
    if (auto p = std::get_if<float>(&v)) return fmt_double(*p);
    if (auto p = std::get_if<double>(&v)) return fmt_double(*p);
    if (auto p = std::get_if<std::string>(&v)) return *p;
    if (auto p = std::get_if<jet4::DateTime>(&v)) return "ole:" + fmt_double(p->ole);
    if (auto p = std::get_if<jet4::ExtDateTime>(&v))
        return jet4::format_ext_datetime(*p);
    return "<other>";
}

static std::uint64_t table_digest(const jet4::Table& t, const std::set<std::string>& only_columns) {
    auto rows = t.scan_rows();
    if (!rows.ok()) return 0;
    std::vector<std::string> reps;
    reps.reserve(rows.value().size());
    for (const auto& r : rows.value()) {
        std::string line;
        for (const auto& col : t.def.columns) {
            if (!only_columns.empty() && !only_columns.count(col.name)) continue;
            if (static_cast<std::size_t>(col.column_number) >= r.values.size()) continue;
            line += col.name;
            line += '=';
            line += value_repr(r.values[static_cast<std::size_t>(col.column_number)]);
            line += '\x1f';
        }
        reps.push_back(std::move(line));
    }
    std::sort(reps.begin(), reps.end());
    std::uint64_t h = 1469598103934665603ull;
    for (const auto& s : reps) {
        h = fnv1a(s, h);
        h = fnv1a("\n", h);
    }
    return h;
}

// Multiset of rendered values for one column.  Used by `verify --verbose` to
// show exactly which columns differ from the reference instead of just a
// whole-table digest mismatch.
static std::map<std::string, std::size_t> column_multiset(
        const jet4::Table& t, const std::string& column) {
    std::map<std::string, std::size_t> out;
    int idx = -1;
    for (const auto& col : t.def.columns)
        if (col.name == column) { idx = static_cast<int>(col.column_number); break; }
    if (idx < 0) return out;
    auto rows = t.scan_rows();
    if (!rows.ok()) return out;
    for (const auto& r : rows.value()) {
        if (static_cast<std::size_t>(idx) >= r.values.size()) continue;
        ++out[value_repr(r.values[static_cast<std::size_t>(idx)])];
    }
    return out;
}

static void report_column_diffs(const jet4::Table& jt, const jet4::Table& rt,
                                const std::vector<std::string>& columns) {
    for (const auto& name : columns) {
        auto a = column_multiset(jt, name);
        auto b = column_multiset(rt, name);
        if (a == b) continue;
        // Count positive/negative deltas.
        std::size_t only_jet = 0, only_ref = 0;
        std::vector<std::string> samples;
        std::set<std::string> keys;
        for (const auto& kv : a) keys.insert(kv.first);
        for (const auto& kv : b) keys.insert(kv.first);
        for (const auto& k : keys) {
            std::size_t ca = a.count(k) ? a.at(k) : 0;
            std::size_t cb = b.count(k) ? b.at(k) : 0;
            if (ca > cb) {
                only_jet += ca - cb;
                if (samples.size() < 6) samples.push_back("only export: " + k + " x" + std::to_string(ca - cb));
            } else if (cb > ca) {
                only_ref += cb - ca;
                if (samples.size() < 6) samples.push_back("only reference: " + k + " x" + std::to_string(cb - ca));
            }
        }
        std::cout << "    column " << name << ": +" << only_jet << " export / +"
                  << only_ref << " reference\n";
        for (const auto& s : samples) std::cout << "      " << s << "\n";
    }
}

// ---------------------------------------------------------------------------
// export contract resolution
// ---------------------------------------------------------------------------

struct PlanColumn {
    int jet_index = -1;   // position in TableDef::columns
    int jet_number = -1;  // column_number (engine value vector index)
    std::string jet_name;
    std::string erp_name;
    std::string transform;
    int score = 0;
    bool is_const = false;
    std::string const_value;
    bool has_default = false;
    std::string default_value;
};

struct TablePlan {
    std::string jet_table;
    std::string erp_table;
    std::vector<PlanColumn> columns;
    std::vector<std::string> skipped;   // "Jet->ERP: reason"
};

static const std::set<std::string>& special_tables() {
    static const std::set<std::string> s = {
        "Transactions",
        "MillingVouchers",
        "TDSDeductions",
    };
    return s;
}

static const std::map<std::string, std::string>& erp_aliases() {
    static const std::map<std::string, std::string> m = {
        {"party_state", "state"},
        {"bill_time", "dispatch_time"},
        {"distance", "distance_km"},
    };
    return m;
}

static std::string resolve_alt(const std::string& expr, const std::vector<std::string>& available,
                               bool case_insensitive = false) {
    for (auto part : split(expr, '|')) {
        part = trim(part);
        if (part.empty() || starts_with(part, "derived:") || starts_with(part, "const:")) continue;
        if (case_insensitive) {
            for (const auto& a : available)
                if (lower(a) == lower(part)) return a;
        } else {
            for (const auto& a : available)
                if (a == part) return a;
        }
    }
    return {};
}

static std::string resolve_erp_name(const std::string& expr, const std::vector<std::string>& cols) {
    std::string r = resolve_alt(expr, cols);
    if (!r.empty()) return r;
    for (auto part : split(expr, '|')) {
        part = trim(part);
        auto it = erp_aliases().find(part);
        if (it == erp_aliases().end()) continue;
        for (const auto& a : cols)
            if (a == it->second) return a;
    }
    return {};
}

static TablePlan resolve_direct_plan(const MapEntry& e, const jet4::TableDef& td,
                                     const std::vector<std::string>& erp_cols,
                                     const std::string& erp_table) {
    TablePlan plan;
    plan.jet_table = e.source;
    plan.erp_table = erp_table;

    std::vector<std::string> jet_cols;
    jet_cols.reserve(td.columns.size());
    for (const auto& c : td.columns) jet_cols.push_back(c.name);

    std::map<int, PlanColumn> chosen;

    for (const auto& c : e.columns) {
        // const:<value> on either side is a JSON-declared constant for the
        // Jet column on the other side (generic mechanism; values live in
        // the mapping file, never in this tool).
        std::string const_value;
        std::string const_jet;
        if (starts_with(c.target, "const:")) {
            const_value = c.target.substr(6);
            const_jet = resolve_alt(c.source, jet_cols);
        } else if (starts_with(c.source, "const:")) {
            const_value = c.source.substr(6);
            const_jet = resolve_alt(c.target, jet_cols);
        }
        if (!const_jet.empty()) {
            if (const_value.size() >= 2 && const_value.front() == '\'' &&
                const_value.back() == '\'')
                const_value = const_value.substr(1, const_value.size() - 2);
            const int ji = jet_column_index(td, const_jet);
            if (ji >= 0) {
                PlanColumn pc;
                pc.jet_index = ji;
                pc.jet_number = static_cast<int>(td.columns[static_cast<std::size_t>(ji)].column_number);
                pc.jet_name = td.columns[static_cast<std::size_t>(ji)].name;
                pc.is_const = true;
                pc.const_value = const_value;
                auto it = chosen.find(ji);
                if (it == chosen.end()) chosen[ji] = std::move(pc);
            }
            continue;
        }
        if (starts_with(c.source, "derived:") || starts_with(c.source, "const:") ||
            starts_with(c.target, "derived:") || starts_with(c.target, "const:")) {
            plan.skipped.push_back(c.source + " -> " + c.target + " (derived/const)");
            continue;
        }
        if (c.transform == "fy_lookup") {
            plan.skipped.push_back(c.source + " -> " + c.target + " (FY lookup only)");
            continue;
        }

        std::string jet_name = resolve_alt(c.source, jet_cols);
        std::string erp_name;
        bool export_oriented = false;
        if (!jet_name.empty()) {
            erp_name = resolve_erp_name(c.target, erp_cols);
        }
        if (jet_name.empty() || erp_name.empty()) {
            std::string alt_jet = resolve_alt(c.target, jet_cols);
            std::string alt_erp = resolve_erp_name(c.source, erp_cols);
            if (!alt_jet.empty() && !alt_erp.empty()) {
                jet_name = alt_jet;
                erp_name = alt_erp;
                export_oriented = true;
            }
        }
        // STATE is a Bahi-Khata flag, not the party's state name: the Jet
        // application stores "STATE" for a home-state ledger and
        // "INTER-STATE" for everything else.  Derive it from the party's
        // state instead of copying the state text into the flag column.
        std::string forced_transform;
        if (c.source == "STATE" && c.target == "state_raw") {
            jet_name = "STATE";
            erp_name = resolve_erp_name("party_state|state", erp_cols);
            forced_transform = "state_flag";
        }
        if (jet_name.empty() || erp_name.empty()) {
            plan.skipped.push_back(c.source + " -> " + c.target + " (column absent)");
            continue;
        }
        (void)export_oriented;

        int ji = jet_column_index(td, jet_name);
        if (ji < 0) {
            plan.skipped.push_back(c.source + " -> " + c.target + " (jet column absent)");
            continue;
        }
        const auto& jc = td.columns[static_cast<std::size_t>(ji)];
        int score = 0;
        if (jet_type_is_text(jc.type)) {
            // A text column fed by an id lookup would need a name; prefer the
            // mapping that already carries the text.
            score = (c.transform == "id_lookup" || c.transform == "legacy_id_lookup") ? 4 : 0;
        } else if (jet_type_is_number(jc.type)) {
            // Numeric Jet column: prefer a numeric transform, then a bare
            // column, and only then a text/trim source.
            if (c.transform == "id_lookup" || c.transform == "legacy_id_lookup") score = 0;
            else if (c.transform == "int" || c.transform == "int32" || c.transform == "raw_int" ||
                     c.transform == "double" || c.transform == "raw_double" ||
                     c.transform == "round2_half_away") score = 1;
            else if (c.transform.empty()) score = 1;
            else score = 3;
            // When two mappings describe the same Jet code column, the
            // explicit *_id/*_code variant is the lossless one.
            std::string ln = lower(erp_name);
            if (ln == "id" || ln == "code" ||
                (ln.size() > 3 && ln.compare(ln.size() - 3, 3, "_id") == 0) ||
                (ln.size() > 5 && ln.compare(ln.size() - 5, 5, "_code") == 0))
                score -= 2;
        }
        PlanColumn pc;
        pc.jet_index = ji;
        pc.jet_number = static_cast<int>(jc.column_number);
        pc.jet_name = jc.name;
        pc.erp_name = erp_name;
        pc.transform = forced_transform.empty() ? c.transform : forced_transform;
        pc.score = score;
        pc.has_default = c.has_default;
        pc.default_value = c.default_value;
        auto it = chosen.find(ji);
        if (it == chosen.end() || score < it->second.score) chosen[ji] = std::move(pc);
    }
    for (auto& kv : chosen) plan.columns.push_back(std::move(kv.second));
    return plan;
}

// ---------------------------------------------------------------------------
// ERP -> Jet builders
// ---------------------------------------------------------------------------

struct BuildContext {
    SqliteDb& sqlite;
    std::unordered_map<int, std::int64_t> party_legacy_by_id;
    std::unordered_map<int, std::int64_t> item_legacy_by_id;
    // Most common party state; used to derive the Bahi-Khata STATE/INTER-STATE
    // flag for ledgers.
    std::string home_state;
    std::string error;
};

static bool load_lookups(BuildContext& ctx) {
    std::string err;
    auto parties = ctx.sqlite.rows("parties", err);
    if (!err.empty()) { ctx.error = err; return false; }
    std::map<std::string, std::size_t> state_counts;
    for (std::size_t ri_ = 0; ri_ < parties.rows.size(); ++ri_) { const CellMap r = row_at(parties, ri_);
        const Cell* id = find_cell(r, "id");
        const Cell* legacy = find_cell(r, "legacy_id");
        if (id && legacy && !id->is_null() && !legacy->is_null())
            ctx.party_legacy_by_id[static_cast<int>(id->as_int())] = legacy->as_int();
        const Cell* state = find_cell(r, "state");
        if (state && !state->is_null()) {
            std::string s = trim(state->as_text());
            if (!s.empty()) ++state_counts[s];
        }
    }
    for (const auto& kv : state_counts)
        if (ctx.home_state.empty() || kv.second > state_counts[ctx.home_state])
            ctx.home_state = kv.first;
    auto items = ctx.sqlite.rows("stock_items", err);
    if (!err.empty()) { ctx.error = err; return false; }
    for (std::size_t ri_ = 0; ri_ < items.rows.size(); ++ri_) { const CellMap r = row_at(items, ri_);
        const Cell* id = find_cell(r, "id");
        const Cell* legacy = find_cell(r, "legacy_code");
        if (id && legacy && !id->is_null() && !legacy->is_null())
            ctx.item_legacy_by_id[static_cast<int>(id->as_int())] = legacy->as_int();
    }
    return true;
}

static std::int64_t resolve_legacy_lookup(BuildContext& ctx, const std::string& erp_name,
                                          const Cell& value) {
    if (value.is_null()) return 0;
    std::int64_t id = value.as_int();
    if (erp_name == "item_id") {
        auto it = ctx.item_legacy_by_id.find(static_cast<int>(id));
        if (it != ctx.item_legacy_by_id.end()) return it->second;
        return id;
    }
    if (erp_name == "ledger_id" || erp_name.size() > 3 &&
        erp_name.compare(erp_name.size() - 3, 3, "_id") == 0) {
        auto it = ctx.party_legacy_by_id.find(static_cast<int>(id));
        if (it != ctx.party_legacy_by_id.end()) return it->second;
    }
    return id;
}

static std::string trim_number(double v, int decimals) {
    std::ostringstream os;
    os.setf(std::ios::fixed);
    os.precision(decimals);
    os << v;
    std::string s = os.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

// Bahi-Khata stores GST slabs as display text ("18%", "0.10%"), using
// "Exempt" for a zero rate rather than the numeric zero.
static std::string format_gst_slab(double v) {
    if (std::fabs(v) < 1e-9) return "Exempt";
    if (std::fabs(v - 0.1) < 1e-9) return "0.10%";
    return trim_number(v, 2) + "%";
}

static Cell cell_text_value(const std::string& s) {
    Cell c;
    c.type = Cell::Type::Text;
    c.s = s;
    return c;
}

static jet4::Value cell_to_jet(BuildContext& ctx, const Cell& c, const jet4::ColumnDef& jc,
                               const std::string& transform, const std::string& erp_name) {
    if (transform == "state_flag") {
        std::string state = c.is_null() ? std::string{} : trim(c.as_text());
        bool home = !ctx.home_state.empty() &&
                    lower(state) == lower(ctx.home_state);
        std::string flag = home ? "STATE" : "INTER-STATE";
        return jet_type_is_text(jc.type) ? jet4::Value{flag}
                                         : jet4::Value{std::monostate{}};
    }
    // GSTRateSlab is a human-readable slab, not a number.
    if (jc.name == "GSTRateSlab") {
        if (c.is_null()) return jet4::Value{std::monostate{}};
        if (c.type == Cell::Type::Text) return trim(c.as_text());
        return jet4::Value{format_gst_slab(c.as_double())};
    }
    // A null in the ERP column means "no value" in Jet too.  Filling it with
    // 0/"" turns absent data into real data and shows up as a false diff.
    if (c.is_null()) return jet4::Value{std::monostate{}};
    if (transform == "id_lookup" || transform == "legacy_id_lookup") {
        Cell resolved;
        resolved.type = Cell::Type::Int;
        resolved.i = resolve_legacy_lookup(ctx, erp_name, c);
        return to_jet_value(resolved, jc, transform, false);
    }
    bool preserve_null = (transform == "raw_double" || transform == "raw_int" ||
                          transform == "verbatim");
    return to_jet_value(c, jc, transform, preserve_null);
}

static bool insert_direct(BuildContext& ctx, jet4::Table& table, const TablePlan& plan,
                          std::size_t& inserted, std::size_t& failed) {
    std::string err;
    auto rows = ctx.sqlite.rows(plan.erp_table, err);
    if (!err.empty()) { ctx.error = err; return false; }
    const std::vector<jet4::Value> defaults = default_values(table);
    for (std::size_t ri_ = 0; ri_ < rows.rows.size(); ++ri_) { const CellMap row = row_at(rows, ri_);
        auto vals = default_values(table);
        for (const auto& pc : plan.columns) {
            if (pc.is_const) {
                const auto& jc0 = table.def.columns[static_cast<std::size_t>(pc.jet_index)];
                Cell cell;
                cell.type = Cell::Type::Text;
                cell.s = pc.const_value;
                vals[static_cast<std::size_t>(pc.jet_number)] = to_jet_value(cell, jc0, "", true);
                continue;
            }
            const Cell* c = find_cell(row, pc.erp_name);
            if (!c) continue;
            const auto& jc = table.def.columns[static_cast<std::size_t>(pc.jet_index)];
            if (pc.jet_name == "VoucherNumber") {
                vals[static_cast<std::size_t>(pc.jet_number)] =
                    make_int_value(jc.type, extract_voucher_number(c->as_text()));
            } else {
                vals[static_cast<std::size_t>(pc.jet_number)] =
                    cell_to_jet(ctx, *c, jc, pc.transform, pc.erp_name);
            }
            if (pc.has_default) {
                jet4::Value& slot = vals[static_cast<std::size_t>(pc.jet_number)];
                const auto* str = std::get_if<std::string>(&slot);
                if (std::holds_alternative<std::monostate>(slot) ||
                    (str != nullptr && str->empty()))
                    slot = to_jet_value(cell_text_value(pc.default_value), jc, "", true);
            }
        }
        // Access column defaults for anything still null (Required text
        // columns, numeric zeros): restore the property-aware defaults so
        // a NULL ERP cell cannot overwrite them (generic semantics).
        for (std::size_t i = 0; i < vals.size() && i < defaults.size(); ++i)
            if (std::holds_alternative<std::monostate>(vals[i]))
                vals[i] = defaults[i];
        auto r = table.insert(vals);
        if (!r.ok()) {
            if (failed < 5)
                std::cerr << "  insert failed " << plan.jet_table << ": " << r.status().message()
                          << " column=" << r.status().context().column
                          << " (row " << (inserted + failed + 1) << ")\n";
            ++failed;
        } else {
            ++inserted;
        }
    }
    return true;
}

static std::string voucher_key_full(const CellMap& r) {
    auto no = find_cell(r, "voucher_no");
    auto date = find_cell(r, "voucher_date");
    auto type = find_cell(r, "voucher_type");
    return (no ? no->as_text() : "") + '\x1f' + (date ? date->as_text() : "") + '\x1f' +
           (type ? type->as_text() : "");
}

static std::string voucher_key_no(const CellMap& r) {
    auto no = find_cell(r, "voucher_no");
    return no ? no->as_text() : "";
}

static bool build_transactions(BuildContext& ctx, jet4::Table& table,
                               std::size_t& inserted, std::size_t& failed) {
    std::string err;
    auto vouchers = ctx.sqlite.rows_cols("vouchers", "\"id\",\"voucher_no\",\"voucher_date\",\"voucher_type\",\"trans_type\",\"ledger_id\",\"due_days\",\"market_type\",\"tax_status\",\"place_of_supply\",\"challan_no\",\"farmer_name\"", err);
    if (!err.empty()) { ctx.error = err; return false; }
    std::unordered_map<std::string, CellMap> full;
    std::unordered_map<std::string, CellMap> by_no;
    full.reserve(vouchers.size() * 2);
    by_no.reserve(vouchers.size() * 2);
    for (std::size_t ri_ = 0; ri_ < vouchers.rows.size(); ++ri_) { const CellMap v = row_at(vouchers, ri_);
        full.emplace(voucher_key_full(v), v);
        by_no.emplace(voucher_key_no(v), v);
    }
    auto txns = ctx.sqlite.rows_cols("transactions", "\"id\",\"voucher_id\",\"voucher_no\",\"voucher_date\",\"voucher_type\",\"trans_type\",\"account_code\",\"ledger_id\",\"party_name\",\"dr_cr\",\"amount\",\"invoice_no\",\"narration\",\"row_no\",\"due_days\",\"sauda_date\",\"bank_date\",\"broker_name\",\"place_of_supply\",\"purchase_type\",\"entry_type\",\"tcs_rate\",\"tcs_amount\",\"taxable_amount\",\"tds_rate\",\"voucher_reconcile\"", err);
    if (!err.empty()) { ctx.error = err; return false; }

    int unmatched = 0;
    for (std::size_t ri_ = 0; ri_ < txns.rows.size(); ++ri_) { const CellMap t = row_at(txns, ri_);
        CellMap v;
        auto it = full.find(voucher_key_full(t));
        if (it != full.end()) v = it->second;
        else {
            auto it2 = by_no.find(voucher_key_no(t));
            if (it2 != by_no.end()) { v = it2->second; ++unmatched; }
        }
        auto vals = default_values(table);
        auto T = [&](const char* name) -> const Cell* { return find_cell(t, name); };
        auto V = [&](const char* name) -> const Cell* { return v.set ? find_cell(v, name) : nullptr; };
        auto text_or_null = [](const Cell* c) -> jet4::Value {
            if (!c || c->is_null()) return jet4::Value{std::monostate{}};
            std::string s = c->as_text();
            if (trim(s).empty()) return jet4::Value{std::monostate{}};
            return jet4::Value{s};
        };
        auto has_text = [](const Cell* c) {
            return c && !c->is_null() && !trim(c->as_text()).empty();
        };

        if (auto c = T("row_no")) set_value(vals, table.def, "RowNo", to_jet_value(*c, table.def.columns[jet_column_index(table.def, "RowNo")], "", false));
        if (auto c = T("voucher_no")) set_value(vals, table.def, "VoucherNumber", make_int_value(0x04, extract_voucher_number(c->as_text())));
        if (auto c = T("voucher_date")) set_value(vals, table.def, "VoucherDate", to_jet_value(*c, table.def.columns[jet_column_index(table.def, "VoucherDate")], "iso_date", false));
        std::string type;
        if (auto c = T("trans_type")) {
            type = normalize_trans_type(c->as_text());
            set_value(vals, table.def, "TransType", type);
            // Bahi-Khata's J-Form sale status follows the voucher type:
            // purchase-side entries are "Self Purchase", sale-side "Self Sale",
            // and every other transaction type leaves it empty.
            if (type == "Purc" || type == "PrRn")
                set_value(vals, table.def, "JFormSaleStatus", std::string{"Self Purchase"});
            else if (type == "Sale" || type == "SlRn")
                set_value(vals, table.def, "JFormSaleStatus", std::string{"Self Sale"});
            else
                set_value(vals, table.def, "JFormSaleStatus", jet4::Value{std::monostate{}});
        }
        // AccountCode is the legacy ledger code.  ERP rows written by
        // other migrators can carry the surrogate party id in
        // account_code, so prefer the ledger_id -> legacy_id resolution.
        if (auto c = T("ledger_id"); c && !c->is_null())
            set_value(vals, table.def, "AccountCode",
                      make_int_value(0x03, resolve_legacy_lookup(ctx, "ledger_id", *c)));
        else if (auto c = T("account_code"))
            set_value(vals, table.def, "AccountCode", make_int_value(0x03, c->as_int()));
        if (auto c = T("dr_cr")) set_value(vals, table.def, "DrCr", c->as_text());
        if (auto c = T("amount")) set_value(vals, table.def, "Amount", c->as_double());
        if (auto c = T("invoice_no")) set_value(vals, table.def, "InvoiceNo", text_or_null(c));
        // Only sale/purchase vouchers carry an I-Form tax status; all other
        // transaction types leave the field empty in Bahi-Khata.
        if ((type == "Purc" || type == "Sale" || type == "PrRn" || type == "SlRn")) {
            if (auto c = V("tax_status")) set_value(vals, table.def, "IFormTaxStatus", text_or_null(c));
        }
        // The market type lives on the voucher; the transaction copy is empty.
        if (auto c = V("market_type"); has_text(c))
            set_value(vals, table.def, "PurchaseType", text_or_null(c));
        else if (auto c2 = T("purchase_type"))
            set_value(vals, table.def, "PurchaseType", text_or_null(c2));
        // Sale and purchase vouchers are always on credit in this ledger.
        if (type == "Purc" || type == "Sale" || type == "PrRn" || type == "SlRn")
            set_value(vals, table.def, "CashCreditStatus", std::string{"Credit"});
        if (auto c = T("narration")) set_value(vals, table.def, "Narration", c->as_text());
        if (auto c = V("due_days")) set_value(vals, table.def, "DueDays", make_int_value(0x03, c->as_int()));
        if (auto c = V("farmer_name")) set_value(vals, table.def, "ZimidarName", text_or_null(c));
        if (auto c = T("sauda_date")) set_value(vals, table.def, "SaudaDate", text_or_null(c));
        if (auto c = T("bank_date")) set_value(vals, table.def, "BankDate", to_jet_value(*c, table.def.columns[jet_column_index(table.def, "BankDate")], "iso_date", false));
        if (auto c = T("broker_name")) set_value(vals, table.def, "BrokerName", c->as_text());
        if (auto c = T("place_of_supply"); has_text(c))
            set_value(vals, table.def, "PlaceOfSupply", text_or_null(c));
        else if (auto v2 = V("place_of_supply"))
            set_value(vals, table.def, "PlaceOfSupply", text_or_null(v2));
        if (auto c = T("tcs_rate")) set_value(vals, table.def, "TCSRate", c->as_double());
        if (auto c = T("tcs_amount")) set_value(vals, table.def, "TCSTaxable", c->as_double());
        if (auto c = V("challan_no")) set_value(vals, table.def, "ChallanVchNo", make_int_value(0x04, c->as_int()));
        if (auto c = T("taxable_amount")) set_value(vals, table.def, "Taxable194Q", c->as_double());
        if (auto c = T("tds_rate")) set_value(vals, table.def, "TDSRate194Q", c->as_double());
        if (auto c = T("entry_type")) set_value(vals, table.def, "EntryType", text_or_null(c));
        if (auto c = T("voucher_reconcile")) set_value(vals, table.def, "VoucherReconcile", make_int_value(0x04, c->as_int()));

        auto r = table.insert(vals);
        if (!r.ok()) {
            if (failed < 5)
                std::cerr << "  insert failed Transactions: " << r.status().message() << "\n";
            ++failed;
        } else ++inserted;
    }
    if (unmatched)
        std::cout << "  note: " << unmatched
                  << " transaction rows matched their voucher by number only\n";
    return true;
}

static bool build_milling(BuildContext& ctx, jet4::Table& table,
                          std::size_t& inserted, std::size_t& failed) {
    std::string err;
    auto batches = ctx.sqlite.rows("manufacturing_batches", err);
    if (!err.empty()) { ctx.error = err; return false; }
    std::unordered_map<std::int64_t, CellMap> by_id;
    by_id.reserve(batches.size() * 2);
    for (std::size_t ri_ = 0; ri_ < batches.rows.size(); ++ri_) { const CellMap b = row_at(batches, ri_);
        auto id = find_cell(b, "id");
        if (id) by_id[id->as_int()] = b;
    }
    auto items = ctx.sqlite.rows("manufacturing_voucher_items", err);
    if (!err.empty()) { ctx.error = err; return false; }
    for (std::size_t ri_ = 0; ri_ < items.rows.size(); ++ri_) { const CellMap it = row_at(items, ri_);
        CellMap b;
        if (auto bid = find_cell(it, "batch_id")) {
            auto f = by_id.find(bid->as_int());
            if (f != by_id.end()) b = f->second;
        }
        auto vals = default_values(table);
        auto I = [&](const char* name) -> const Cell* { return find_cell(it, name); };
        auto B = [&](const char* name) -> const Cell* { return b.set ? find_cell(b, name) : nullptr; };

        if (auto c = I("row_no")) set_value(vals, table.def, "RowNo", c->as_double());
        if (auto c = B("batch_date")) set_value(vals, table.def, "VoucherDate", to_jet_value(*c, table.def.columns[jet_column_index(table.def, "VoucherDate")], "iso_date", false));
        if (auto c = B("batch_no")) set_value(vals, table.def, "VoucherNumber", static_cast<double>(extract_voucher_number(c->as_text())));
        if (auto c = I("item_code")) set_value(vals, table.def, "ItemCode", c->as_double());
        if (auto c = I("drcr")) set_value(vals, table.def, "DrCr", c->as_text());
        if (auto c = I("percentage")) set_value(vals, table.def, "Percentage", c->as_double());
        if (auto c = I("weight_qtl")) set_value(vals, table.def, "Weight", c->as_double());
        if (auto c = I("bags")) set_value(vals, table.def, "Bags", c->as_double());
        if (auto c = I("amount")) set_value(vals, table.def, "Amount", c->as_double());
        if (auto c = I("narration")) set_value(vals, table.def, "Narrtn", c->as_text());

        auto r = table.insert(vals);
        if (!r.ok()) {
            if (failed < 5) std::cerr << "  insert failed MillingVouchers: " << r.status().message() << "\n";
            ++failed;
        } else ++inserted;
    }
    return true;
}

static bool build_tds(BuildContext& ctx, jet4::Table& table,
                      std::size_t& inserted, std::size_t& failed) {
    std::string err;
    auto rows = ctx.sqlite.rows("tds_vouchers", err);
    if (!err.empty()) { ctx.error = err; return false; }
    for (std::size_t ri_ = 0; ri_ < rows.rows.size(); ++ri_) { const CellMap r = row_at(rows, ri_);
        auto vals = default_values(table);
        auto C = [&](const char* name) -> const Cell* { return find_cell(r, name); };
        auto text = [&](const char* a, const char* b) -> std::string {
            auto ca = C(a);
            if (ca && !ca->is_null() && !ca->as_text().empty()) return ca->as_text();
            if (!b) return {};
            auto cb = C(b);
            return (cb && !cb->is_null()) ? cb->as_text() : std::string{};
        };
        auto num = [&](const char* a, const char* b) -> std::optional<double> {
            auto ca = C(a);
            if (ca && !ca->is_null()) return ca->as_double();
            if (!b) return std::nullopt;
            auto cb = C(b);
            if (cb && !cb->is_null()) return cb->as_double();
            return std::nullopt;
        };

        auto text_or_null = [&](const char* src) -> jet4::Value {
            auto c = C(src);
            if (!c || c->is_null()) return jet4::Value{std::monostate{}};
            std::string s = c->as_text();
            if (trim(s).empty()) return jet4::Value{std::monostate{}};
            return jet4::Value{s};
        };

        if (auto c = C("voucher_date")) set_value(vals, table.def, "VoucherDate", to_jet_value(*c, table.def.columns[jet_column_index(table.def, "VoucherDate")], "ole_date", false));
        if (auto c = C("voucher_no")) set_value(vals, table.def, "VoucherNumber", c->as_double());
        if (auto c = C("trans_type")) set_value(vals, table.def, "TransType", c->as_text());

        // AccountCode is the legacy ledger code, not the SQLite surrogate id.
        if (auto c = C("ledger_id")) {
            Cell resolved;
            resolved.type = Cell::Type::Int;
            resolved.i = resolve_legacy_lookup(ctx, "ledger_id", *c);
            set_value(vals, table.def, "AccountCode", static_cast<double>(resolved.i));
        }
        if (auto c = C("income_amount")) set_value(vals, table.def, "IncomeAmount", c->as_double());
        if (auto c = C("tax_amount_tds")) set_value(vals, table.def, "TDS", c->as_double());
        if (auto c = C("tax_amount_surcharge")) set_value(vals, table.def, "Surcharge", c->as_double());
        if (auto c = C("tax_amount_cess")) set_value(vals, table.def, "Education", c->as_double());
        set_value(vals, table.def, "IncomeType", text("legacy_income_type", "tds_type"));
        set_value(vals, table.def, "TDSRate", num("legacy_tds_rate", "rate_tds").value_or(0.0));
        if (auto v = num("legacy_rate_tds", nullptr)) set_value(vals, table.def, "RateTDS", *v);
        else set_value(vals, table.def, "RateTDS", jet4::Value{std::monostate{}});
        if (auto v = num("legacy_rate_surcharge", nullptr)) set_value(vals, table.def, "RateSurcharge", *v);
        else set_value(vals, table.def, "RateSurcharge", jet4::Value{std::monostate{}});
        if (auto v = num("legacy_rate_education", nullptr)) set_value(vals, table.def, "RateEducation", *v);
        else set_value(vals, table.def, "RateEducation", jet4::Value{std::monostate{}});
        if (auto v = num("legacy_post_in_books", nullptr)) set_value(vals, table.def, "PostInBooks", static_cast<std::int32_t>(*v));
        else set_value(vals, table.def, "PostInBooks", jet4::Value{std::monostate{}});
        if (auto c = C("challan_voucher_date")) {
            auto cn = C("challan_voucher_number");
            bool no_challan = !cn || cn->is_null() || cn->as_int() == 0;
            std::string ds = trim(c->as_text());
            if (no_challan && ds.rfind("2000-01-01", 0) == 0) {
                // The ERP migration writes 2000-01-01 as its "no challan"
                // sentinel; Bahi-Khata uses OLE day 2 (1900-01-01) instead.
                Cell sentinel;
                sentinel.type = Cell::Type::Text;
                sentinel.s = "1900-01-01";
                set_value(vals, table.def, "ChallanVoucherDate",
                          to_jet_value(sentinel,
                                       table.def.columns[jet_column_index(table.def, "ChallanVoucherDate")],
                                       "ole_date", false));
            } else {
                set_value(vals, table.def, "ChallanVoucherDate",
                          to_jet_value(*c,
                                       table.def.columns[jet_column_index(table.def, "ChallanVoucherDate")],
                                       "ole_date", false));
            }
        }
        if (auto c = C("challan_voucher_number")) set_value(vals, table.def, "ChallanVoucherNumber", static_cast<std::int32_t>(c->as_int()));
        if (C("non_deduction_reason")) {
            auto reason = C("non_deduction_reason");
            auto narr = C("narration");
            bool reason_present = reason && !reason->is_null() &&
                                  !trim(reason->as_text()).empty();
            bool narr_present = narr && !narr->is_null() &&
                                !trim(narr->as_text()).empty();
            if (reason_present)
                set_value(vals, table.def, "ReasonForNonDeduction", reason->as_text());
            else if (narr_present)
                set_value(vals, table.def, "ReasonForNonDeduction", std::string{});
            else
                set_value(vals, table.def, "ReasonForNonDeduction",
                          jet4::Value{std::monostate{}});
        }
        if (C("narration"))
            set_value(vals, table.def, "IncomeNarration", text_or_null("narration"));
        if (auto c = C("previous_amount")) set_value(vals, table.def, "PrevIncomeAmount", c->as_double());

        auto res = table.insert(vals);
        if (!res.ok()) {
            if (failed < 5) std::cerr << "  insert failed TDSDeductions: " << res.status().message() << "\n";
            ++failed;
        } else ++inserted;
    }
    return true;
}

// ---------------------------------------------------------------------------
// table clearing
// ---------------------------------------------------------------------------

static bool clear_table(jet4::Table& table, std::string& err) {
    auto st = table.clear();
    if (!st.ok()) { err = st.message(); return false; }
    return true;
}

// ---------------------------------------------------------------------------
// command line
// ---------------------------------------------------------------------------

struct Options {
    std::string mapping = "schema_mapping.json";
    std::string sqlite;
    std::string template_path;
    std::string target;
    std::string out;
    std::string reference;
    std::string tables;   // comma separated filter
    std::string fy;
    std::string file;     // dump input
    std::string report;   // dump scan-report output
    bool paged = false;
    std::size_t cache_pages = 256;
    bool replace = true;
    bool dry_run = false;
    bool json = false;
    bool strict = false;
    bool compat_legacy = false;
    bool import_replace = false;
    std::string level;    // check level name (default full)
    bool keep_unmapped = true;
    bool verbose = false;
};

static void usage() {
    std::cout <<
        "jet4_map — schema_mapping.json driven SQLite <-> Bahi-Khata Jet4 bridge\n"
        "\n"
        "usage:\n"
        "  jet4_map inspect --mapping schema_mapping.json --sqlite ERP.db --template Data.001\n"
        "  jet4_map export  --mapping schema_mapping.json --sqlite ERP.db \\\n"
        "                   --template Data.001 --out Data.010.002\n"
        "  jet4_map insert  --mapping schema_mapping.json --sqlite ERP.db \\\n"
        "                   --target Data.002 --out Data.002.export [--append] [--dry-run]\n"
        "  jet4_map verify  --mapping schema_mapping.json --sqlite ERP.db \\\n"
        "                   --template Data.001 --out Data.010.002 [--reference Data.002]\n"
        "  jet4_map dump    --file Data.002 [--tables A,B] [--out dump.tsv] \\\n"
        "                   [--report stats.tsv] [--paged] [--cache-pages N]\n"
        "  jet4_map scan    --file Data.002 [--tables A,B] [--report stats.tsv] \\\n"
        "                   [--paged] [--cache-pages N]\n"
        "  jet4_map schema  --file Data.002 [--out schema.tsv] [--paged]\n"
        "  jet4_map check   --file Data.002 [--level full|strict|rows|...] [--strict] [--json]\n"
        "  jet4_map repair  --file damaged.mdb --out repaired.mdb --template Data.001 [--strict] [--json]\n"
        "\n"
        "options:\n"
        "  --file PATH        Jet4 file to read (dump/schema mode)\n"
        "  --tables A,B       only process these Jet tables\n"
        "  --report PATH      write per-table ScanReport counters (dump mode)\n"
        "  --paged            stream pages through an LRU cache (dump mode)\n"
        "  --cache-pages N    paged cache size in 4 KiB pages (default 256)\n"
        "  --append           do not clear mapped tables first (insert mode)\n"
        "  --dry-run          build in memory, then roll back (insert mode)\n"
        "  --verbose          print per-table resolution details\n";
}

static bool parse_args(int argc, char** argv, Options& o, std::string& cmd) {
    if (argc < 2) return false;
    cmd = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name) -> std::string {
            if (i + 1 >= argc) { std::cerr << "missing value for " << name << "\n"; std::exit(2); }
            return argv[++i];
        };
        if (a == "--mapping") o.mapping = need("--mapping");
        else if (a == "--sqlite" || a == "--db") o.sqlite = need("--sqlite");
        else if (a == "--file") o.file = need("--file");
        else if (a == "--report") o.report = need("--report");
        else if (a == "--paged") o.paged = true;
        else if (a == "--cache-pages") o.cache_pages = static_cast<std::size_t>(std::stoul(need("--cache-pages")));
        else if (a == "--template" || a == "--seed") o.template_path = need("--template");
        else if (a == "--target") o.target = need("--target");
        else if (a == "--out" || a == "-o") o.out = need("--out");
        else if (a == "--reference") o.reference = need("--reference");
        else if (a == "--tables") o.tables = need("--tables");
        else if (a == "--fy") o.fy = need("--fy");
        else if (a == "--append") o.replace = false;
        else if (a == "--json") o.json = true;
        else if (a == "--compat-legacy") o.compat_legacy = true;
        else if (a == "--replace") o.import_replace = true;
        else if (a == "--strict") o.strict = true;
        else if (a == "--level") o.level = need("--level");
        else if (a == "--dry-run") o.dry_run = true;
        else if (a == "--verbose" || a == "-v") o.verbose = true;
        else if (a == "--help" || a == "-h") return false;
        else { std::cerr << "unknown option: " << a << "\n"; return false; }
    }
    return true;
}

struct App {
    Options opt;
    std::vector<MapEntry> mapping;
    SqliteDb sqlite;
    BuildContext* ctx = nullptr;
    std::set<std::string> selected;
    std::vector<std::string> warnings;
};

static bool want_table(const App& app, const std::string& name) {
    return app.selected.empty() || app.selected.count(name) > 0;
}

static std::vector<std::string> erp_tables(const MapEntry& e) {
    std::vector<std::string> out;
    for (auto t : split(e.target, '+')) {
        t = trim(t);
        if (!t.empty()) out.push_back(t);
    }
    return out;
}

static std::vector<TablePlan> build_plans(App& app, jet4::Database& db) {
    std::vector<TablePlan> plans;
    for (const auto& e : app.mapping) {
        if (e.direction != "both" && e.direction != "export") continue;
        if (e.source.find(':') != std::string::npos) continue;
        if (!want_table(app, e.source)) continue;
        if (special_tables().count(e.source)) continue;
        auto tables = erp_tables(e);
        if (tables.size() != 1) continue;
        if (!app.sqlite.table_exists(tables[0])) continue;
        auto t = db.table(e.source);
        if (!t.ok()) continue;
        auto erp_cols = app.sqlite.columns(tables[0]);
        if (erp_cols.empty()) continue;
        plans.push_back(resolve_direct_plan(e, t.value().def, erp_cols, tables[0]));
    }
    return plans;
}

static std::vector<std::string> special_plan_tables(App& app) {
    std::vector<std::string> out;
    auto add = [&](const std::string& name) {
        if (!want_table(app, name)) return;
        if (std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    };
    for (const auto& e : app.mapping) {
        if (e.direction != "both" && e.direction != "export") continue;
        // Only the canonical Transaction entry feeds the Jet Transactions table.
        // The JForm/IForm/paddy entries are ERP-side decompositions of the
        // same legs and must not be re-exported as separate Transaction rows.
        if (e.source == "Transactions" && e.target.find("vouchers+transactions") != std::string::npos)
            add("Transactions");
        else if (e.source == "MillingVouchers")
            add("MillingVouchers");
        else if (e.target == "TDSDeductions")
            add("TDSDeductions");
    }
    return out;
}

static void print_plan(const TablePlan& p, bool verbose) {
    std::cout << "  " << p.jet_table << " <- " << p.erp_table << "  ["
              << p.columns.size() << " columns";
    if (!p.skipped.empty()) std::cout << ", " << p.skipped.size() << " skipped";
    std::cout << "]\n";
    if (verbose) {
        for (const auto& c : p.columns)
            std::cout << "      " << c.jet_name << " <- " << c.erp_name
                      << (c.transform.empty() ? "" : " (" + c.transform + ")") << "\n";
        for (const auto& s : p.skipped)
            std::cout << "      skip: " << s << "\n";
    }
}

// Build every mapped table into an open Database (inside a transaction).
static bool build_all(App& app, jet4::Database& db, bool clear_first,
                      std::size_t& total_inserted, std::size_t& total_failed) {
    auto plans = build_plans(app, db);
    for (const auto& p : plans) {
        if (app.opt.verbose) print_plan(p, true);
        auto t = db.table(p.jet_table);
        if (!t.ok()) { app.warnings.push_back("table missing: " + p.jet_table); continue; }
        if (clear_first) {
            std::string err;
            if (!clear_table(t.value(), err)) {
                std::cerr << "clear failed for " << p.jet_table << ": " << err << "\n";
                return false;
            }
        }
        std::size_t ins = 0, fail = 0;
        if (!insert_direct(*app.ctx, t.value(), p, ins, fail)) {
            std::cerr << "export failed for " << p.jet_table << ": " << app.ctx->error << "\n";
            return false;
        }
        total_inserted += ins;
        total_failed += fail;
        std::cout << "  " << p.jet_table << ": " << ins << " rows"
                  << (fail ? " (" + std::to_string(fail) + " failed)" : "") << "\n";
    }

    for (const auto& name : special_plan_tables(app)) {
        auto t = db.table(name);
        if (!t.ok()) { app.warnings.push_back("table missing: " + name); continue; }
        if (clear_first) {
            std::string err;
            if (!clear_table(t.value(), err)) {
                std::cerr << "clear failed for " << name << ": " << err << "\n";
                return false;
            }
        }
        std::size_t ins = 0, fail = 0;
        bool ok = false;
        if (name == "Transactions") ok = build_transactions(*app.ctx, t.value(), ins, fail);
        else if (name == "MillingVouchers") ok = build_milling(*app.ctx, t.value(), ins, fail);
        else if (name == "TDSDeductions") ok = build_tds(*app.ctx, t.value(), ins, fail);
        if (!ok) {
            std::cerr << "export failed for " << name << ": " << app.ctx->error << "\n";
            return false;
        }
        total_inserted += ins;
        total_failed += fail;
        std::cout << "  " << name << ": " << ins << " rows"
                  << (fail ? " (" + std::to_string(fail) + " failed)" : "") << "\n";
    }
    return true;
}

static std::string file_hash(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::uint64_t h = 1469598103934665603ull;
    char buf[1 << 16];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize n = in.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            h ^= static_cast<unsigned char>(buf[i]);
            h *= 1099511628211ull;
        }
    }
    return hex64(h);
}

static bool open_sqlite(App& app) {
    std::string err;
    if (!app.sqlite.open(app.opt.sqlite, err)) {
        std::cerr << "sqlite: " << err << "\n";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------

static int cmd_inspect(App& app) {
    if (app.opt.sqlite.empty() || app.opt.template_path.empty()) {
        std::cerr << "inspect needs --sqlite and --template\n";
        return 2;
    }
    if (!open_sqlite(app)) return 1;
    auto db = jet4::Database::open(app.opt.template_path);
    if (!db.ok()) {
        std::cerr << "open template: " << db.status().message() << "\n";
        return 1;
    }
    std::cout << "Mapping: " << app.opt.mapping << " (" << app.mapping.size() << " entries)\n";
    std::cout << "Template: " << app.opt.template_path << "\n";
    std::cout << "SQLite: " << app.opt.sqlite << "\n\n";

    auto plans = build_plans(app, db.value());
    std::cout << "Direct export tables (" << plans.size() << "):\n";
    for (const auto& p : plans) print_plan(p, app.opt.verbose);
    auto specials = special_plan_tables(app);
    std::cout << "\nSpecial/composite export tables (" << specials.size() << "):\n";
    for (const auto& s : specials) std::cout << "  " << s << "\n";

    std::cout << "\nSkipped mapping entries:\n";
    for (const auto& e : app.mapping) {
        if (e.direction != "both" && e.direction != "export") continue;
        if (e.source.find(':') != std::string::npos) continue;
        auto tabs = erp_tables(e);
        if (special_tables().count(e.source)) continue;
        if (tabs.size() != 1) {
            std::cout << "  " << e.source << " -> " << e.target
                      << "  (composite/derived view)\n";
            continue;
        }
        auto t = db.value().table(e.source);
        if (!t.ok()) {
            auto jt = db.value().table(e.target);
            if (jt.ok()) {
                std::cout << "  " << e.source << " -> " << e.target
                          << "  (export-oriented entry; handled as a special table)\n";
            } else {
                std::cout << "  " << e.source << " -> " << e.target
                          << "  (Jet table absent from template)\n";
            }
            continue;
        }
        if (!app.sqlite.table_exists(tabs[0])) {
            std::cout << "  " << e.source << " -> " << e.target
                      << "  (ERP table absent)\n";
        }
    }
    return 0;
}

static int cmd_export(App& app) {
    if (app.opt.sqlite.empty() || app.opt.template_path.empty() || app.opt.out.empty()) {
        std::cerr << "export needs --sqlite, --template and --out\n";
        return 2;
    }
    if (!open_sqlite(app)) return 1;
    BuildContext ctx{app.sqlite};
    if (!load_lookups(ctx)) { std::cerr << "lookups: " << ctx.error << "\n"; return 1; }
    app.ctx = &ctx;

    auto db = jet4::Database::create(app.opt.out, app.opt.template_path);
    if (!db.ok()) {
        std::cerr << "create: " << db.status().message() << "\n";
        return 1;
    }
    auto tx = db.value().begin();
    if (!tx.ok()) { std::cerr << "begin: " << tx.status().message() << "\n"; return 1; }

    std::size_t inserted = 0, failed = 0;
    if (!build_all(app, db.value(), true, inserted, failed)) {
        (void)tx.value().rollback();
        std::error_code ec;
        fs::remove(app.opt.out, ec);
        return 1;
    }
    if (!app.opt.fy.empty())
        std::cout << "note: --fy is currently advisory; all financial years are exported\n";

    auto st = tx.value().commit();
    if (!st.ok()) {
        std::cerr << "commit: " << st.message() << "\n";
        std::error_code ec;
        fs::remove(app.opt.out, ec);
        return 1;
    }
    auto rep = jet4::Validator::validate(app.opt.out, jet4::Check::Full);
    std::cout << "\nWrote " << app.opt.out << " (" << inserted << " rows, "
              << failed << " failures)\n";
    std::cout << "Validator: " << (rep.ok() ? "ok" : "ISSUES")
              << " (" << rep.issues.size() << ")\n";
    for (const auto& i : rep.issues) {
        std::cout << "  [" << static_cast<int>(i.severity) << "] " << i.code
                  << " page=" << i.page << " table=" << i.table << " " << i.detail << "\n";
    }
    if (failed > 0) {
        std::cerr << "export: " << failed << " row(s) failed; removing incomplete output\n";
        std::error_code ec2;
        fs::remove(app.opt.out, ec2);
        return 1;
    }
    return rep.ok() ? 0 : 1;
}

static int cmd_insert(App& app) {
    if (app.opt.sqlite.empty() || app.opt.target.empty() || app.opt.out.empty()) {
        std::cerr << "insert needs --sqlite, --target and --out\n";
        return 2;
    }
    std::error_code ec;
    auto same_file = [&](const std::string& a, const std::string& b) {
        std::error_code e1, e2;
        auto ca = fs::weakly_canonical(a, e1);
        auto cb = fs::weakly_canonical(b, e2);
        if (e1 || e2) return fs::absolute(a).lexically_normal() == fs::absolute(b).lexically_normal();
        return ca == cb;
    };
    if (same_file(app.opt.target, app.opt.out)) {
        std::cerr << "refusing to write in place; --out must differ from --target\n";
        return 2;
    }
    if (!open_sqlite(app)) return 1;
    BuildContext ctx{app.sqlite};
    if (!load_lookups(ctx)) { std::cerr << "lookups: " << ctx.error << "\n"; return 1; }
    app.ctx = &ctx;

    fs::copy_file(app.opt.target, app.opt.out, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "copy target: " << ec.message() << "\n";
        return 1;
    }
    const std::string before = file_hash(app.opt.out);

    auto db = jet4::Database::open(app.opt.out);
    if (!db.ok()) { std::cerr << "open copy: " << db.status().message() << "\n"; return 1; }
    auto tx = db.value().begin();
    if (!tx.ok()) { std::cerr << "begin: " << tx.status().message() << "\n"; return 1; }

    std::size_t inserted = 0, failed = 0;
    if (!build_all(app, db.value(), app.opt.replace, inserted, failed)) {
        (void)tx.value().rollback();
        return 1;
    }
    if (app.opt.dry_run) {
        auto rb = tx.value().rollback();
        if (!rb.ok()) { std::cerr << "rollback: " << rb.message() << "\n"; return 1; }
        const std::string after = file_hash(app.opt.out);
        std::cout << "DRY RUN: rolled back " << inserted << " rows ("
                  << failed << " failures)\n";
        std::cout << "file hash before/after rollback: " << before << " / " << after
                  << (before == after ? "  UNCHANGED" : "  CHANGED") << "\n";
        return before == after ? 0 : 1;
    }
    auto st = tx.value().commit();
    if (!st.ok()) {
        std::cerr << "commit: " << st.message() << "\n";
        return 1;
    }
    auto rep = jet4::Validator::validate(app.opt.out, jet4::Check::Full);
    std::cout << "Inserted " << inserted << " rows (" << failed << " failures)\n";
    std::cout << "Validator: " << (rep.ok() ? "ok" : "ISSUES")
              << " (" << rep.issues.size() << ")\n";
    for (const auto& i : rep.issues)
        std::cout << "  [" << static_cast<int>(i.severity) << "] " << i.code
                  << " page=" << i.page << " table=" << i.table << " " << i.detail << "\n";
    if (failed > 0) {
        std::cerr << "insert: " << failed
                  << " row(s) failed; removing incomplete output (target untouched)\n";
        std::error_code ec2;
        fs::remove(app.opt.out, ec2);
        return 1;
    }
    return rep.ok() ? 0 : 1;
}

// ---------------------------------------------------------------------------
// canonical schema dump (Phase 3 oracle format)
// ---------------------------------------------------------------------------

// Helpers defined with the Phase 0 value dump below.
static const char* jet_type_label(std::uint16_t t);
static std::string canonical_escape(const std::string& s);
static std::string hex_bytes(const std::uint8_t* p, std::size_t n);
static std::string bits64(std::uint64_t u);
static std::string bits32(std::uint32_t u);
static std::string guid_string(const jet4::Guid& g);
static std::vector<std::string> list_user_tables(jet4::Database& db);

static std::string property_value_canonical(const jet4::PropertyValue& v) {
    if (std::holds_alternative<std::monostate>(v)) return "\\N";
    if (std::holds_alternative<bool>(v))
        return std::get<bool>(v) ? "1" : "0";
    if (std::holds_alternative<std::uint8_t>(v))
        return std::to_string(static_cast<unsigned>(std::get<std::uint8_t>(v)));
    if (std::holds_alternative<std::int16_t>(v))
        return std::to_string(std::get<std::int16_t>(v));
    if (std::holds_alternative<std::int32_t>(v))
        return std::to_string(std::get<std::int32_t>(v));
    if (std::holds_alternative<std::int64_t>(v))
        return std::to_string(std::get<std::int64_t>(v));
    if (std::holds_alternative<float>(v)) {
        std::uint32_t u = 0;
        float f = std::get<float>(v);
        std::memcpy(&u, &f, sizeof(u));
        return bits32(u);
    }
    if (std::holds_alternative<double>(v)) {
        std::uint64_t u = 0;
        double d = std::get<double>(v);
        std::memcpy(&u, &d, sizeof(u));
        return bits64(u);
    }
    if (std::holds_alternative<std::string>(v))
        return canonical_escape(std::get<std::string>(v));
    if (std::holds_alternative<jet4::Bytes>(v)) {
        const auto& b = std::get<jet4::Bytes>(v);
        return hex_bytes(b.data(), b.size());
    }
    if (std::holds_alternative<jet4::Guid>(v))
        return guid_string(std::get<jet4::Guid>(v));
    if (std::holds_alternative<jet4::Numeric>(v))
        return jet4::numeric_decimal(std::get<jet4::Numeric>(v));
    if (std::holds_alternative<jet4::Money>(v))
        return jet4::money_decimal(std::get<jet4::Money>(v));
    if (std::holds_alternative<jet4::DateTime>(v))
        return jet4::format_ole_datetime(std::get<jet4::DateTime>(v).ole);
    if (std::holds_alternative<jet4::ExtDateTime>(v))
        return jet4::format_ext_datetime(std::get<jet4::ExtDateTime>(v));
    return "\\N";
}

static const char* property_type_label(const jet4::Property& p) {
    // Jackcess promotes a BINARY property named "Guid" with a 16-byte payload
    // to DataType.GUID (PropertyMaps.isPseudoGuidColumn).
    if (p.type == 0x09 && p.name.size() == 4) {
        std::string lower;
        for (char c : p.name) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        const auto* b = std::get_if<jet4::Bytes>(&p.value);
        if (lower == "guid" && b != nullptr && b->size() == 16) return "GUID";
    }
    return jet_type_label(p.type);
}

static std::string property_value_for(const jet4::Property& p) {
    if (p.type == 0x09 && p.name.size() == 4) {
        std::string lower;
        for (char c : p.name) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        const auto* b = std::get_if<jet4::Bytes>(&p.value);
        if (lower == "guid" && b != nullptr && b->size() == 16) {
            jet4::Guid g;
            std::memcpy(g.b, b->data(), 16);
            return guid_string(g);
        }
    }
    return property_value_canonical(p.value);
}

static void write_property_lines(std::ostream& os, const std::string& object,
                                 const std::string& map,
                                 const jet4::PropertyMap& props) {
    for (const auto& p : props.properties()) {
        os << "PROPERTY\t" << canonical_escape(object) << '\t'
           << canonical_escape(map) << '\t' << canonical_escape(p.name)
           << "\ttype=" << property_type_label(p)
           << "\tddl=" << ((p.flags & 0x01) ? "1" : "0")
           << "\tskip=" << ((p.flags & 0x80) ? "1" : "0")
           << "\tvalue=" << property_value_for(p) << '\n';
    }
}

static int cmd_schema(App& app) {
    if (app.opt.file.empty()) {
        std::cerr << "schema needs --file\n";
        return 2;
    }
    jet4::OpenOptions open_opts;
    open_opts.read_only = true;
    open_opts.paged = app.opt.paged;
    open_opts.cache_pages = app.opt.cache_pages;
    auto db = jet4::Database::open(app.opt.file, open_opts);
    if (!db.ok()) {
        std::cerr << "open: " << db.status().message() << "\n";
        return 1;
    }

    std::vector<std::string> tables;
    if (!app.selected.empty()) {
        tables.assign(app.selected.begin(), app.selected.end());
    } else {
        tables = list_user_tables(db.value());
    }

    std::ofstream fout;
    std::ostream* os = &std::cout;
    if (!app.opt.out.empty()) {
        fout.open(app.opt.out, std::ios::binary | std::ios::trunc);
        if (!fout) {
            std::cerr << "cannot open output: " << app.opt.out << "\n";
            return 1;
        }
        os = &fout;
    }

    std::vector<std::string> sorted_tables = tables;
    std::sort(sorted_tables.begin(), sorted_tables.end(), [](const std::string& a, const std::string& b) {
        std::string la = a, lb = b;
        for (char& c : la) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (char& c : lb) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (la != lb) return la < lb;
        return a < b;
    });

    for (const auto& name : sorted_tables) {
        auto info = db.value().table_info(name);
        if (!info.ok()) {
            std::cerr << "table_info " << name << ": " << info.status().message() << "\n";
            return 1;
        }
        if (!info.value().has_value()) {
            std::cerr << "schema: no table definition for " << name << "\n";
            return 1;
        }
        const jet4::TableInfo& ti = *info.value();
        const jet4::TableDef& def = ti.def;

        // Jackcess exposes only logical indexes; physical blocks without a
        // logical name are implementation detail.
        std::vector<const jet4::IndexDef*> indexes;
        for (const auto& idx : def.indexes) {
            if (!idx.name.empty()) indexes.push_back(&idx);
        }
        std::sort(indexes.begin(), indexes.end(),
                  [](const jet4::IndexDef* a, const jet4::IndexDef* b) {
                      return a->name < b->name;
                  });

        *os << "TABLE\t" << canonical_escape(name) << "\trows=" << def.row_count
            << "\tcols=" << def.columns.size() << "\tindexes=" << indexes.size() << '\n';

        for (const auto& col : def.columns) {
            *os << "COLUMN\t" << canonical_escape(name) << '\t'
                << canonical_escape(col.name) << "\ttype=" << jet_type_label(col.type)
                << "\tsize=" << col.size
                << "\tfixed=" << (col.is_fixed() ? "1" : "0")
                << "\tauto=" << (col.is_auto_number() ? "1" : "0")
                << "\tautoguid=" << ((col.is_auto_number() && col.type == 0x0F) ? "1" : "0")
                << "\thidden=" << (col.is_hidden() ? "1" : "0")
                << "\tsecurity=" << (col.is_security_identifier() ? "1" : "0")
                // Jackcess only reports hyperlinks for MEMO columns.
                << "\thyperlink=" << ((col.type == 0x0C && col.is_hyperlink()) ? "1" : "0")
                << "\tcompressed=" << (((col.type == 0x0A || col.type == 0x0C) &&
                                         col.is_compressed_unicode()) ? "1" : "0")
                << "\tcalculated=" << (col.is_calculated() ? "1" : "0")
                << "\tcomplex=" << (col.is_complex() ? "1" : "0")
                << "\tcomplexfk=" << (col.is_complex_foreign_key() ? "1" : "0");

            int precision = 0;
            int scale = 0;
            if (col.type == 0x10) {
                // NUMERIC stores precision/scale in the column block.
                precision = static_cast<int>(col.precision());
                scale = static_cast<int>(col.scale());
            } else if (col.type == 0x05) {
                // MONEY is not a NumericColumnImpl in Jackcess; it reports the
                // DataType defaults rather than the (unused) file bytes.
                precision = 19;
                scale = 4;
            }
            int sort_value = 0;
            int sort_version = 0;
            if (col.type == 0x0A || col.type == 0x0C) {
                if (col.sort_order() == 0) {
                    // Jackcess falls back to the Jet4 default (General Legacy).
                    sort_value = 1033;
                    sort_version = 0;
                } else {
                    sort_value = static_cast<std::int16_t>(col.sort_order());
                    sort_version = static_cast<int>(col.sort_order_version());
                }
            }
            *os << "\tprecision=" << precision
                << "\tscale=" << scale
                << "\tsort=" << sort_value << ':' << sort_version << '\n';
        }

        for (const jet4::IndexDef* idx : indexes) {
            *os << "INDEX\t" << canonical_escape(name) << '\t'
                << canonical_escape(idx->name)
                << "\tprimary=" << (idx->primary_key ? "1" : "0")
                << "\tunique=" << (idx->unique ? "1" : "0")
                << "\tignoreNulls=" << (idx->ignore_nulls ? "1" : "0")
                << "\tcols=";
            bool first = true;
            for (std::size_t i = 0; i < idx->column_numbers.size(); ++i) {
                std::string col_name;
                for (const auto& col : def.columns) {
                    if (col.column_number == idx->column_numbers[i]) {
                        col_name = col.name;
                        break;
                    }
                }
                if (!first) *os << ',';
                first = false;
                *os << canonical_escape(col_name)
                    << ((i < idx->descending.size() && idx->descending[i]) ? ":D" : ":A");
            }
            *os << '\n';
        }

        write_property_lines(*os, name, "default", ti.properties.default_map());
        std::vector<const jet4::ColumnDef*> cols;
        for (const auto& col : def.columns) cols.push_back(&col);
        std::sort(cols.begin(), cols.end(), [](const jet4::ColumnDef* a, const jet4::ColumnDef* b) {
            std::string la = a->name, lb = b->name;
            for (char& c : la) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            for (char& c : lb) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (la != lb) return la < lb;
            return a->name < b->name;
        });
        for (const jet4::ColumnDef* col : cols) {
            if (const jet4::PropertyMap* m = ti.properties.column(col->name)) {
                write_property_lines(*os, name, "column:" + col->name, *m);
            }
        }
        for (const jet4::IndexDef* idx : indexes) {
            if (const jet4::PropertyMap* m = ti.properties.index(idx->name)) {
                write_property_lines(*os, name, "index:" + idx->name, *m);
            }
        }
    }

    auto rels = db.value().relationships();
    if (!rels.ok()) {
        std::cerr << "relationships: " << rels.status().message() << "\n";
        return 1;
    }
    std::sort(rels.value().begin(), rels.value().end(),
              [](const jet4::Relationship& a, const jet4::Relationship& b) {
                  return a.name < b.name;
              });
    for (const auto& rel : rels.value()) {
        *os << "RELATION\t" << canonical_escape(rel.name)
            << "\toneToOne=" << (rel.one_to_one() ? "1" : "0")
            << "\trefIntegrity=" << (rel.referential_integrity() ? "1" : "0")
            << "\tcascadeUpdates=" << (rel.cascade_updates() ? "1" : "0")
            << "\tcascadeDeletes=" << (rel.cascade_deletes() ? "1" : "0")
            << "\tcascadeNull=" << (rel.cascade_null_on_delete() ? "1" : "0")
            << "\tleftOuter=" << (rel.left_outer_join() ? "1" : "0")
            << "\trightOuter=" << (rel.right_outer_join() ? "1" : "0")
            << "\tfrom=" << canonical_escape(rel.from_table)
            << "\tto=" << canonical_escape(rel.to_table)
            << "\tcols=";
        bool first = true;
        for (const auto& c : rel.columns) {
            if (!first) *os << ',';
            first = false;
            *os << canonical_escape(c.from_column) << "->" << canonical_escape(c.to_column);
        }
        *os << '\n';
    }

    auto cat = db.value().catalog();
    if (!cat.ok()) {
        std::cerr << "catalog: " << cat.status().message() << "\n";
        return 1;
    }
    struct DbMap { const char* object; const char* label; };
    const DbMap db_maps[] = {
        {"MSysDb", "DB"},
        {"SummaryInfo", "SummaryInfo"},
        {"UserDefined", "UserDefined"},
    };
    for (const auto& dm : db_maps) {
        std::string want = dm.object;
        for (char& c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const auto& obj : cat.value()) {
            std::string have = obj.name;
            for (char& c : have) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (have != want) continue;
            auto props = db.value().properties(obj);
            if (!props.ok()) {
                std::cerr << "properties " << obj.name << ": " << props.status().message() << "\n";
                return 1;
            }
            write_property_lines(*os, dm.label, "default", props.value().default_map());
            break;
        }
    }

    if (fout.is_open()) fout.close();
    return 0;
}

// ---------------------------------------------------------------------------
// canonical dump (Phase 0 oracle format)
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------

static const char* jet_type_label(std::uint16_t t) {
    switch (t) {
        case 0x01: return "BOOLEAN";
        case 0x02: return "BYTE";
        case 0x03: return "INT";
        case 0x04: return "LONG";
        case 0x05: return "MONEY";
        case 0x06: return "FLOAT";
        case 0x07: return "DOUBLE";
        case 0x08: return "SHORT_DATE_TIME";
        case 0x09: return "BINARY";
        case 0x0A: return "TEXT";
        case 0x0B: return "OLE";
        case 0x0C: return "MEMO";
        case 0x0F: return "GUID";
        case 0x10: return "NUMERIC";
        case 0x11: return "BIG_BINARY";
        case 0x12: return "COMPLEX_TYPE";
        case 0x13: return "BIG_INT";
        case 0x14: return "EXT_DATE_TIME";
        default: return "UNKNOWN";
    }
}

static std::string canonical_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

static std::string hex_bytes(const std::uint8_t* p, std::size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string out = "0x";
    out.reserve(2 + n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(digits[p[i] >> 4]);
        out.push_back(digits[p[i] & 0x0F]);
    }
    return out;
}

static std::string bits64(std::uint64_t u) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llx", static_cast<unsigned long long>(u));
    return buf;
}

static std::string bits32(std::uint32_t u) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", u);
    return buf;
}

static std::string guid_string(const jet4::Guid& g) {
    // Jackcess readGUIDValue swaps the first three integer components
    // (4/2/2 bytes) before rendering the canonical UUID text.
    char buf[64];
    std::snprintf(buf, sizeof(buf),
                  "{%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
                  g.b[3], g.b[2], g.b[1], g.b[0],
                  g.b[5], g.b[4],
                  g.b[7], g.b[6],
                  g.b[8], g.b[9],
                  g.b[10], g.b[11], g.b[12], g.b[13], g.b[14], g.b[15]);
    return buf;
}

static std::string canonical_value(const jet4::Value& v, const jet4::ColumnDef& col) {
    const std::uint16_t type = col.type;
    (void)type;
    if (std::holds_alternative<std::monostate>(v)) return "\\N";
    if (std::holds_alternative<std::string>(v))
        return canonical_escape(std::get<std::string>(v));
    if (std::holds_alternative<bool>(v))
        return std::get<bool>(v) ? "1" : "0";
    if (std::holds_alternative<std::uint8_t>(v))
        return std::to_string(static_cast<unsigned>(std::get<std::uint8_t>(v)));
    if (std::holds_alternative<std::int16_t>(v))
        return std::to_string(std::get<std::int16_t>(v));
    if (std::holds_alternative<std::int32_t>(v))
        return std::to_string(std::get<std::int32_t>(v));
    if (std::holds_alternative<std::int64_t>(v))
        return std::to_string(std::get<std::int64_t>(v));
    if (std::holds_alternative<jet4::Money>(v))
        return jet4::money_decimal(std::get<jet4::Money>(v));
    if (std::holds_alternative<jet4::Numeric>(v))
        return jet4::numeric_decimal(std::get<jet4::Numeric>(v));
    if (std::holds_alternative<float>(v)) {
        std::uint32_t u = 0;
        float f = std::get<float>(v);
        std::memcpy(&u, &f, sizeof(u));
        return bits32(u);
    }
    if (std::holds_alternative<double>(v)) {
        std::uint64_t u = 0;
        double d = std::get<double>(v);
        std::memcpy(&u, &d, sizeof(u));
        return bits64(u);
    }
    if (std::holds_alternative<std::vector<std::uint8_t>>(v)) {
        const auto& b = std::get<std::vector<std::uint8_t>>(v);
        return hex_bytes(b.data(), b.size());
    }
    if (std::holds_alternative<jet4::Guid>(v))
        return guid_string(std::get<jet4::Guid>(v));
    if (std::holds_alternative<jet4::DateTime>(v)) {
        std::string s = jet4::format_ole_datetime(std::get<jet4::DateTime>(v).ole);
        return s.empty() ? bits64(0) : s;
    }
    if (std::holds_alternative<jet4::ExtDateTime>(v)) {
        std::string s = jet4::format_ext_datetime(std::get<jet4::ExtDateTime>(v));
        return s.empty() ? "\\N" : s;
    }
    return "\\N";
}

static std::string cell_as_string(const jet4::Value& v) {
    if (std::holds_alternative<std::string>(v)) return std::get<std::string>(v);
    if (std::holds_alternative<std::int32_t>(v)) return std::to_string(std::get<std::int32_t>(v));
    if (std::holds_alternative<std::int16_t>(v)) return std::to_string(std::get<std::int16_t>(v));
    return {};
}

static int cell_as_int(const jet4::Value& v) {
    if (std::holds_alternative<std::int32_t>(v)) return std::get<std::int32_t>(v);
    if (std::holds_alternative<std::int16_t>(v)) return std::get<std::int16_t>(v);
    if (std::holds_alternative<std::uint8_t>(v)) return std::get<std::uint8_t>(v);
    return 0;
}

static std::vector<std::string> list_user_tables(jet4::Database& db) {
    // Mirror Jackcess DatabaseImpl.getTableNames(normalTables=true):
    //   parentId == MSysObjects.Id, Type == 1 (table), and no system flags.
    // The name prefix is *not* part of the rule (MSysCompactError is a normal
    // table when its flags say so).
    constexpr std::int32_t SYSTEM_OBJECT_FLAGS = static_cast<std::int32_t>(0x80000002u);
    std::vector<std::string> out;
    auto cat = db.table("MSysObjects");
    if (!cat.ok()) return out;
    auto rows = cat.value().scan_rows();
    if (!rows.ok()) return out;
    const auto& cols = cat.value().def.columns;
    auto col_index = [&](const char* name) -> int {
        for (std::size_t i = 0; i < cols.size(); ++i)
            if (cols[i].name == name) return static_cast<int>(i);
        return -1;
    };
    int c_id = col_index("Id");
    int c_parent = col_index("ParentId");
    int c_name = col_index("Name");
    int c_type = col_index("Type");
    int c_flags = col_index("Flags");
    if (c_id < 0 || c_parent < 0 || c_name < 0 || c_type < 0 || c_flags < 0)
        return out;

    int parent_id = -1;
    for (const auto& r : rows.value()) {
        if (static_cast<std::size_t>(c_name) >= r.values.size()) continue;
        // Jackcess resolves _tableParentId from the "Tables" container row
        // (DatabaseImpl.SYSTEM_OBJECT_NAME_TABLES).
        if (cell_as_string(r.values[static_cast<std::size_t>(c_name)]) == "Tables") {
            parent_id = cell_as_int(r.values[static_cast<std::size_t>(c_id)]);
            break;
        }
    }
    if (parent_id < 0) return out;

    std::set<std::string> names;
    for (const auto& r : rows.value()) {
        if (static_cast<std::size_t>(c_type) >= r.values.size()) continue;
        if (cell_as_int(r.values[static_cast<std::size_t>(c_type)]) != 1) continue;
        if (cell_as_int(r.values[static_cast<std::size_t>(c_parent)]) != parent_id) continue;
        if (cell_as_int(r.values[static_cast<std::size_t>(c_flags)]) & SYSTEM_OBJECT_FLAGS) continue;
        std::string name = cell_as_string(r.values[static_cast<std::size_t>(c_name)]);
        if (name.empty()) continue;
        names.insert(name);
    }
    out.assign(names.begin(), names.end());
    return out;
}

static void write_scan_report(std::ostream& os, const std::string& name,
                              const jet4::ScanReport& rep) {
    auto put = [&](const char* key, std::size_t value) {
        os << canonical_escape(name) << '\t' << key << '\t' << value << '\n';
    };
    put("live_rows", rep.live_rows);
    put("deleted_rows", rep.deleted_rows);
    put("overflow_followed", rep.overflow_followed);
    put("overflow_broken", rep.overflow_broken);
    put("invalid_slots", rep.invalid_slots);
    put("empty_slots", rep.empty_slots);
    put("decode_failed", rep.decode_failed);
    put("owner_mismatch", rep.owner_mismatch);
    put("salvage_pages", rep.salvage_pages);
    os << canonical_escape(name) << "\tfirst_error\t"
       << (rep.first_error ? canonical_escape(rep.first_error->message()) : "")
       << '\n';
}

static bool parse_check_level(const std::string& name, jet4::Check& level) {
    std::string n;
    for (char c : name) n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (n == "header") level = jet4::Check::Header;
    else if (n == "structure") level = jet4::Check::Structure;
    else if (n == "rows") level = jet4::Check::Rows;
    else if (n == "indexes") level = jet4::Check::Indexes;
    else if (n == "longvalues") level = jet4::Check::LongValues;
    else if (n == "cross") level = jet4::Check::Cross;
    else if (n == "strict") level = jet4::Check::Strict;
    else if (n == "full" || n.empty()) level = jet4::Check::Full;
    else return false;
    return true;
}

static std::string json_escape_str(const std::string& v) {
    std::string out;
    for (unsigned char c : v) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

static int cmd_check(App& app) {
    if (app.opt.file.empty()) {
        std::cerr << "check: --file is required\n";
        return 2;
    }
    jet4::Check level = jet4::Check::Full;
    if (app.opt.strict) level = jet4::Check::Strict;
    else if (!app.opt.level.empty() && !parse_check_level(app.opt.level, level)) {
        std::cerr << "check: unknown level: " << app.opt.level << "\n";
        return 2;
    }
    auto rep = jet4::Validator::validate(app.opt.file, level);
    if (app.opt.json) {
        std::cout << rep.to_json() << "\n";
    } else {
        std::cout << "check level=" << jet4::check_level_name(level)
                  << " ok=" << (rep.ok() ? 1 : 0)
                  << " issues=" << rep.issues.size() << "\n";
        for (const auto& is : rep.issues) {
            std::cout << jet4::severity_name(is.severity) << " " << is.code
                      << " page=" << is.page << " row=" << is.row
                      << " table=" << is.table
                      << (is.column.empty() ? "" : " column=" + is.column)
                      << " " << is.detail << "\n";
        }
    }
    return rep.ok() ? 0 : 1;
}

static int cmd_repair(App& app) {
    if (app.opt.file.empty() || app.opt.out.empty() || app.opt.template_path.empty()) {
        std::cerr << "repair: --file, --out and --template are required\n";
        return 2;
    }
    jet4::RepairReport rr;
    auto st = jet4::Database::repair(app.opt.file, app.opt.out, app.opt.template_path, rr);
    if (!st.ok()) {
        std::cerr << "repair: " << st.message() << "\n";
        return 1;
    }
    jet4::Check level = app.opt.strict ? jet4::Check::Strict : jet4::Check::Full;
    if (!app.opt.level.empty() && !parse_check_level(app.opt.level, level)) {
        std::cerr << "repair: unknown level: " << app.opt.level << "\n";
        return 2;
    }
    auto rep = jet4::Validator::validate(app.opt.out, level);
    if (app.opt.json) {
        std::cout << "{\"repaired\":true,\"tables_recovered\":[";
        bool first = true;
        for (const auto& n : rr.tables_recovered) {
            if (!first) std::cout << ",";
            first = false;
            std::cout << "\"" << json_escape_str(n) << "\"";
        }
        std::cout << "],\"tables_quarantined\":[";
        first = true;
        for (const auto& n : rr.tables_quarantined) {
            if (!first) std::cout << ",";
            first = false;
            std::cout << "\"" << json_escape_str(n) << "\"";
        }
        std::cout << "],\"rows_dropped\":" << rr.rows_dropped
                  << ",\"used_raw_fallback\":" << (rr.used_raw_fallback ? "true" : "false")
                  << ",\"validation\":" << rep.to_json() << "}\n";
    } else {
        std::cout << "repair recovered=" << rr.tables_recovered.size()
                  << " quarantined=" << rr.tables_quarantined.size()
                  << " rows_dropped=" << rr.rows_dropped
                  << " raw_fallback=" << (rr.used_raw_fallback ? 1 : 0) << "\n";
        for (const auto& n : rr.tables_quarantined)
            std::cout << "QUARANTINED " << n << "\n";
        std::cout << "validation level=" << jet4::check_level_name(level)
                  << " ok=" << (rep.ok() ? 1 : 0)
                  << " issues=" << rep.issues.size() << "\n";
        for (const auto& is : rep.issues) {
            if (is.severity == jet4::Severity::Error || is.severity == jet4::Severity::Fatal)
                std::cout << jet4::severity_name(is.severity) << " " << is.code
                          << " page=" << is.page << " table=" << is.table
                          << " " << is.detail << "\n";
        }
    }
    return rep.ok() ? 0 : 1;
}

// Legacy (libmdb mdb_col_to_string + Jet4Reader decodeField) cell formatting,
// reproduced byte-for-byte for the Phase 8 A/B harness.  Rules: booleans as
// "1"/"0", nulls and OLE as "", dates as MM/DD/YYYY HH:MM:SS (the legacy
// reader's locale-free override), float %.8g / double %.16lg, money fixed
// 4dp except exactly "0", GUID uppercase with braces, text/memo truncated
// to MDB_BIND_SIZE-1 (16383) bytes, binary as a NUL-terminated C string,
// NUMERIC/BIG_BINARY/BIG_INT/EXT_DATE_TIME as "" (no libmdb switch case).
static std::string legacy_datetime_string(double td) {
    if (!std::isfinite(td)) return {};
    auto days_from_civil = [](int y, int m, int d) -> long {
        y -= (m <= 2);
        const long era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(y - era * 400);
        const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + static_cast<long>(doe) - 719468;
    };
    auto civil_from_days = [](long z, int& y, int& m, int& d) {
        z += 719468;
        const long era = (z >= 0 ? z : z - 146096) / 146097;
        const unsigned doe = static_cast<unsigned>(z - era * 146097);
        const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        y = static_cast<int>(yoe + era * 400);
        const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const unsigned mp = (5 * doy + 2) / 153;
        d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
        m = static_cast<int>(mp + (mp < 10 ? 3 : -9));
        y += (m <= 2);
    };
    const long base_days = days_from_civil(1899, 12, 30);
    const long whole = static_cast<long>(std::floor(td));
    double frac = td - static_cast<double>(whole);
    if (frac < 0.0) frac = 0.0;
    if (frac >= 1.0) frac = 0.0;
    long long total_secs = static_cast<long long>(std::floor(frac * 86400.0 + 0.5));
    if (total_secs >= 86400) total_secs = 86399;
    int y = 0, mo = 0, d = 0;
    civil_from_days(base_days + whole, y, mo, d);
    if (y < 1000 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > 31) return {};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d/%02d/%04d %02lld:%02lld:%02lld",
                  mo, d, y, total_secs / 3600, (total_secs / 60) % 60, total_secs % 60);
    return buf;
}

static std::string legacy_format_value(const jet4::Value& v, const jet4::ColumnDef& col) {
    const std::uint16_t type = col.type;
    if (type == 0x01) { // BOOLEAN: mask bit, null reads as false
        const bool* b = std::get_if<bool>(&v);
        return (b != nullptr && *b) ? "1" : "0";
    }
    if (std::holds_alternative<std::monostate>(v)) return {};
    char buf[64];
    switch (type) {
        case 0x02:
            if (const auto* p = std::get_if<std::uint8_t>(&v))
                return std::to_string(static_cast<unsigned>(*p));
            return {};
        case 0x03:
            if (const auto* p = std::get_if<std::int16_t>(&v)) return std::to_string(*p);
            return {};
        case 0x04:
        case 0x12:
            if (const auto* p = std::get_if<std::int32_t>(&v)) return std::to_string(*p);
            return {};
        case 0x05: {
            const auto* p = std::get_if<jet4::Money>(&v);
            if (p == nullptr) return {};
            if (p->scaled == 0) return "0";
            return jet4::money_decimal(*p);
        }
        case 0x06: {
            const auto* p = std::get_if<float>(&v);
            if (p == nullptr) return {};
            std::snprintf(buf, sizeof(buf), "%.8g", static_cast<double>(*p));
            return buf;
        }
        case 0x07: {
            const auto* p = std::get_if<double>(&v);
            if (p == nullptr) return {};
            std::snprintf(buf, sizeof(buf), "%.16lg", *p);
            return buf;
        }
        case 0x08: {
            if (const auto* p = std::get_if<jet4::DateTime>(&v))
                return legacy_datetime_string(p->ole);
            if (const auto* p = std::get_if<double>(&v))
                return legacy_datetime_string(*p);
            return {};
        }
        case 0x09: { // BINARY: raw bytes as a C string (stops at first NUL)
            const auto* p = std::get_if<std::vector<std::uint8_t>>(&v);
            if (p == nullptr) return {};
            std::size_t n = 0;
            while (n < p->size() && (*p)[n] != 0) ++n;
            return std::string(reinterpret_cast<const char*>(p->data()), n);
        }
        case 0x0A:
        case 0x0C: { // TEXT/MEMO: converted text, bind-size truncated
            const auto* p = std::get_if<std::string>(&v);
            if (p == nullptr) return {};
            if (p->size() > 16383) return p->substr(0, 16383);
            return *p;
        }
        case 0x0B: // OLE is never surfaced by the legacy reader
            return {};
        case 0x0F: { // GUID: uppercase, braces (libmdb MDB_BRACES_4_2_2_8)
            const auto* g = std::get_if<jet4::Guid>(&v);
            if (g == nullptr) return {};
            char gbuf[48];
            std::snprintf(gbuf, sizeof(gbuf),
                          "{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                          g->b[3], g->b[2], g->b[1], g->b[0], g->b[5], g->b[4],
                          g->b[7], g->b[6], g->b[8], g->b[9], g->b[10], g->b[11],
                          g->b[12], g->b[13], g->b[14], g->b[15]);
            return gbuf;
        }
        default: // NUMERIC/BIG_BINARY/BIG_INT/EXT_DATE_TIME: no libmdb case
            return {};
    }
}

// Typed JSON value for --json dump/import symmetry: null, bool, numbers as
// JSON numbers, float/double via shortest round-trip %.9g/%.17g (non-finite
// as strings), money/numeric/date/guid as canonical strings, bytes as
// {"$blob_hex":"0x..."}.
static std::string json_typed_value(const jet4::Value& v, const jet4::ColumnDef& col) {
    (void)col;
    if (std::holds_alternative<std::monostate>(v)) return "null";
    if (const auto* p = std::get_if<bool>(&v)) return *p ? "true" : "false";
    if (const auto* p = std::get_if<std::uint8_t>(&v)) return std::to_string(static_cast<unsigned>(*p));
    if (const auto* p = std::get_if<std::int16_t>(&v)) return std::to_string(*p);
    if (const auto* p = std::get_if<std::int32_t>(&v)) return std::to_string(*p);
    if (const auto* p = std::get_if<std::int64_t>(&v)) return std::to_string(*p);
    if (const auto* p = std::get_if<float>(&v)) {
        if (!std::isfinite(*p)) return "\"" + std::string(std::isnan(*p) ? "NaN" : (*p > 0 ? "Infinity" : "-Infinity")) + "\"";
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(*p));
        return buf;
    }
    if (const auto* p = std::get_if<double>(&v)) {
        if (!std::isfinite(*p)) return "\"" + std::string(std::isnan(*p) ? "NaN" : (*p > 0 ? "Infinity" : "-Infinity")) + "\"";
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%.17g", *p);
        return buf;
    }
    if (const auto* p = std::get_if<std::string>(&v))
        return "\"" + json_escape_str(*p) + "\"";
    if (const auto* p = std::get_if<std::vector<std::uint8_t>>(&v))
        return "{\"$blob_hex\":\"" + hex_bytes(p->data(), p->size()) + "\"}";
    if (const auto* p = std::get_if<jet4::Money>(&v))
        return "\"" + jet4::money_decimal(*p) + "\"";
    if (const auto* p = std::get_if<jet4::Numeric>(&v))
        return "\"" + jet4::numeric_decimal(*p) + "\"";
    if (const auto* p = std::get_if<jet4::DateTime>(&v)) {
        std::string s = jet4::format_ole_datetime(p->ole);
        return s.empty() ? "null" : "\"" + s + "\"";
    }
    if (const auto* p = std::get_if<jet4::ExtDateTime>(&v)) {
        std::string s = jet4::format_ext_datetime(*p);
        return s.empty() ? "null" : "\"" + s + "\"";
    }
    if (const auto* p = std::get_if<jet4::Guid>(&v))
        return "\"" + guid_string(*p) + "\"";
    return "null";
}

static int cmd_dump(App& app) {
    if (app.opt.file.empty()) {
        std::cerr << "dump needs --file\n";
        return 2;
    }
    jet4::OpenOptions open_opts;
    open_opts.read_only = true;
    open_opts.paged = app.opt.paged;
    open_opts.cache_pages = app.opt.cache_pages;
    auto db = jet4::Database::open(app.opt.file, open_opts);
    if (!db.ok()) {
        std::cerr << "open: " << db.status().message() << "\n";
        return 1;
    }
    std::vector<std::string> tables;
    if (!app.selected.empty()) {
        tables.assign(app.selected.begin(), app.selected.end());
    } else {
        tables = list_user_tables(db.value());
    }
    if (tables.empty()) {
        std::cerr << "dump: no user tables found\n";
        return 1;
    }

    std::ofstream fout;
    std::ostream* os = &std::cout;
    if (!app.opt.out.empty()) {
        fout.open(app.opt.out, std::ios::binary | std::ios::trunc);
        if (!fout) {
            std::cerr << "cannot open output: " << app.opt.out << "\n";
            return 1;
        }
        os = &fout;
    }
    std::ofstream rout;
    if (!app.opt.report.empty()) {
        rout.open(app.opt.report, std::ios::binary | std::ios::trunc);
        if (!rout) {
            std::cerr << "cannot open report: " << app.opt.report << "\n";
            return 1;
        }
    }

    // Streaming dump: one cursor row at a time (bounded memory), values
    // read through RowView.  Default TSV output is byte-identical to the
    // canonical Phase 0 format; --json emits NDJSON row objects;
    // --compat-legacy emits the legacy reader's string formatting.
    for (const auto& name : tables) {
        auto t = db.value().table(name);
        if (!t.ok()) {
            std::cerr << "table " << name << ": " << t.status().message() << "\n";
            return 1;
        }
        const auto& def = t.value().def;
        jet4::TableCursor cur(t.value(), jet4::ScanOptions{});
        jet4::Row row;
        std::size_t count = 0;
        while (true) {
            auto n = cur.next(row);
            if (!n.ok()) {
                std::cerr << "scan " << name << ": " << n.status().message() << "\n";
                return 1;
            }
            if (!n.value()) break;
            ++count;
            jet4::RowView view(row, def);
            if (app.opt.json) {
                *os << "{\"table\":\"" << json_escape_str(name) << "\",\"row\":{";
                bool first = true;
                for (const auto& c : def.columns) {
                    if (!first) *os << ",";
                    first = false;
                    *os << "\"" << json_escape_str(c.name) << "\":"
                        << json_typed_value(view.value(c.column_number), c);
                }
                *os << "}}\n";
                continue;
            }
            for (const auto& c : def.columns) {
                const std::size_t cn = static_cast<std::size_t>(c.column_number);
                if (cn >= row.values.size()) continue;
                const jet4::Value& v = view.value(cn);
                *os << canonical_escape(name) << '\t'
                    << canonical_escape(c.name) << '\t'
                    << jet_type_label(c.type) << '\t'
                    << (app.opt.compat_legacy
                            ? canonical_escape(legacy_format_value(v, c))
                            : canonical_value(v, c))
                    << '\n';
            }
        }
        if (rout.is_open()) write_scan_report(rout, name, cur.report());
        if (!app.opt.json) {
            *os << canonical_escape(name) << "\t__rows__\tCOUNT\t" << count << '\n';
        }
    }
    if (fout.is_open()) fout.close();
    return 0;
}

static std::string sqlite_quote_ident(const std::string& name) {
    std::string out = "\"";
    for (char c : name) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out += "\"";
    return out;
}

// SQLite affinity for a Jet column type (documented mapping):
//   BOOLEAN/BYTE/INT/LONG/BIG_INT -> INTEGER (bool as 0/1)
//   FLOAT/DOUBLE                  -> REAL
//   MONEY/NUMERIC                 -> TEXT (exact canonical decimal, no float loss)
//   SHORT_DATE_TIME/EXT_DATE_TIME -> TEXT (canonical ISO, NULL if unrenderable)
//   GUID                          -> TEXT (canonical lowercase {..} form)
//   TEXT/MEMO                     -> TEXT (NULL vs empty preserved)
//   BINARY/OLE/BIG_BINARY         -> BLOB (raw bytes)
//   COMPLEX_TYPE                  -> TEXT (unreachable: decode rejects it)
static const char* sqlite_affinity(std::uint16_t type) {
    switch (type) {
        case 0x01: case 0x02: case 0x03: case 0x04: case 0x13: return "INTEGER";
        case 0x06: case 0x07: return "REAL";
        case 0x09: case 0x0B: case 0x11: return "BLOB";
        default: return "TEXT";
    }
}

static bool sqlite_bind_value(sqlite3_stmt* stmt, int idx, const jet4::Value& v,
                              const jet4::ColumnDef& col) {
    if (std::holds_alternative<std::monostate>(v)) {
        return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
    }
    const std::uint16_t type = col.type;
    if (type == 0x05) { // MONEY exact decimal text
        const auto* p = std::get_if<jet4::Money>(&v);
        if (p == nullptr) return false;
        const std::string s = jet4::money_decimal(*p);
        return sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT) == SQLITE_OK;
    }
    if (type == 0x10) { // NUMERIC exact decimal text
        const auto* p = std::get_if<jet4::Numeric>(&v);
        if (p == nullptr) return false;
        const std::string s = jet4::numeric_decimal(*p);
        return sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT) == SQLITE_OK;
    }
    if (type == 0x08) {
        const auto* p = std::get_if<jet4::DateTime>(&v);
        if (p == nullptr) return false;
        const std::string s = jet4::format_ole_datetime(p->ole);
        if (s.empty()) return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
        return sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT) == SQLITE_OK;
    }
    if (type == 0x14) {
        const auto* p = std::get_if<jet4::ExtDateTime>(&v);
        if (p == nullptr) return false;
        const std::string s = jet4::format_ext_datetime(*p);
        if (s.empty()) return sqlite3_bind_null(stmt, idx) == SQLITE_OK;
        return sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT) == SQLITE_OK;
    }
    if (type == 0x0F) {
        const auto* p = std::get_if<jet4::Guid>(&v);
        if (p == nullptr) return false;
        const std::string s = guid_string(*p);
        return sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT) == SQLITE_OK;
    }
    if (const auto* p = std::get_if<bool>(&v))
        return sqlite3_bind_int64(stmt, idx, *p ? 1 : 0) == SQLITE_OK;
    if (const auto* p = std::get_if<std::uint8_t>(&v))
        return sqlite3_bind_int64(stmt, idx, *p) == SQLITE_OK;
    if (const auto* p = std::get_if<std::int16_t>(&v))
        return sqlite3_bind_int64(stmt, idx, *p) == SQLITE_OK;
    if (const auto* p = std::get_if<std::int32_t>(&v))
        return sqlite3_bind_int64(stmt, idx, *p) == SQLITE_OK;
    if (const auto* p = std::get_if<std::int64_t>(&v))
        return sqlite3_bind_int64(stmt, idx, *p) == SQLITE_OK;
    if (const auto* p = std::get_if<float>(&v))
        return sqlite3_bind_double(stmt, idx, static_cast<double>(*p)) == SQLITE_OK;
    if (const auto* p = std::get_if<double>(&v))
        return sqlite3_bind_double(stmt, idx, *p) == SQLITE_OK;
    if (const auto* p = std::get_if<std::string>(&v))
        return sqlite3_bind_text(stmt, idx, p->data(), static_cast<int>(p->size()), SQLITE_TRANSIENT) == SQLITE_OK;
    if (const auto* p = std::get_if<std::vector<std::uint8_t>>(&v))
        return sqlite3_bind_blob(stmt, idx, p->data(), static_cast<int>(p->size()), SQLITE_TRANSIENT) == SQLITE_OK;
    return false;
}

// Jet -> SQLite import: validates the Jet file first (Full), then streams
// every selected table through a cursor into a single SQLite transaction.
static int cmd_import(App& app) {
    if (app.opt.file.empty() || app.opt.sqlite.empty()) {
        std::cerr << "import needs --file and --sqlite\n";
        return 2;
    }
    {
        auto rep = jet4::Validator::validate(app.opt.file, jet4::Check::Full);
        if (!rep.ok()) {
            std::cerr << "import: source failed validation (" << rep.issues.size() << " issues)\n";
            for (const auto& is : rep.issues) {
                if (is.severity == jet4::Severity::Error || is.severity == jet4::Severity::Fatal)
                    std::cerr << "  " << is.code << " page=" << is.page << " " << is.detail << "\n";
            }
            return 1;
        }
    }
    jet4::OpenOptions open_opts;
    open_opts.read_only = true;
    open_opts.paged = app.opt.paged;
    open_opts.cache_pages = app.opt.cache_pages;
    auto db = jet4::Database::open(app.opt.file, open_opts);
    if (!db.ok()) {
        std::cerr << "import open: " << db.status().message() << "\n";
        return 1;
    }
    std::vector<std::string> tables;
    if (!app.selected.empty()) tables.assign(app.selected.begin(), app.selected.end());
    else tables = list_user_tables(db.value());

    sqlite3* sq = nullptr;
    if (sqlite3_open_v2(app.opt.sqlite.c_str(), &sq,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        std::cerr << "import: cannot open sqlite: " << (sq ? sqlite3_errmsg(sq) : "?") << "\n";
        if (sq) sqlite3_close(sq);
        return 1;
    }
    auto sq_exec = [&](const std::string& sql) -> bool {
        char* err = nullptr;
        const int rc = sqlite3_exec(sq, sql.c_str(), nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            std::cerr << "import sqlite: " << (err ? err : sqlite3_errmsg(sq)) << "\n";
            sqlite3_free(err);
            return false;
        }
        return true;
    };
    bool ok = sq_exec("BEGIN IMMEDIATE");
    std::uint64_t total_rows = 0;
    for (const auto& name : tables) {
        if (!ok) break;
        auto t = db.value().table(name);
        if (!t.ok()) {
            std::cerr << "import table " << name << ": " << t.status().message() << "\n";
            ok = false;
            break;
        }
        const auto& def = t.value().def;
        if (app.opt.import_replace)
            ok = sq_exec("DROP TABLE IF EXISTS " + sqlite_quote_ident(name));
        if (!ok) break;
        std::string create_sql = "CREATE TABLE " + sqlite_quote_ident(name) + " (";
        for (std::size_t i = 0; i < def.columns.size(); ++i) {
            if (i) create_sql += ", ";
            create_sql += sqlite_quote_ident(def.columns[i].name) + " " +
                          sqlite_affinity(def.columns[i].type);
        }
        create_sql += ")";
        ok = sq_exec(create_sql);
        if (!ok) break;
        std::string insert_sql = "INSERT INTO " + sqlite_quote_ident(name) + " VALUES (";
        for (std::size_t i = 0; i < def.columns.size(); ++i) {
            if (i) insert_sql += ", ";
            insert_sql += "?";
        }
        insert_sql += ")";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(sq, insert_sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << "import prepare " << name << ": " << sqlite3_errmsg(sq) << "\n";
            ok = false;
            break;
        }
        jet4::TableCursor cur(t.value(), jet4::ScanOptions{});
        jet4::Row row;
        std::size_t nrows = 0;
        while (ok) {
            auto n = cur.next(row);
            if (!n.ok()) {
                std::cerr << "import scan " << name << ": " << n.status().message() << "\n";
                ok = false;
                break;
            }
            if (!n.value()) break;
            jet4::RowView view(row, def);
            for (std::size_t i = 0; i < def.columns.size(); ++i) {
                if (!sqlite_bind_value(stmt, static_cast<int>(i) + 1,
                                       view.value(def.columns[i].column_number),
                                       def.columns[i])) {
                    std::cerr << "import bind " << name << "." << def.columns[i].name << " failed\n";
                    ok = false;
                    break;
                }
            }
            if (!ok) break;
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                std::cerr << "import insert " << name << ": " << sqlite3_errmsg(sq) << "\n";
                ok = false;
                break;
            }
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            ++nrows;
        }
        sqlite3_finalize(stmt);
        if (ok) {
            std::cout << "IMPORT " << name << " rows=" << nrows << "\n";
            total_rows += nrows;
        }
    }
    if (ok) ok = sq_exec("COMMIT");
    else (void)sq_exec("ROLLBACK");
    sqlite3_close(sq);
    if (!ok) return 1;
    std::cout << "import tables=" << tables.size() << " rows=" << total_rows << "\n";
    return 0;
}

// Streaming scan: consumes rows one at a time and prints only counts and the
// ScanReport.  This is the bounded-memory import path (no row vector).
static int cmd_scan(App& app) {
    if (app.opt.file.empty()) {
        std::cerr << "scan needs --file\n";
        return 2;
    }
    jet4::OpenOptions open_opts;
    open_opts.read_only = true;
    open_opts.paged = app.opt.paged;
    open_opts.cache_pages = app.opt.cache_pages;
    auto db = jet4::Database::open(app.opt.file, open_opts);
    if (!db.ok()) {
        std::cerr << "open: " << db.status().message() << "\n";
        return 1;
    }
    std::vector<std::string> tables;
    if (!app.selected.empty()) {
        tables.assign(app.selected.begin(), app.selected.end());
    } else {
        tables = list_user_tables(db.value());
    }
    if (tables.empty()) {
        std::cerr << "scan: no user tables found\n";
        return 1;
    }

    std::ofstream rout;
    std::ostream* ros = &std::cout;
    if (!app.opt.report.empty()) {
        rout.open(app.opt.report, std::ios::binary | std::ios::trunc);
        if (!rout) {
            std::cerr << "cannot open report: " << app.opt.report << "\n";
            return 1;
        }
        ros = &rout;
    } else {
        *ros << "table\trows\tdeleted\toverflow\tdecode_failed\n";
    }

    bool ok = true;
    for (const auto& name : tables) {
        auto t = db.value().table(name);
        if (!t.ok()) {
            std::cerr << "table " << name << ": " << t.status().message() << "\n";
            return 1;
        }
        jet4::TableCursor cur = t.value().cursor(jet4::ScanOptions{});
        jet4::Row row;
        std::size_t n = 0;
        while (true) {
            auto r = cur.next(row);
            if (!r.ok()) {
                std::cerr << "scan " << name << ": " << r.status().message() << "\n";
                ok = false;
                break;
            }
            if (!r.value()) break;
            ++n;
        }
        const auto& rep = cur.report();
        if (app.opt.report.empty()) {
            *ros << canonical_escape(name) << '\t' << n << '\t'
                 << rep.deleted_rows << '\t' << rep.overflow_followed << '\t'
                 << rep.decode_failed << '\n';
        } else {
            write_scan_report(*ros, name, rep);
        }
        if (rep.first_error) {
            std::cerr << name << ": " << rep.first_error->message()
                      << " (page " << rep.first_error->context().page
                      << ", row " << rep.first_error->context().row << ")\n";
            ok = false;
        }
    }
    return ok ? 0 : 1;
}

static int cmd_verify(App& app) {
    if (app.opt.out.empty()) {
        std::cerr << "verify needs --out\n";
        return 2;
    }
    if (!open_sqlite(app)) return 1;
    auto db = jet4::Database::open(app.opt.out);
    if (!db.ok()) { std::cerr << "open export: " << db.status().message() << "\n"; return 1; }

    std::optional<jet4::Database> ref;
    if (!app.opt.reference.empty()) {
        auto r = jet4::Database::open(app.opt.reference);
        if (!r.ok()) { std::cerr << "open reference: " << r.status().message() << "\n"; return 1; }
        ref = std::move(r.value());
    }

    auto plans = build_plans(app, db.value());
    std::cout << "table\tjet_rows\tref_rows\texpected\tdigest_match\tcolumns\n";
    int problems = 0;
    for (const auto& p : plans) {
        auto t = db.value().table(p.jet_table);
        if (!t.ok()) { std::cout << p.jet_table << "\tMISSING\n"; ++problems; continue; }
        auto rows = t.value().scan_rows();
        std::size_t jn = rows.ok() ? rows.value().size() : 0;
        std::size_t expected = 0;
        {
            std::string err;
            auto src = app.sqlite.rows(p.erp_table, err);
            if (!err.empty()) { std::cerr << "sqlite " << p.erp_table << ": " << err << "\n"; ++problems; }
            expected = src.size();
        }
        std::set<std::string> cols;
        for (const auto& c : p.columns) cols.insert(c.jet_name);
        std::uint64_t jh = table_digest(t.value(), cols);
        bool digest_ok = true;
        std::size_t rn = 0;
        if (ref) {
            auto rt = ref->table(p.jet_table);
            if (rt.ok()) {
                auto rr = rt.value().scan_rows();
                rn = rr.ok() ? rr.value().size() : 0;
                std::uint64_t rh = table_digest(rt.value(), cols);
                digest_ok = (jh == rh);
            }
        }
        bool count_ok = (jn == expected);
        if (!count_ok || !digest_ok) ++problems;
        std::cout << p.jet_table << "\t" << jn << "\t" << (ref ? std::to_string(rn) : "-")
                  << "\t" << expected << "\t"
                  << (ref ? (digest_ok ? "yes" : "NO") : "-") << "\t" << cols.size() << "\n";
        if (app.opt.verbose && ref && !digest_ok) {
            auto rt = ref->table(p.jet_table);
            if (rt.ok()) {
                std::vector<std::string> names;
                for (const auto& c : p.columns) names.push_back(c.jet_name);
                report_column_diffs(t.value(), rt.value(), names);
            }
        }
    }

    // Special tables: expected cardinality is row-specific.
    struct SpecialExpected { const char* table; const char* erp; };
    for (const auto& name : special_plan_tables(app)) {
        auto t = db.value().table(name);
        if (!t.ok()) { std::cout << name << "\tMISSING\n"; ++problems; continue; }
        auto rows = t.value().scan_rows();
        std::size_t jn = rows.ok() ? rows.value().size() : 0;
        std::string erp = name == "Transactions" ? "transactions"
                        : name == "MillingVouchers" ? "manufacturing_voucher_items"
                        : "tds_vouchers";
        std::size_t expected = 0;
        {
            std::string err;
            auto src = app.sqlite.rows(erp, err);
            expected = src.size();
        }
        bool compared = false;
        std::size_t rn = 0;
        bool digest_ok = true;
        if (ref) {
            auto rt = ref->table(name);
            if (rt.ok()) {
                compared = true;
                std::uint64_t jh = table_digest(t.value(), {});
                std::uint64_t rh = table_digest(rt.value(), {});
                digest_ok = (jh == rh);
                auto rr = rt.value().scan_rows();
                if (rr.ok()) rn = rr.value().size();
            }
        }
        bool ok = (jn == expected) && (!compared || (jn == rn && digest_ok));
        if (!ok) ++problems;
        std::cout << name << "\t" << jn << "\t" << (compared ? std::to_string(rn) : "-")
                  << "\t" << expected << "\t"
                  << (compared ? (digest_ok ? "yes" : "NO") : "-") << "\tall\n";
        if (app.opt.verbose && compared && !digest_ok) {
            std::vector<std::string> names;
            auto rt = ref->table(name);
            if (rt.ok()) {
                for (const auto& c : rt.value().def.columns) names.push_back(c.name);
                report_column_diffs(t.value(), rt.value(), names);
            }
        }
    }
    std::cout << (problems ? "verify: ISSUES" : "verify: ok") << " (" << problems << ")\n";
    return problems ? 1 : 0;
}

int main(int argc, char** argv) {
    std::string cmd;
    App app;
    if (!parse_args(argc, argv, app.opt, cmd)) { usage(); return 2; }
    if (!app.opt.tables.empty()) {
        for (auto s : split(app.opt.tables, ',')) {
            s = trim(s);
            if (!s.empty()) app.selected.insert(s);
        }
    }
    // `dump` reads a Jet file directly and is intentionally independent of
    // schema_mapping.json / SQLite so it can serve as the Phase 0 oracle.
    if (cmd == "import") return cmd_import(app);
    if (cmd == "check") return cmd_check(app);
    if (cmd == "repair") return cmd_repair(app);
    if (cmd == "dump") return cmd_dump(app);
    if (cmd == "scan") return cmd_scan(app);
    if (cmd == "schema") return cmd_schema(app);
    std::string err;
    if (!load_mapping(app.opt.mapping, app.mapping, err)) {
        std::cerr << err << "\n";
        return 1;
    }
    int rc = 2;
    if (cmd == "inspect") rc = cmd_inspect(app);
    else if (cmd == "export") rc = cmd_export(app);
    else if (cmd == "insert") rc = cmd_insert(app);
    else if (cmd == "verify") rc = cmd_verify(app);
    else { usage(); return 2; }
    for (const auto& w : app.warnings) std::cerr << "warning: " << w << "\n";
    return rc;
}

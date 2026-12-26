// Phase 4: index cursor, seeks and index audit.
//
// Entry order is the on-disk byte order of the encoded key followed by the
// rowid (page,row) — exactly Jackcess IndexData.Entry.compareTo.  All
// searches are binary searches over a snapshot of the walked entries taken
// at open; a tree that is not strictly sorted in that order is rejected at
// open rather than searched approximately.

#include "jet4/index.h"
#include "jet4/index_key.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

namespace jet4 {
namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool iequals(const std::string& a, const std::string& b) {
    return lower_ascii(a) == lower_ascii(b);
}

bool ascii_iequals(const std::string& a, const std::string& b) {
    return iequals(a, b);
}

int cmp_entry(const std::vector<std::uint8_t>& k1, std::uint32_t p1, std::uint32_t r1,
              const std::vector<std::uint8_t>& k2, std::uint32_t p2, std::uint32_t r2) {
    if (k1 != k2) return k1 < k2 ? -1 : 1;
    if (p1 != p2) return p1 < p2 ? -1 : 1;
    if (r1 != r2) return r1 < r2 ? -1 : 1;
    return 0;
}

int cmp_entry(const IndexEntry& a, const IndexEntry& b) {
    return cmp_entry(a.key, a.data_page, a.data_row, b.key, b.data_page, b.data_row);
}

const IndexDef* find_index(const Table& table, const std::string& name) {
    for (const auto& idx : table.def.indexes)
        if (iequals(idx.name, name)) return &idx;
    return nullptr;
}

// Build the column-number-addressed value vector encode_index_key expects
// from prefix values supplied in index-column order.
std::vector<Value> to_full_row(const IndexDef& index,
                               const std::vector<Value>& prefix_values) {
    std::uint16_t max_col = 0;
    for (std::uint16_t c : index.column_numbers) max_col = std::max(max_col, c);
    std::vector<Value> full(static_cast<std::size_t>(max_col) + 1, std::monostate{});
    for (std::size_t i = 0; i < prefix_values.size() && i < index.column_numbers.size(); ++i)
        full[index.column_numbers[i]] = prefix_values[i];
    return full;
}

// Encoded bytes of just the provided prefix columns (truncated at 510
// exactly like a full key).  For matching, keys longer than the kept
// 508-byte prefix are compared on those 508 bytes plus a semantic check.
Result<std::vector<std::uint8_t>> provided_bytes(const Table& table,
                                                 const IndexDef& index,
                                                 const std::vector<Value>& prefix_values) {
    IndexDef sub = index;
    sub.column_numbers.resize(prefix_values.size());
    sub.descending.resize(prefix_values.size());
    auto full = to_full_row(index, prefix_values);
    return encode_index_key(table.def, sub, full);
}

bool match_prefix(const std::vector<std::uint8_t>& entry_key,
                  const std::vector<std::uint8_t>& provided) {
    const std::size_t n = provided.size() >= 510 ? 508 : provided.size();
    if (entry_key.size() < n) return false;
    return std::equal(provided.begin(), provided.begin() + static_cast<std::ptrdiff_t>(n),
                      entry_key.begin());
}

bool semantic_equal(const Value& a, const Value& b, bool text_case_insensitive = false) {
    if (a.index() != b.index()) {
        // Tolerate integral width and DOUBLE/DATE representation differences,
        // the way Jackcess converts search values to the column type.
        auto as_int = [](const Value& v, std::int64_t& out) -> bool {
            if (const auto* p = std::get_if<std::uint8_t>(&v)) { out = *p; return true; }
            if (const auto* p = std::get_if<std::int16_t>(&v)) { out = *p; return true; }
            if (const auto* p = std::get_if<std::int32_t>(&v)) { out = *p; return true; }
            if (const auto* p = std::get_if<std::int64_t>(&v)) { out = *p; return true; }
            return false;
        };
        std::int64_t ia = 0, ib = 0;
        if (as_int(a, ia) && as_int(b, ib)) return ia == ib;
        auto as_double = [](const Value& v, double& out) -> bool {
            if (const auto* p = std::get_if<double>(&v)) { out = *p; return true; }
            if (const auto* p = std::get_if<DateTime>(&v)) { out = p->ole; return true; }
            return false;
        };
        double da = 0, db = 0;
        if (as_double(a, da) && as_double(b, db))
            return da == db || (std::isnan(da) && std::isnan(db));
        return false;
    }
    if (std::holds_alternative<std::monostate>(a)) return true;
    if (const auto* p = std::get_if<bool>(&a)) return *p == std::get<bool>(b);
    if (const auto* p = std::get_if<std::uint8_t>(&a)) return *p == std::get<std::uint8_t>(b);
    if (const auto* p = std::get_if<std::int16_t>(&a)) return *p == std::get<std::int16_t>(b);
    if (const auto* p = std::get_if<std::int32_t>(&a)) return *p == std::get<std::int32_t>(b);
    if (const auto* p = std::get_if<std::int64_t>(&a)) return *p == std::get<std::int64_t>(b);
    if (const auto* p = std::get_if<Money>(&a)) return p->scaled == std::get<Money>(b).scaled;
    if (const auto* p = std::get_if<Numeric>(&a)) return numeric_equal(*p, std::get<Numeric>(b));
    if (const auto* p = std::get_if<float>(&a)) {
        float q = std::get<float>(b);
        return *p == q || (std::isnan(*p) && std::isnan(q));
    }
    if (const auto* p = std::get_if<double>(&a)) {
        double q = std::get<double>(b);
        return *p == q || (std::isnan(*p) && std::isnan(q));
    }
    if (const auto* p = std::get_if<std::vector<std::uint8_t>>(&a))
        return *p == std::get<std::vector<std::uint8_t>>(b);
    if (const auto* p = std::get_if<std::string>(&a)) {
        const std::string& q = std::get<std::string>(b);
        return *p == q || (text_case_insensitive && ascii_iequals(*p, q));
    }
    if (const auto* p = std::get_if<Guid>(&a))
        return std::memcmp(p->b, std::get<Guid>(b).b, 16) == 0;
    if (const auto* p = std::get_if<DateTime>(&a)) {
        double q = std::get<DateTime>(b).ole;
        return p->ole == q || (std::isnan(p->ole) && std::isnan(q));
    }
    if (const auto* p = std::get_if<ExtDateTime>(&a)) {
        const auto& q = std::get<ExtDateTime>(b);
        return p->days == q.days && p->seconds == q.seconds && p->nanos == q.nanos;
    }
    return false;
}

std::size_t lower_bound_entry(const std::vector<IndexEntry>& entries,
                              std::size_t lo, std::size_t hi,
                              const std::vector<std::uint8_t>& key,
                              std::uint32_t page, std::uint32_t row) {
    std::size_t a = lo, b = hi;
    while (a < b) {
        std::size_t mid = a + (b - a) / 2;
        if (cmp_entry(entries[mid].key, entries[mid].data_page, entries[mid].data_row,
                      key, page, row) < 0)
            a = mid + 1;
        else
            b = mid;
    }
    return a;
}

std::size_t upper_bound_entry(const std::vector<IndexEntry>& entries,
                              std::size_t lo, std::size_t hi,
                              const std::vector<std::uint8_t>& key,
                              std::uint32_t page, std::uint32_t row) {
    std::size_t a = lo, b = hi;
    while (a < b) {
        std::size_t mid = a + (b - a) / 2;
        if (cmp_entry(entries[mid].key, entries[mid].data_page, entries[mid].data_row,
                      key, page, row) <= 0)
            a = mid + 1;
        else
            b = mid;
    }
    return a;
}

constexpr std::uint32_t kLastPage = 0xFFFFFFFFu;
constexpr std::uint32_t kLastRow = 0xFFu;

Status validate_prefix(const IndexDef& index, const std::vector<Value>& values,
                       const char* what);

// --- tree descent (find_first without collecting the whole index) ---------
struct NodeSeparator {
    std::vector<std::uint8_t> key;
    std::uint32_t max_page = 0;
    std::uint8_t max_row = 0;
    std::uint32_t child = 0;
};

std::vector<IndexEntry> parse_leaf_entries_local(const Page& page,
                                                 const IndexPageInfo& info) {
    std::vector<std::size_t> ends;
    for (std::size_t bi = 0; bi < 453; ++bi) {
        std::uint8_t b = page.data[27 + bi];
        if (b == 0) continue;
        for (int bit = 0; bit < 8; ++bit)
            if (b & (1 << bit)) ends.push_back(bi * 8 + bit);
    }
    std::vector<std::vector<std::uint8_t>> raw;
    std::size_t last = 0;
    for (std::size_t e : ends) {
        raw.emplace_back(page.data.begin() + 480 + last, page.data.begin() + 480 + e);
        last = e;
    }
    std::vector<std::uint8_t> prefix;
    if (!raw.empty() && info.prefix_len > 0 && raw[0].size() >= info.prefix_len)
        prefix.assign(raw[0].begin(), raw[0].begin() + info.prefix_len);
    std::vector<IndexEntry> out;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::vector<std::uint8_t> full = raw[i];
        if (i > 0) full.insert(full.begin(), prefix.begin(), prefix.end());
        if (full.size() < 4) continue;
        const std::size_t keylen = full.size() - 4;
        IndexEntry entry;
        entry.key.assign(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(keylen));
        entry.data_page = (static_cast<std::uint32_t>(full[keylen]) << 16) |
                          (static_cast<std::uint32_t>(full[keylen + 1]) << 8) |
                          static_cast<std::uint32_t>(full[keylen + 2]);
        entry.data_row = full[keylen + 3];
        out.push_back(std::move(entry));
    }
    return out;
}

Result<std::vector<NodeSeparator>> parse_node_separators(const Page& page,
                                                         const IndexPageInfo& info) {
    std::vector<std::size_t> ends;
    for (std::size_t bi = 0; bi < 453; ++bi) {
        std::uint8_t b = page.data[27 + bi];
        if (b == 0) continue;
        for (int bit = 0; bit < 8; ++bit)
            if (b & (1 << bit)) ends.push_back(bi * 8 + bit);
    }
    std::vector<std::vector<std::uint8_t>> raw;
    std::size_t last = 0;
    for (std::size_t e : ends) {
        raw.emplace_back(page.data.begin() + 480 + last, page.data.begin() + 480 + e);
        last = e;
    }
    std::vector<std::uint8_t> prefix;
    if (!raw.empty() && info.prefix_len > 0 && raw[0].size() >= info.prefix_len)
        prefix.assign(raw[0].begin(), raw[0].begin() + info.prefix_len);
    std::vector<NodeSeparator> out;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::vector<std::uint8_t> full = raw[i];
        if (i > 0) full.insert(full.begin(), prefix.begin(), prefix.end());
        if (full.size() < 8)
            return Status(ErrorCode::CorruptFile, "index node entry too short");
        const std::size_t keylen = full.size() - 8;
        NodeSeparator sep;
        sep.key.assign(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(keylen));
        sep.max_page = (static_cast<std::uint32_t>(full[keylen]) << 16) |
                       (static_cast<std::uint32_t>(full[keylen + 1]) << 8) |
                       static_cast<std::uint32_t>(full[keylen + 2]);
        sep.max_row = full[keylen + 3];
        sep.child = (static_cast<std::uint32_t>(full[keylen + 4]) << 24) |
                    (static_cast<std::uint32_t>(full[keylen + 5]) << 16) |
                    (static_cast<std::uint32_t>(full[keylen + 6]) << 8) |
                    static_cast<std::uint32_t>(full[keylen + 7]);
        out.push_back(std::move(sep));
    }
    return out;
}

// Descend the B-tree to the leaf that would hold search_key (separators are
// per-child maxima in (key,rowid) order; the tail child holds the rest).
Result<std::pair<std::uint32_t, std::vector<IndexEntry>>> descend_to_leaf(
        const Table& table, const IndexDef& index,
        const std::vector<std::uint8_t>& search_key) {
    std::uint32_t cur = index.root_page;
    std::set<std::uint32_t> visited;
    for (int depth = 0; depth <= 128; ++depth) {
        if (cur == 0 || !visited.insert(cur).second)
            return Status(ErrorCode::CorruptFile, "index descent cycle");
        Page pg = table.read_page(cur);
        auto info_r = parse_index_page(pg);
        if (!info_r.ok()) return info_r.status();
        const IndexPageInfo& info = info_r.value();
        if (info.tdef_page != table.def.tdef_page)
            return Status(ErrorCode::CorruptFile, "index tdef mismatch");
        if (info.type == 0x04)
            return std::make_pair(cur, parse_leaf_entries_local(pg, info));
        auto seps_r = parse_node_separators(pg, info);
        if (!seps_r.ok()) return seps_r.status();
        std::uint32_t next = info.child_tail_page;
        for (const auto& sep : seps_r.value()) {
            if (cmp_entry(search_key, 0, 0, sep.key, sep.max_page, sep.max_row) <= 0) {
                next = sep.child;
                break;
            }
        }
        if (next == 0)
            return Status(ErrorCode::CorruptFile, "index node has no tail child");
        cur = next;
    }
    return Status(ErrorCode::CorruptFile, "index tree too deep");
}

Result<bool> find_first_in_tree(const Table& table, const IndexDef& index,
                                const std::vector<Value>& prefix_values, Row& out) {
    auto vst = validate_prefix(index, prefix_values, "find_first key");
    if (!vst.ok()) return vst;
    auto pb_r = provided_bytes(table, index, prefix_values);
    if (!pb_r.ok()) return pb_r.status();
    const std::vector<std::uint8_t>& pb = pb_r.value();
    const bool truncated = pb.size() >= 510;
    const std::vector<std::uint8_t> search_key =
        truncated ? std::vector<std::uint8_t>(pb.begin(), pb.begin() + 508) : pb;
    auto leaf_r = descend_to_leaf(table, index, search_key);
    if (!leaf_r.ok()) return leaf_r.status();
    std::uint32_t page_no = leaf_r.value().first;
    std::vector<IndexEntry> entries = std::move(leaf_r.value().second);
    std::size_t examined = 0;
    while (true) {
        std::size_t i = lower_bound_entry(entries, 0, entries.size(), search_key, 0, 0);
        for (; i < entries.size(); ++i) {
            if (++examined > (1u << 20)) return false;
            if (!match_prefix(entries[i].key, pb)) return false;
            auto decoded = table.read_row(RowId{entries[i].data_page, entries[i].data_row});
            if (!decoded.ok()) {
                if (decoded.status().code() == ErrorCode::NotFound) continue;
                return decoded.status();
            }
            bool matches = true;
            for (std::size_t ci = 0; ci < prefix_values.size(); ++ci) {
                const std::uint16_t colnum = index.column_numbers[ci];
                const Value rowval = colnum < decoded.value().values.size()
                    ? decoded.value().values[colnum] : Value{std::monostate{}};
                if (!semantic_equal(prefix_values[ci], rowval, index.unique)) {
                    matches = false;
                    break;
                }
            }
            if (!matches && !truncated) return false;
            if (!matches) continue;
            out = std::move(decoded.value());
            return true;
        }
        Page pg = table.read_page(page_no);
        auto info_r = parse_index_page(pg);
        if (!info_r.ok()) return info_r.status();
        const std::uint32_t next = info_r.value().next_page;
        if (next == 0) return false;
        Page npg = table.read_page(next);
        auto ninfo_r = parse_index_page(npg);
        if (!ninfo_r.ok()) return ninfo_r.status();
        if (ninfo_r.value().tdef_page != table.def.tdef_page)
            return Status(ErrorCode::CorruptFile, "index tdef mismatch");
        page_no = next;
        entries = parse_leaf_entries_local(npg, ninfo_r.value());
    }
}

Status validate_prefix(const IndexDef& index, const std::vector<Value>& values,
                       const char* what) {
    if (values.empty() || values.size() > index.column_numbers.size())
        return Status(ErrorCode::InvalidArgument,
                      std::string(what) + " must provide 1..index_columns values");
    return Status::Ok();
}

} // namespace

Result<IndexCursor> IndexCursor::open(Table table, const IndexDef& index) {
    IndexCursor cur;
    cur.table_ = std::move(table);
    cur.index_ = index;
    auto entries = collect_index_entries(index.root_page, cur.table_.read_page,
                                         cur.table_.def.tdef_page);
    if (!entries.ok()) return entries.status();
    cur.entries_ = std::move(entries.value());
    for (std::size_t i = 1; i < cur.entries_.size(); ++i) {
        if (cmp_entry(cur.entries_[i - 1], cur.entries_[i]) >= 0)
            return Status(ErrorCode::CorruptFile, "index entries out of order");
    }
    cur.lo_ = 0;
    cur.hi_ = cur.entries_.size();
    cur.pos_ = 0;
    return cur;
}

Result<IndexCursor> IndexCursor::open(Table table, const std::string& index_name) {
    const IndexDef* idx = find_index(table, index_name);
    if (idx == nullptr)
        return Status(ErrorCode::NotFound, "index not found: " + index_name);
    return open(std::move(table), *idx);
}

Result<IndexCursor> IndexCursor::open_range(
        Table table, const IndexDef& index,
        const std::optional<std::vector<Value>>& start, bool start_inclusive,
        const std::optional<std::vector<Value>>& end, bool end_inclusive) {
    auto cur_r = open(std::move(table), index);
    if (!cur_r.ok()) return cur_r.status();
    IndexCursor cur = std::move(cur_r.value());
    std::size_t lo = 0, hi = cur.entries_.size();

    if (start.has_value()) {
        auto vst = validate_prefix(index, *start, "range start");
        if (!vst.ok()) return vst;
        if (start->size() == index.column_numbers.size()) {
            auto full = to_full_row(index, *start);
            auto k = encode_index_key(cur.table_.def, index, full);
            if (!k.ok()) return k.status();
            lo = start_inclusive
                ? lower_bound_entry(cur.entries_, 0, cur.entries_.size(), k.value(), 0, 0)
                : upper_bound_entry(cur.entries_, 0, cur.entries_.size(), k.value(), kLastPage, kLastRow);
        } else {
            auto pb = provided_bytes(cur.table_, index, *start);
            if (!pb.ok()) return pb.status();
            std::size_t from = lower_bound_entry(cur.entries_, 0, cur.entries_.size(),
                                                 pb.value(), 0, 0);
            if (!start_inclusive) {
                while (from < cur.entries_.size() &&
                       match_prefix(cur.entries_[from].key, pb.value()))
                    ++from;
            }
            lo = from;
        }
    }
    if (end.has_value()) {
        auto vst = validate_prefix(index, *end, "range end");
        if (!vst.ok()) return vst;
        if (end->size() == index.column_numbers.size()) {
            auto full = to_full_row(index, *end);
            auto k = encode_index_key(cur.table_.def, index, full);
            if (!k.ok()) return k.status();
            hi = end_inclusive
                ? upper_bound_entry(cur.entries_, 0, cur.entries_.size(), k.value(), kLastPage, kLastRow)
                : lower_bound_entry(cur.entries_, 0, cur.entries_.size(), k.value(), 0, 0);
        } else {
            auto pb = provided_bytes(cur.table_, index, *end);
            if (!pb.ok()) return pb.status();
            std::size_t to = lower_bound_entry(cur.entries_, 0, cur.entries_.size(),
                                               pb.value(), 0, 0);
            if (end_inclusive) {
                while (to < cur.entries_.size() &&
                       match_prefix(cur.entries_[to].key, pb.value()))
                    ++to;
            }
            hi = to;
        }
    }
    if (hi < lo) hi = lo;
    cur.lo_ = lo;
    cur.hi_ = hi;
    cur.pos_ = lo;
    return cur;
}

Result<bool> IndexCursor::decode_entry(const IndexEntry& entry, Row& out) const {
    auto r = table_.read_row(RowId{entry.data_page, entry.data_row});
    if (!r.ok()) {
        if (r.status().code() == ErrorCode::NotFound) return false;
        return r.status();
    }
    out = std::move(r.value());
    return true;
}

Result<bool> IndexCursor::next(Row& out) {
    while (pos_ < hi_) {
        const IndexEntry& e = entries_[pos_++];
        auto d = decode_entry(e, out);
        if (!d.ok()) return d.status();
        if (d.value()) return true;
        ++skipped_;
    }
    return false;
}

Result<bool> IndexCursor::prev(Row& out) {
    while (pos_ > lo_) {
        const IndexEntry& e = entries_[--pos_];
        auto d = decode_entry(e, out);
        if (!d.ok()) return d.status();
        if (d.value()) return true;
        ++skipped_;
    }
    return false;
}

void IndexCursor::reset_forward() { pos_ = lo_; }
void IndexCursor::reset_backward() { pos_ = hi_; }

Result<bool> IndexCursor::find_first(const std::vector<Value>& prefix_values, Row& out) {
    auto vst = validate_prefix(index_, prefix_values, "find_first key");
    if (!vst.ok()) return vst;
    auto pb_r = provided_bytes(table_, index_, prefix_values);
    if (!pb_r.ok()) return pb_r.status();
    const std::vector<std::uint8_t>& pb = pb_r.value();
    const bool truncated = pb.size() >= 510;
    const std::vector<std::uint8_t> search_key =
        truncated ? std::vector<std::uint8_t>(pb.begin(), pb.begin() + 508) : pb;
    const std::size_t saved = pos_;
    std::size_t i = lower_bound_entry(entries_, lo_, hi_, search_key, 0, 0);
    // Jackcess findFirstRowByEntry semantics (IndexCursorImpl): binary-search
    // to the first entry >= the search key, then apply the column matcher to
    // that ONE row.  The default matcher is exact equality, except on unique
    // indexes where text compares case-insensitively.  Encoded keys fold
    // case and trailing spaces, so a byte-prefix hit can still fail the
    // matcher (e.g. searching "a " lands on "a") — that is a miss, matching
    // Jackcess.  The only deviation: for >=510-byte truncated keys we keep
    // scanning entries sharing the kept 508-byte prefix for a semantic
    // match, where Jackcess's single landing row may be a digest collision.
    while (i < hi_ && match_prefix(entries_[i].key, pb)) {
        Row row;
        auto d = decode_entry(entries_[i], row);
        if (!d.ok()) { pos_ = saved; return d.status(); }
        if (!d.value()) { ++skipped_; ++i; continue; }
        bool matches = true;
        for (std::size_t ci = 0; ci < prefix_values.size(); ++ci) {
            std::uint16_t colnum = index_.column_numbers[ci];
            const Value rowval = colnum < row.values.size()
                ? row.values[colnum] : Value{std::monostate{}};
            if (!semantic_equal(prefix_values[ci], rowval, index_.unique)) {
                matches = false; break;
            }
        }
        if (!matches && !truncated) break;
        if (!matches) { ++i; continue; }
        out = std::move(row);
        pos_ = i + 1;
        return true;
    }
    pos_ = saved;
    return false;
}

Result<IndexCursor> Table::index_cursor(const std::string& index_name) const {
    const IndexDef* idx = find_index(*this, index_name);
    if (idx == nullptr)
        return Status(ErrorCode::NotFound, "index not found: " + index_name);
    return IndexCursor::open(*this, *idx);
}

Result<IndexCursor> Table::index_range_cursor(
        const std::string& index_name,
        const std::optional<std::vector<Value>>& start, bool start_inclusive,
        const std::optional<std::vector<Value>>& end, bool end_inclusive) const {
    const IndexDef* idx = find_index(*this, index_name);
    if (idx == nullptr)
        return Status(ErrorCode::NotFound, "index not found: " + index_name);
    return IndexCursor::open_range(*this, *idx, start, start_inclusive, end, end_inclusive);
}

Result<std::optional<Row>> Table::find_first(
        const std::string& index_name,
        const std::vector<Value>& prefix_values) const {
    const IndexDef* idx = find_index(*this, index_name);
    if (idx == nullptr)
        return Status(ErrorCode::NotFound, "index not found: " + index_name);
    Row row;
    auto found = find_first_in_tree(*this, *idx, prefix_values, row);
    if (!found.ok()) return found.status();
    if (!found.value()) return std::optional<Row>{};
    return std::optional<Row>{std::move(row)};
}

Result<std::vector<Row>> Table::find_range(
        const std::string& index_name,
        const std::optional<std::vector<Value>>& start, bool start_inclusive,
        const std::optional<std::vector<Value>>& end, bool end_inclusive) const {
    auto cur = index_range_cursor(index_name, start, start_inclusive, end, end_inclusive);
    if (!cur.ok()) return cur.status();
    std::vector<Row> rows;
    Row row;
    while (true) {
        auto n = cur.value().next(row);
        if (!n.ok()) return n.status();
        if (!n.value()) break;
        rows.push_back(std::move(row));
    }
    return rows;
}

Result<IndexAuditReport> audit_index(const Table& table, const IndexDef& index,
                                     const ScanOptions& options) {
    try {
    IndexAuditReport rep;
    rep.stored_unique_count = index.unique_entry_count;

    auto entries_r = collect_index_entries(index.root_page, table.read_page,
                                           table.def.tdef_page);
    if (!entries_r.ok()) return entries_r.status();
    const auto& entries = entries_r.value();
    rep.entries = entries.size();

    for (std::size_t i = 1; i < entries.size(); ++i)
        if (cmp_entry(entries[i - 1], entries[i]) >= 0) ++rep.order_violations;

    {
        std::set<std::vector<std::uint8_t>> distinct;
        for (const auto& e : entries) distinct.insert(e.key);
        rep.computed_unique_count = static_cast<std::uint32_t>(distinct.size());
    }

    ScanOptions scan_opts = options;
    if (scan_opts.projection.empty())
        scan_opts.projection = index.column_numbers; // audit needs only key columns
    auto rows_r = table.scan(scan_opts);
    if (!rows_r.ok()) return rows_r.status();
    std::map<std::pair<std::uint32_t, std::uint32_t>, const Row*> live;
    for (const auto& r : rows_r.value())
        live[{r.page_number, r.slot_index}] = &r;

    using EntryId = std::pair<std::vector<std::uint8_t>, std::pair<std::uint32_t, std::uint32_t>>;
    std::map<EntryId, std::uint64_t> expected_counts;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::uint8_t>> computed_keys;
    for (const auto& r : rows_r.value()) {
        if (index.ignore_nulls && index_entry_is_null(table.def, index, r.values))
            continue;
        auto k = encode_index_key(table.def, index, r.values);
        if (!k.ok()) { ++rep.encode_errors; continue; }
        ++rep.expected;
        expected_counts[{k.value(), {r.page_number, r.slot_index}}]++;
        computed_keys[{r.page_number, r.slot_index}] = k.value();
    }

    std::map<EntryId, std::uint64_t> actual_counts;
    for (const auto& e : entries)
        actual_counts[{e.key, {e.data_page, e.data_row}}]++;

    for (const auto& [id, cnt] : expected_counts) {
        auto it = actual_counts.find(id);
        const std::uint64_t have = it == actual_counts.end() ? 0 : it->second;
        if (cnt > have) rep.missing += cnt - have;
    }

    for (const auto& e : entries) {
        std::pair<std::uint32_t, std::uint32_t> key{e.data_page, e.data_row};
        auto it = live.find(key);
        if (it == live.end()) { ++rep.dangling; continue; }
        auto cit = computed_keys.find(key);
        if (cit != computed_keys.end() && cit->second != e.key) ++rep.key_mismatches;
    }

    if (index.unique) {
        for (std::size_t i = 1; i < entries.size(); ++i) {
            if (entries[i].key != entries[i - 1].key) continue;
            std::pair<std::uint32_t, std::uint32_t> key{
                entries[i].data_page, entries[i].data_row};
            auto it = live.find(key);
            if (it != live.end() &&
                index_entry_is_null(table.def, index, it->second->values))
                continue;
            ++rep.duplicate_violations;
        }
    }
    return rep;

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

} // namespace jet4

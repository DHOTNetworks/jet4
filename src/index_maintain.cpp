#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/allocator.h"
#include "jet4/endian.h"
#include "jet4/page.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/usage_map.h"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

namespace jet4 {

namespace {

static std::uint32_t read_u24_be(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 16) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           static_cast<std::uint32_t>(p[2]);
}
static void write_u24_be(std::uint8_t* p, std::uint32_t v) {
    p[0] = (v >> 16) & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = v & 0xFF;
}

static std::uint32_t read_u32_be(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

struct LeafEntry { std::vector<std::uint8_t> key; std::uint32_t page; std::uint8_t row; };

static Result<std::vector<LeafEntry>> parse_leaf_entries(const Page& pg) {
    if (pg.type() != 0x04)
        return Status(ErrorCode::CorruptFile, "not an index page");
    const std::uint16_t prefix_len = read_u16_le(pg.data.data() + 24);
    std::vector<std::size_t> ends;
    ends.reserve(128);
    for (std::size_t bi = 0; bi < 453; ++bi) {
        std::uint8_t b = pg.data[27 + bi];
        if (b == 0) continue;
        for (int bit = 0; bit < 8; ++bit) {
            if (b & (1 << bit)) {
                std::size_t p = bi * 8 + bit;
                if (p > 3616)
                    return Status(ErrorCode::CorruptFile, "leaf mask bit beyond stream p" + std::to_string(pg.number));
                ends.push_back(p);
            }
        }
    }
    const std::uint8_t* stream = pg.data.data() + 480;
    if (!ends.empty() && ends[0] < prefix_len)
        return Status(ErrorCode::CorruptFile, "prefix longer than first entry");
    std::vector<LeafEntry> out;
    out.reserve(ends.size());
    std::size_t last = 0;
    for (std::size_t i = 0; i < ends.size(); ++i) {
        const std::size_t e = ends[i];
        const std::size_t stored_len = e - last;
        const std::size_t full_len = stored_len + (i > 0 ? prefix_len : 0);
        if (full_len >= 4) {
            const std::size_t keylen = full_len - 4;
            LeafEntry le;
            le.key.reserve(keylen);
            if (i > 0) le.key.insert(le.key.end(), stream, stream + prefix_len);
            le.key.insert(le.key.end(), stream + last, stream + e - 4);
            const std::uint8_t* tail = stream + e - 4;
            le.page = (static_cast<std::uint32_t>(tail[0]) << 16) |
                      (static_cast<std::uint32_t>(tail[1]) << 8) |
                      static_cast<std::uint32_t>(tail[2]);
            le.row = tail[3];
            out.push_back(std::move(le));
        }
        last = e;
    }
    return out;
}

static std::size_t common_prefix(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    std::size_t n = std::min(a.size(), b.size());
    std::size_t p = 0;
    while (p < n && a[p] == b[p]) ++p;
    return p;
}

static std::size_t leaf_prefix(const std::vector<LeafEntry>& entries) {
    if (entries.size() <= 1) return entries.empty() ? 0 : entries[0].key.size();
    std::size_t p = common_prefix(entries[0].key, entries[1].key);
    for (std::size_t i = 2; i < entries.size(); ++i) p = std::min(p, common_prefix(entries[0].key, entries[i].key));
    return p;
}

static bool encode_leaf(Page& pg, const std::vector<LeafEntry>& entries,
                       std::uint32_t tdef_page, std::uint32_t prev, std::uint32_t next,
                       std::size_t prefix) {
    pg.data[0] = 0x04; pg.data[1] = 0x01;
    write_u16_le(pg.data.data() + 2, 0);
    write_u32_le(pg.data.data() + 4, tdef_page);
    write_u32_le(pg.data.data() + 12, prev);
    write_u32_le(pg.data.data() + 16, next);
    write_u32_le(pg.data.data() + 20, 0);
    write_u16_le(pg.data.data() + 24, (std::uint16_t)prefix);
    pg.data[26] = 0;
    for (int m = 27; m < 480; ++m) pg.data[m] = 0;
    std::size_t pos = 0;
    bool first = true;
    for (const auto& e : entries) {
        const std::size_t klen = first ? e.key.size() : e.key.size() - prefix;
        const std::size_t elen = klen + 4;
        if (pos + elen > 3616) return false;
        std::uint8_t* dst = pg.data.data() + 480 + pos;
        if (klen > 0) {
            const std::uint8_t* src = first ? e.key.data() : e.key.data() + prefix;
            std::memcpy(dst, src, klen);
            dst += klen;
        }
        *dst++ = static_cast<std::uint8_t>((e.page >> 16) & 0xFF);
        *dst++ = static_cast<std::uint8_t>((e.page >> 8) & 0xFF);
        *dst++ = static_cast<std::uint8_t>(e.page & 0xFF);
        *dst = e.row;
        pos += elen;
        pg.data[27 + (pos / 8)] |= (1 << (pos % 8));
        first = false;
    }
    write_u16_le(pg.data.data() + 2, (std::uint16_t)(4096 - (480 + pos)));
    return true;
}

// Node support
struct NodeChild { std::vector<std::uint8_t> maxkey; std::uint32_t page = 0; std::uint32_t maxpage = 0; std::uint8_t maxrow = 0; };

// Extract only the LAST entry's key from a leaf page (mask ends + prefix
// reconstruction for that entry alone).  The previous implementation parsed
// and copied every entry on the page; this runs on the descent path of
// every index insert, so the saving is quadratic-to-linear per insert.
static Result<std::vector<std::uint8_t>> leaf_last_key(const Page& pg,
                                                       std::uint16_t prefix_len) {
    std::size_t last_end = 0, prev_end = 0;
    bool any = false;
    for (std::size_t bi = 0; bi < 453; ++bi) {
        const std::uint8_t b = pg.data[27 + bi];
        if (b == 0) continue;
        for (int bit = 0; bit < 8; ++bit) {
            if (b & (1 << bit)) {
                prev_end = last_end;
                last_end = bi * 8 + bit;
                any = true;
            }
        }
    }
    if (!any) return std::vector<std::uint8_t>{};
    if (last_end > 3616) return Status(ErrorCode::CorruptFile, "leaf mask bit beyond stream");
    std::vector<std::uint8_t> full(pg.data.begin() + 480 + prev_end,
                                   pg.data.begin() + 480 + last_end);
    if (prev_end > 0 && prefix_len > 0) {
        // Subsequent entries omit the common prefix; reconstruct it from
        // the first entry's head.
        std::size_t first_end = 0;
        for (std::size_t bi = 0; bi < 453 && first_end == 0; ++bi) {
            const std::uint8_t b = pg.data[27 + bi];
            for (int bit = 0; bit < 8; ++bit)
                if ((b & (1 << bit)) && (bi * 8 + bit) > 0) { first_end = bi * 8 + bit; break; }
            if (b != 0 && first_end == 0) {
                // mask bit at position 0 cannot happen (entries are >= 1 byte)
                for (int bit = 0; bit < 8; ++bit)
                    if (b & (1 << bit)) { first_end = bi * 8 + bit; break; }
            }
        }
        if (first_end >= prefix_len && first_end > 0) {
            full.insert(full.begin(), pg.data.begin() + 480,
                        pg.data.begin() + 480 + prefix_len);
        }
    }
    if (full.size() < 4) return std::vector<std::uint8_t>{};
    full.resize(full.size() - 4); // strip rowid
    return full;
}

static Result<std::vector<std::uint8_t>> page_max_key(std::vector<Page>& pages, std::uint32_t pgno, int depth = 0) {
    if (depth > 128) return Status(ErrorCode::CorruptFile, "index tree too deep");
    if (pgno >= pages.size()) return Status(ErrorCode::NotFound, "page not found");
    Page& pg = pages[pgno];
    if (pg.type() == 0x04) {
        return leaf_last_key(pg, read_u16_le(pg.data.data() + 24));
    } else if (pg.type() == 0x03) {
        // last child max: follow the tail pointer, else the final
        // separator's child (reconstruct only the last entry)
        std::uint32_t tail = read_u32_le(pg.data.data() + 20);
        if (tail != 0) return page_max_key(pages, tail, depth + 1);
        std::size_t last_end = 0, prev_end = 0;
        bool any = false;
        for (std::size_t bi = 0; bi < 453; ++bi) {
            const std::uint8_t b = pg.data[27 + bi];
            if (b == 0) continue;
            for (int bit = 0; bit < 8; ++bit) {
                if (b & (1 << bit)) {
                    prev_end = last_end;
                    last_end = bi * 8 + bit;
                    any = true;
                }
            }
        }
        if (!any || last_end > 3616) return std::vector<std::uint8_t>{};
        std::vector<std::uint8_t> full(pg.data.begin() + 480 + prev_end,
                                       pg.data.begin() + 480 + last_end);
        const std::uint16_t prefix_len = read_u16_le(pg.data.data() + 24);
        if (prev_end > 0 && prefix_len > 0)
            full.insert(full.begin(), pg.data.begin() + 480,
                        pg.data.begin() + 480 + prefix_len);
        if (full.size() < 8) return std::vector<std::uint8_t>{};
        const std::uint32_t child = read_u32_be(full.data() + full.size() - 4);
        return page_max_key(pages, child, depth + 1);
    }
    return Status(ErrorCode::CorruptFile, "bad page type");
}

static Result<std::vector<NodeChild>> parse_node_children(Page& pg, std::vector<Page>& pages) {
    // Light header read only: the full parse_index_page builds entry
    // copies this function re-parses anyway (hot on every index insert).
    if (pg.type() != 0x03)
        return Status(ErrorCode::CorruptFile, "not an index node page");
    const std::uint16_t prefix_len = read_u16_le(pg.data.data() + 24);
    std::vector<std::size_t> ends; std::size_t pos=0;
    for (std::size_t bi=0; bi<453; ++bi) {
        std::uint8_t b = pg.data[27+bi];
        if (!b) continue;
        for (int bit=0; bit<8; ++bit) if (b&(1<<bit)) { ends.push_back(bi*8+bit); pos=bi*8+bit; }
    }
    std::vector<std::vector<std::uint8_t>> raw; std::size_t last=0;
    for (auto e : ends) { raw.emplace_back(pg.data.begin()+480+last, pg.data.begin()+480+e); last=e; }
    std::vector<std::uint8_t> prefix;
    if (!raw.empty() && prefix_len>0 && raw[0].size()>=prefix_len)
        prefix.assign(raw[0].begin(), raw[0].begin()+prefix_len);
    std::vector<NodeChild> children;
    for (std::size_t i=0; i<raw.size(); ++i) {
        std::vector<std::uint8_t> full = raw[i];
        // The first entry on an index page is stored uncompressed; only the
        // following entries omit the page's common prefix.
        if (i > 0) full.insert(full.begin(), prefix.begin(), prefix.end());
        if (full.size() < 8) continue;
        std::size_t keylen = full.size() - 8;
        NodeChild c;
        c.maxkey.assign(full.begin(), full.begin() + keylen);
        c.maxpage = (static_cast<std::uint32_t>(full[keylen]) << 16) |
                    (static_cast<std::uint32_t>(full[keylen+1]) << 8) |
                    static_cast<std::uint32_t>(full[keylen+2]);
        c.maxrow = full[keylen+3];
        c.page = read_u32_be(full.data() + keylen + 4);
        children.push_back(c);
    }
    std::uint32_t tail = read_u32_le(pg.data.data() + 20);
    if (tail != 0) {
        NodeChild t;
        t.page = tail;
        auto mk = page_max_key(pages, tail, 0);
        if (mk.ok()) t.maxkey = mk.value();
        // maxpage/row: take from last entry of tail? approximate: leave 0
        children.push_back(t);
    }
    return children;
}

static std::size_t node_prefix(const std::vector<NodeChild>& seps) {
    // seps are the separator entries (children except tail)
    if (seps.size() <= 1) return seps.empty() ? 0 : seps[0].maxkey.size();
    std::size_t p = common_prefix(seps[0].maxkey, seps[1].maxkey);
    for (std::size_t i = 2; i < seps.size(); ++i) p = std::min(p, common_prefix(seps[0].maxkey, seps[i].maxkey));
    return p;
}

static bool encode_node(Page& pg, const std::vector<NodeChild>& children,
                       int level, std::uint32_t tdef_page) {
    // children.size() >= 2; separators = children.size()-1
    std::vector<NodeChild> seps(children.begin(), children.end() - 1);
    std::size_t prefix = node_prefix(seps);
    pg.data[0] = 0x03; pg.data[1] = 0x01;
    write_u32_le(pg.data.data() + 4, tdef_page);
    write_u32_le(pg.data.data() + 12, 0);
    write_u32_le(pg.data.data() + 16, 0);
    write_u32_le(pg.data.data() + 20, children.back().page); // tail
    write_u16_le(pg.data.data() + 24, (std::uint16_t)prefix);
    pg.data[26] = (std::uint8_t)level;
    for (int m = 27; m < 480; ++m) pg.data[m] = 0;
    std::size_t pos = 0;
    bool first = true;
    for (std::size_t i = 0; i < seps.size(); ++i) {
        const auto& c = seps[i];
        std::vector<std::uint8_t> entry;
        if (first) entry = c.maxkey;
        else entry.insert(entry.end(), c.maxkey.begin() + prefix, c.maxkey.end());
        // rowid 3+1
        std::uint8_t rid[4];
        rid[0] = (c.maxpage >> 16) & 0xFF;
        rid[1] = (c.maxpage >> 8) & 0xFF;
        rid[2] = c.maxpage & 0xFF;
        rid[3] = c.maxrow;
        entry.insert(entry.end(), rid, rid + 4);
        // child page u32 BE
        std::uint8_t cb[4];
        cb[0] = (c.page >> 24) & 0xFF;
        cb[1] = (c.page >> 16) & 0xFF;
        cb[2] = (c.page >> 8) & 0xFF;
        cb[3] = c.page & 0xFF;
        entry.insert(entry.end(), cb, cb + 4);
        if (pos + entry.size() > 3616) return false;
        std::memcpy(pg.data.data() + 480 + pos, entry.data(), entry.size());
        pos += entry.size();
        pg.data[27 + (pos / 8)] |= (1 << (pos % 8));
        first = false;
    }
    write_u16_le(pg.data.data() + 2, (std::uint16_t)(4096 - (480 + pos)));
    return true;
}

// Size of entries[begin,end) once written to one leaf page.  The first entry
// is stored in full; the rest omit the page's common prefix.
static std::size_t leaf_size_range(const std::vector<LeafEntry>& entries,
                                   std::size_t begin, std::size_t end) {
    if (begin >= end) return 0;
    std::size_t prefix = entries[begin].key.size();
    for (std::size_t i = begin + 1; i < end; ++i)
        prefix = std::min(prefix, common_prefix(entries[begin].key, entries[i].key));
    std::size_t sz = entries[begin].key.size() + 4;
    for (std::size_t i = begin + 1; i < end; ++i)
        sz += entries[i].key.size() - prefix + 4;
    return sz;
}

// Size of children[begin,end) as one node page; the last child is the tail and
// is not stored in the separator list.
static std::size_t node_size_range(const std::vector<NodeChild>& children,
                                   std::size_t begin, std::size_t end) {
    if (end <= begin + 1) return 0;
    std::size_t seps_end = end - 1;
    std::size_t prefix = children[begin].maxkey.size();
    for (std::size_t i = begin + 1; i < seps_end; ++i)
        prefix = std::min(prefix, common_prefix(children[begin].maxkey, children[i].maxkey));
    std::size_t sz = children[begin].maxkey.size();
    for (std::size_t i = begin + 1; i < seps_end; ++i)
        sz += children[i].maxkey.size() - prefix;
    sz += 8 * (seps_end - begin);
    return sz;
}

// Partition [begin,end) into contiguous groups that each fit `limit` bytes.
// Splitting is balanced (halving) rather than greedy max-fill: greedy fill
// leaves a one-entry tail on every overflow, which makes the tree degenerate
// into thousands of nearly-empty pages when the common prefix collapses.
// Balanced recursion still splits further when a half does not fit, so a page
// is never emitted larger than `limit` (unless a single key alone exceeds it).
template <typename SizeFn>
static void balanced_groups(std::size_t begin, std::size_t end, std::size_t limit,
                            SizeFn size_fn,
                            std::vector<std::pair<std::size_t, std::size_t>>& out) {
    if (begin >= end) return;
    if (end - begin == 1 || size_fn(begin, end) <= limit) {
        out.push_back({begin, end});
        return;
    }
    std::size_t mid = begin + (end - begin) / 2;
    balanced_groups(begin, mid, limit, size_fn, out);
    balanced_groups(mid, end, limit, size_fn, out);
}

static std::vector<std::pair<std::size_t,std::size_t>>
group_leaf_entries(const std::vector<LeafEntry>& entries, std::size_t limit) {
    std::vector<std::pair<std::size_t,std::size_t>> groups;
    balanced_groups(0, entries.size(), limit,
                    [&](std::size_t b, std::size_t e) {
                        return leaf_size_range(entries, b, e);
                    }, groups);
    return groups;
}

// Encode `children` into one or more node pages at `level`, splitting
// (balanced) so every page fits.  Reuses `first_page` for the first group when
// non-zero, otherwise allocates pages for every group (marking them owned via
// mark_owned).
static Result<std::vector<NodeChild>> encode_node_pages(
        std::vector<Page>& pages, const std::vector<NodeChild>& children,
        int level, std::uint32_t tdef_page, std::uint32_t first_page,
        const std::function<void(std::uint32_t)>& mark_owned) {
    if (children.empty()) return Status(ErrorCode::InternalError, "empty node children");
    std::vector<std::pair<std::size_t,std::size_t>> groups;
    balanced_groups(0, children.size(), 3616,
                    [&](std::size_t b, std::size_t e) {
                        return node_size_range(children, b, e);
                    }, groups);
    std::vector<NodeChild> out;
    for (std::size_t gi = 0; gi < groups.size(); ++gi) {
        std::vector<NodeChild> part(children.begin() + groups[gi].first,
                                    children.begin() + groups[gi].second);
        std::uint32_t page_no;
        if (gi == 0 && first_page != 0) {
            page_no = first_page;
        } else {
            page_no = alloc_page(pages);
            if (page_no == 0) return Status(ErrorCode::DatabaseFull, "no page");
            if (mark_owned) mark_owned(page_no);
        }
        if (!encode_node(pages[page_no], part, level, tdef_page))
            return Status(ErrorCode::InternalError, "index node entry exceeds page");
        NodeChild nc;
        nc.maxkey = part.back().maxkey;
        nc.maxpage = part.back().maxpage;
        nc.maxrow = part.back().maxrow;
        nc.page = page_no;
        out.push_back(nc);
    }
    return out;
}

} // anon

Result<void> index_insert_entry(TableDef& table, IndexDef& idx,
                                std::vector<Page>& pages,
                                const std::vector<std::uint8_t>& key,
                                std::uint32_t data_page, std::uint8_t data_row,
                                bool unique, bool ignore_nulls,
                                bool is_null_entry) {
    if (ignore_nulls && is_null_entry) return Status::Ok();
    if (idx.root_page >= pages.size()) return Status(ErrorCode::CorruptFile, "bad root");
    // Newly allocated index pages are owned by this index.  IndexData keeps a
    // single owned-pages map (no free-space map), so mark them there so that
    // compaction/validation can attribute every 0x03/0x04 page.
    auto mark_owned = [&](std::uint32_t page_no) {
        if (idx.owned_page == 0) return;
        (void)usage_map_set(pages, idx.owned_page, idx.owned_row, page_no, true);
    };
    // descent
    std::vector<std::pair<std::uint32_t,int>> path;
    std::uint32_t cur = idx.root_page;
    while (pages[cur].type() == 0x03) {
        auto children = parse_node_children(pages[cur], pages);
        if (!children.ok()) return children.status();
        const auto& ch = children.value();
        int ci = -1;
        std::uint32_t next = 0;
        // Separators are the *max* (key, rowid) of each child, so route by
        // the full entry order.  Comparing the key alone sends duplicate keys
        // to the first child and breaks the global (key, rowid) ordering that
        // Jackcess/Access require.
        auto le = [&](const NodeChild& c) {
            if (key != c.maxkey) return key < c.maxkey;
            if (data_page != c.maxpage) return data_page < c.maxpage;
            return data_row <= c.maxrow;
        };
        for (std::size_t i = 0; i + 1 < ch.size(); ++i) {
            if (le(ch[i])) { ci = (int)i; next = ch[i].page; break; }
        }
        if (ci == -1) {
            ci = (int)(ch.size() - 1);
            next = ch.back().page;
        }
        path.push_back({cur, ci});
        cur = next;
        if (cur == 0 || cur >= pages.size()) return Status(ErrorCode::CorruptFile, "null child");
    }
    // cur is leaf
    auto le_r = parse_leaf_entries(pages[cur]);
    if (!le_r.ok()) return le_r.status();
    auto entries = le_r.value();
    std::uint32_t prev = read_u32_le(pages[cur].data.data() + 12);
    std::uint32_t nextp = read_u32_le(pages[cur].data.data() + 16);
    LeafEntry ne{key, data_page, data_row};
    std::size_t pos = entries.size();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (key < entries[i].key ||
            (key == entries[i].key && (data_page < entries[i].page ||
             (data_page == entries[i].page && data_row < entries[i].row)))) {
            pos = i; break;
        }
    }
    // Duplicate detection must span leaf boundaries: with (key, rowid)
    // routing a duplicate key can live at the end of the previous leaf or
    // the start of the next one.  Jackcess checks both neighbours
    // (prepareAddEntry); so do we.  The same neighbour test decides whether
    // unique_entry_count grows.
    bool is_dupe = false;
    for (auto& e : entries) if (e.key == key) { is_dupe = true; break; }
    if (!is_dupe && pos == 0 && prev != 0 && prev < pages.size() &&
        pages[prev].type() == 0x04) {
        auto pl = parse_leaf_entries(pages[prev]);
        if (pl.ok() && !pl.value().empty() && pl.value().back().key == key) is_dupe = true;
    }
    if (!is_dupe && pos == entries.size() && nextp != 0 && nextp < pages.size() &&
        pages[nextp].type() == 0x04) {
        auto nl = parse_leaf_entries(pages[nextp]);
        if (nl.ok() && !nl.value().empty() && nl.value().front().key == key) is_dupe = true;
    }
    if (unique && !is_null_entry && is_dupe)
        return Status(ErrorCode::DuplicateKey, "duplicate key");
    const bool had_old_max = !entries.empty();
    const std::vector<std::uint8_t> old_max_key =
        had_old_max ? entries.back().key : std::vector<std::uint8_t>{};
    const std::uint32_t old_max_page = had_old_max ? entries.back().page : 0;
    const std::uint8_t old_max_row = had_old_max ? entries.back().row : 0;
    entries.insert(entries.begin() + pos, ne);

    std::size_t pref = leaf_prefix(entries);
    std::size_t sz = entries.empty() ? 0 : entries[0].key.size() + 4;
    for (std::size_t i = 1; i < entries.size(); ++i) sz += entries[i].key.size() - pref + 4;

    std::vector<std::uint8_t> newmax = entries.back().key;
    std::uint32_t newmaxpage = entries.back().page;
    std::uint8_t newmaxrow = entries.back().row;

    // Replace `child` in path[pi_start] and above with `nodes`, splitting any
    // ancestor that no longer fits.  Reused by both the in-place (max key
    // update) and overflow (page split) paths so the parent chain is always
    // consistent and no page ever exceeds the entry area.
    auto propagate = [&](std::vector<NodeChild> nodes, std::uint32_t child,
                         int pi_start) -> Status {
        for (int pi = pi_start; pi >= 0; --pi) {
            std::uint32_t parent = path[pi].first;
            auto ch_r = parse_node_children(pages[parent], pages);
            if (!ch_r.ok()) return ch_r.status();
            auto children = ch_r.value();
            int level = pages[parent].data[26];
            int k = -1;
            for (std::size_t i = 0; i < children.size(); ++i) {
                if (children[i].page == child) { k = (int)i; break; }
            }
            if (k == -1) return Status(ErrorCode::InternalError, "parent child not found");
            children.erase(children.begin() + k);
            children.insert(children.begin() + k, nodes.begin(), nodes.end());

            auto wr = encode_node_pages(pages, children, level, table.tdef_page,
                                        parent, mark_owned);
            if (!wr.ok()) return wr.status();
            nodes = wr.value();
            child = parent;
        }

        if (path.empty() || nodes.size() > 1) {
            int child_level = path.empty() ? 1 : pages[path[0].first].data[26] + 1;
            std::size_t prev_count = nodes.size();
            while (nodes.size() > 1) {
                auto wr = encode_node_pages(pages, nodes, child_level, table.tdef_page,
                                            0, mark_owned);
                if (!wr.ok()) return wr.status();
                nodes = wr.value();
                ++child_level;
                if (nodes.size() >= prev_count) {
                    return Status(ErrorCode::InternalError, "index tree cannot be balanced");
                }
                prev_count = nodes.size();
            }
        }
        if (!nodes.empty()) {
            idx.root_page = nodes[0].page;
        }
        return Status::Ok();
    };

    if (sz <= 3616) {
        if (!encode_leaf(pages[cur], entries, table.tdef_page, prev, nextp, pref))
            return Status(ErrorCode::InternalError, "index leaf entry exceeds page");
        const bool leaf_max_changed = !had_old_max || newmax != old_max_key ||
                                      newmaxpage != old_max_page ||
                                      newmaxrow != old_max_row;
        if (!leaf_max_changed || path.empty()) {
            if (!is_dupe) ++idx.unique_entry_count;
            return Status::Ok();
        }
        // Optimized upward walk: a parent stores this subtree's maximum
        // only when the child on the path is not its tail child, and only
        // the separator for that child changes.  Tail-path inserts (the
        // common sequential case) therefore rewrite no ancestor at all;
        // the generic propagate() below still handles splits.
        NodeChild cur_node;
        cur_node.maxkey = newmax;
        cur_node.maxpage = newmaxpage;
        cur_node.maxrow = newmaxrow;
        cur_node.page = cur;
        for (int pi = static_cast<int>(path.size()) - 1; pi >= 0; --pi) {
            const std::uint32_t parent = path[pi].first;
            auto ch_r = parse_node_children(pages[parent], pages);
            if (!ch_r.ok()) return ch_r.status();
            auto children = ch_r.value();
            int k = -1;
            for (std::size_t i = 0; i < children.size(); ++i) {
                if (children[i].page == cur_node.page) { k = static_cast<int>(i); break; }
            }
            if (k == -1) return Status(ErrorCode::InternalError, "parent child not found");
            const bool is_tail = (k == static_cast<int>(children.size()) - 1);
            if (is_tail) {
                NodeChild up;
                up.maxkey = cur_node.maxkey;
                up.maxpage = cur_node.maxpage;
                up.maxrow = cur_node.maxrow;
                up.page = parent;
                cur_node = std::move(up);
                continue;
            }
            if (children[k].maxkey == cur_node.maxkey &&
                children[k].maxpage == cur_node.maxpage &&
                children[k].maxrow == cur_node.maxrow) {
                break; // separator already correct; nothing above changes
            }
            children[k].maxkey = cur_node.maxkey;
            children[k].maxpage = cur_node.maxpage;
            children[k].maxrow = cur_node.maxrow;
            const int level = pages[parent].data[26];
            auto wr = encode_node_pages(pages, children, level, table.tdef_page,
                                        parent, mark_owned);
            if (!wr.ok()) return wr.status();
            if (wr.value().size() > 1) {
                auto pr = propagate(wr.value(), parent, pi - 1);
                if (pr.ok() && !is_dupe) ++idx.unique_entry_count;
                return pr;
            }
            cur_node = wr.value()[0];
        }
        if (!is_dupe) ++idx.unique_entry_count;
        return Status::Ok();
    }

    // The page no longer fits.  A two-way split is not enough when the common
    // prefix collapses (many equal keys compress to almost nothing, then one
    // different key expands the whole page past twice its capacity), so
    // partition greedily into as many leaves as needed.
    auto groups = group_leaf_entries(entries, 3616);
    std::vector<NodeChild> new_children;
    std::uint32_t oldnext = nextp;
    std::uint32_t prev_leaf = prev;
    for (std::size_t gi = 0; gi < groups.size(); ++gi) {
        std::vector<LeafEntry> part(entries.begin() + groups[gi].first,
                                    entries.begin() + groups[gi].second);
        std::uint32_t page_no;
        if (gi == 0) {
            page_no = cur;
        } else {
            page_no = alloc_page(pages);
            if (page_no == 0) return Status(ErrorCode::DatabaseFull, "no page");
            mark_owned(page_no);
        }
        std::uint32_t next_leaf = (gi + 1 < groups.size()) ? 0 : oldnext;
        std::size_t pfx = leaf_prefix(part);
        if (!encode_leaf(pages[page_no], part, table.tdef_page, prev_leaf, next_leaf, pfx))
            return Status(ErrorCode::InternalError, "index leaf entry exceeds page");
        if (gi > 0) write_u32_le(pages[prev_leaf].data.data() + 16, page_no);
        prev_leaf = page_no;
        NodeChild nc;
        nc.maxkey = part.back().key;
        nc.maxpage = part.back().page;
        nc.maxrow = part.back().row;
        nc.page = page_no;
        new_children.push_back(nc);
    }
    if (oldnext != 0 && oldnext < pages.size()) {
        write_u32_le(pages[oldnext].data.data() + 12, prev_leaf);
    }
    auto pr = propagate(new_children, cur, static_cast<int>(path.size()) - 1);
    if (pr.ok() && !is_dupe) ++idx.unique_entry_count;
    return pr;
}

Result<void> index_delete_entry(TableDef& table, IndexDef& idx,
                               std::vector<Page>& pages,
                               const std::vector<std::uint8_t>& key,
                               std::uint32_t data_page, std::uint8_t data_row) {
    auto mark_owned = [&](std::uint32_t page_no) {
        if (idx.owned_page == 0) return;
        (void)usage_map_set(pages, idx.owned_page, idx.owned_row, page_no, true);
    };
    auto free_index_page = [&](std::uint32_t page_no) {
        if (page_no < 2 || page_no >= pages.size()) return;
        pages[page_no].data.fill(0);
        pages[page_no].dirty = true;
        if (idx.owned_page != 0)
            (void)usage_map_set(pages, idx.owned_page, idx.owned_row, page_no, false);
        (void)global_set_page_used(pages, page_no, false);
    };
    // Fallback for any structural surprise: rebuild from live rows (the
    // data pages are never mutated by index surgery, so this is always
    // available and restores every invariant).
    auto rebuild_fallback = [&]() -> Status {
        auto t = Table::open(table.tdef_page, [&](std::uint32_t n) {
            if (n >= pages.size()) { Page pg; pg.number = n; pg.data.fill(0); return pg; }
            return pages[n];
        });
        if (!t.ok()) return t.status();
        ScanOptions popts;
        popts.projection = idx.column_numbers;
        auto rows = t.value().scan(popts);
        if (!rows.ok()) return rows.status();
        auto r = rebuild_index(table, idx, rows.value(), pages);
        if (!r.ok()) return r.status();
        return Status::Ok();
    };

    if (idx.root_page == 0 || idx.root_page >= pages.size())
        return rebuild_fallback();
    // Descent by (key,rowid) maxima, recording the node path.
    std::vector<std::uint32_t> path;
    std::uint32_t cur = idx.root_page;
    std::set<std::uint32_t> visited;
    bool descended = false;
    for (int depth = 0; depth <= 128; ++depth) {
        if (!visited.insert(cur).second) return rebuild_fallback();
        if (pages[cur].type() != 0x03) { descended = true; break; }
        auto ch_r = parse_node_children(pages[cur], pages);
        if (!ch_r.ok()) return rebuild_fallback();
        const auto& ch = ch_r.value();
        if (ch.empty()) return rebuild_fallback();
        std::uint32_t next = ch.back().page;
        for (std::size_t i = 0; i + 1 < ch.size(); ++i) {
            const auto& c = ch[i];
            const bool le = (key != c.maxkey) ? (key < c.maxkey)
                : (data_page != c.maxpage ? data_page < c.maxpage
                                          : data_row <= c.maxrow);
            if (le) { next = c.page; break; }
        }
        if (next == 0 || next >= pages.size()) return rebuild_fallback();
        path.push_back(cur);
        cur = next;
    }
    if (!descended || pages[cur].type() != 0x04) return rebuild_fallback();

    auto le_r = parse_leaf_entries(pages[cur]);
    if (!le_r.ok()) return rebuild_fallback();
    auto entries = le_r.value();
    std::size_t pos = entries.size();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].key == key && entries[i].page == data_page &&
            entries[i].row == data_row) {
            pos = i;
            break;
        }
    }
    if (pos == entries.size()) return Status::Ok(); // absent (e.g. ignore-nulls)

    const std::uint32_t leaf_page = cur;
    const std::uint32_t prev_leaf = read_u32_le(pages[cur].data.data() + 12);
    const std::uint32_t next_leaf = read_u32_le(pages[cur].data.data() + 16);
    const std::uint32_t tdef_page = table.tdef_page;
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(pos));

    // Duplicate/unique-count bookkeeping before mutating neighbours.
    bool dupe_after = false;
    for (const auto& e : entries)
        if (e.key == key) { dupe_after = true; break; }
    if (!dupe_after && prev_leaf != 0 && prev_leaf < pages.size() &&
        pages[prev_leaf].type() == 0x04) {
        auto pl = parse_leaf_entries(pages[prev_leaf]);
        if (pl.ok() && !pl.value().empty() && pl.value().back().key == key)
            dupe_after = true;
    }
    if (!dupe_after && next_leaf != 0 && next_leaf < pages.size() &&
        pages[next_leaf].type() == 0x04) {
        auto nl = parse_leaf_entries(pages[next_leaf]);
        if (nl.ok() && !nl.value().empty() && nl.value().front().key == key)
            dupe_after = true;
    }

    const bool leaf_removed = entries.empty() && !path.empty();
    std::vector<NodeChild> repl;
    if (!entries.empty()) {
        std::size_t pref = leaf_prefix(entries);
        if (!encode_leaf(pages[cur], entries, tdef_page, prev_leaf, next_leaf, pref))
            return rebuild_fallback();
        NodeChild nc;
        nc.maxkey = entries.back().key;
        nc.maxpage = entries.back().page;
        nc.maxrow = entries.back().row;
        nc.page = cur;
        repl.push_back(nc);
    } else if (path.empty()) {
        // Root is the only leaf: leave a valid empty leaf as root.
        if (!encode_leaf(pages[cur], entries, tdef_page, prev_leaf, next_leaf, 0))
            return rebuild_fallback();
        if (!dupe_after && idx.unique_entry_count > 0) --idx.unique_entry_count;
        return Status::Ok();
    }

    // Splice the replacement (or removal) upward, collapsing single-child
    // nodes so no internal node is left with fewer than two children
    // (except a leaf root).  Replaced pages are freed once unreferenced.
    std::uint32_t replaced_page = leaf_page;
    bool done = false;
    for (int pi = static_cast<int>(path.size()) - 1; pi >= 0 && !done; --pi) {
        const std::uint32_t parent = path[static_cast<std::size_t>(pi)];
        auto ch_r = parse_node_children(pages[parent], pages);
        if (!ch_r.ok()) return rebuild_fallback();
        auto children = ch_r.value();
        int k = -1;
        for (std::size_t i = 0; i < children.size(); ++i) {
            if (children[i].page == replaced_page) { k = static_cast<int>(i); break; }
        }
        if (k == -1) return rebuild_fallback();
        children.erase(children.begin() + k);
        children.insert(children.begin() + k, repl.begin(), repl.end());

        if (children.empty()) {
            free_index_page(parent);
            if (pi == 0) {
                std::uint32_t root = alloc_page(pages);
                if (root == 0) return rebuild_fallback();
                Page& pg = pages[root];
                pg.data.fill(0);
                pg.data[0] = 0x04;
                pg.data[1] = 0x01;
                write_u16_le(pg.data.data() + 2, 3616);
                write_u32_le(pg.data.data() + 4, tdef_page);
                write_u16_le(pg.data.data() + 24, 0);
                pg.data[26] = 0;
                mark_owned(root);
                idx.root_page = root;
                done = true;
                break;
            }
            replaced_page = parent;
            repl.clear();
            continue;
        }
        if (children.size() == 1) {
            if (pi == 0) {
                idx.root_page = children[0].page;
                free_index_page(parent);
                done = true;
                break;
            }
            // Collapse: grandparent will splice the sole child directly.
            NodeChild sole = children[0];
            free_index_page(parent);
            replaced_page = parent;
            repl = {sole};
            continue;
        }
        const int level = pages[parent].data[26];
        auto wr = encode_node_pages(pages, children, level, tdef_page, parent, mark_owned);
        if (!wr.ok()) return rebuild_fallback();
        if (pi == 0) {
            auto nodes = wr.value();
            int child_level = level + 1;
            std::size_t prev_count = nodes.size();
            bool balanced = true;
            while (nodes.size() > 1) {
                auto wr2 = encode_node_pages(pages, nodes, child_level, tdef_page, 0, mark_owned);
                if (!wr2.ok()) { balanced = false; break; }
                nodes = wr2.value();
                ++child_level;
                if (nodes.size() >= prev_count) { balanced = false; break; }
                prev_count = nodes.size();
            }
            if (!balanced) return rebuild_fallback();
            idx.root_page = nodes[0].page;
            done = true;
            break;
        }
        replaced_page = parent;
        repl = wr.value();
    }

    if (leaf_removed) {
        if (prev_leaf != 0 && prev_leaf < pages.size())
            write_u32_le(pages[prev_leaf].data.data() + 16, next_leaf);
        if (next_leaf != 0 && next_leaf < pages.size())
            write_u32_le(pages[next_leaf].data.data() + 12, prev_leaf);
        free_index_page(leaf_page);
    }
    if (!dupe_after && idx.unique_entry_count > 0) --idx.unique_entry_count;
    return Status::Ok();
}

} // namespace jet4
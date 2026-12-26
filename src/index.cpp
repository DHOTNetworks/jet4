#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/allocator.h"
#include "jet4/row.h"
#include "jet4/endian.h"
#include "jet4/page.h"
#include "jet4/usage_map.h"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <set>
#include <vector>

namespace jet4 {

static std::uint32_t read_u24_be(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 16) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           static_cast<std::uint32_t>(p[2]);
}
static std::uint32_t read_u32_be(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

Result<IndexPageInfo> parse_index_page(const Page& page) {
    if (page.type() != 0x03 && page.type() != 0x04) {
        return Status(ErrorCode::CorruptFile, "not an index page");
    }
    IndexPageInfo info;
    info.type = page.type();
    info.free_space = page.free_space();
    info.tdef_page = page.tdef_page();
    info.write_stamp = page.write_stamp();
    info.prev_page = read_u32_le(page.data.data() + 12);
    info.next_page = read_u32_le(page.data.data() + 16);
    info.child_tail_page = read_u32_le(page.data.data() + 20);
    info.prefix_len = read_u16_le(page.data.data() + 24);
    info.level = page.data[26];

    // collect set bits in mask (offset 27, size 453)
    std::vector<std::size_t> ends;
    std::size_t pos = 0;
    for (std::size_t bi = 0; bi < 453; ++bi) {
        std::uint8_t b = page.data[27 + bi];
        if (b == 0) continue;
        for (int bit = 0; bit < 8; ++bit) {
            if (b & (1 << bit)) {
                std::size_t p = bi * 8 + bit;
                if (p <= pos && !ends.empty()) {
                    return Status(ErrorCode::CorruptFile, "index mask not strictly increasing");
                }
                if (p > 4096 - 480) {
                    return Status(ErrorCode::CorruptFile, "index mask bit beyond stream p" + std::to_string(page.number) + " t" + std::to_string((int)page.type()) + " b" + std::to_string((int)bi) + ":" + std::to_string(bit));
                }
                ends.push_back(p);
                pos = p;
            }
        }
    }
    info.total_compressed_bytes = static_cast<std::uint32_t>(pos);

    info.entry_count = static_cast<std::uint32_t>(ends.size());

    // First stored entry carries the page prefix at its head.
    if (!ends.empty() && ends[0] < info.prefix_len) {
        return Status(ErrorCode::CorruptFile, "prefix longer than first entry");
    }

    if (info.type == 0x03) {
        // Node: child page is the last 4 bytes of each stored entry
        // (key suffix + max rowid + child), so no key copies are needed.
        std::size_t last = 0;
        info.child_pages.reserve(ends.size());
        for (std::size_t i = 0; i < ends.size(); ++i) {
            const std::size_t e = ends[i];
            const std::size_t stored_len = e - last;
            const std::size_t full_len = stored_len + (i > 0 ? info.prefix_len : 0);
            if (full_len < 8) {
                return Status(ErrorCode::CorruptFile, "index node entry too short");
            }
            const std::uint8_t* tail = page.data.data() + 480 + e - 4;
            info.child_pages.push_back(read_u32_be(tail));
            last = e;
        }
    }
    // Leaf pages need no entry copies here: callers that need keys parse
    // them directly (parse_leaf_entries), avoiding a second allocation
    // pass over every entry on validation/audit paths.

    return info;
}

Result<std::uint64_t> count_index_entries(
    std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page,
    std::uint32_t tdef_page) {
    std::set<std::uint32_t> visited;
    std::function<Result<std::uint64_t>(std::uint32_t, int)> rec = [&](std::uint32_t pgno, int depth) -> Result<std::uint64_t> {
        if (depth > 128) return Status(ErrorCode::CorruptFile, "index tree too deep");
        if (visited.count(pgno)) {
            return Status(ErrorCode::CorruptFile, "index cycle");
        }
        visited.insert(pgno);
        Page pg = read_page(pgno);
        auto info_r = parse_index_page(pg);
        if (!info_r.ok()) return info_r.status();
        const IndexPageInfo& info = info_r.value();
        if (info.tdef_page != tdef_page) {
            return Status(ErrorCode::CorruptFile, "index tdef mismatch");
        }
        if (info.type == 0x04) { // leaf
            return info.entry_count;
        }
        // node
        std::uint64_t total = 0;
        for (std::uint32_t child : info.child_pages) {
            if (child == 0) continue;
            auto r = rec(child, depth + 1);
            if (!r.ok()) return r;
            total += r.value();
        }
        if (info.child_tail_page != 0) {
            auto r = rec(info.child_tail_page, depth + 1);
            if (!r.ok()) return r;
            total += r.value();
        }
        return total;
    };
    return rec(root_page, 0);
}

static std::vector<IndexEntry> parse_leaf_entries(const Page& page, const IndexPageInfo& info) {
    std::vector<IndexEntry> out;
    // collect set bits
    std::vector<std::size_t> ends;
    std::size_t pos = 0;
    for (std::size_t bi = 0; bi < 453; ++bi) {
        std::uint8_t b = page.data[27 + bi];
        if (b == 0) continue;
        for (int bit = 0; bit < 8; ++bit) {
            if (b & (1 << bit)) {
                std::size_t p = bi * 8 + bit;
                ends.push_back(p);
                pos = p;
            }
        }
    }
    std::vector<std::vector<std::uint8_t>> raw;
    std::size_t last = 0;
    for (std::size_t e : ends) {
        raw.emplace_back(page.data.begin() + 480 + last, page.data.begin() + 480 + e);
        last = e;
    }
    std::vector<std::uint8_t> prefix;
    if (!raw.empty() && info.prefix_len > 0 && raw[0].size() >= info.prefix_len) {
        prefix.assign(raw[0].begin(), raw[0].begin() + info.prefix_len);
    }
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::vector<std::uint8_t> full = raw[i];
        if (i > 0) full.insert(full.begin(), prefix.begin(), prefix.end());
        if (full.size() < 4) continue;
        std::size_t keylen = full.size() - 4;
        IndexEntry entry;
        entry.key.assign(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(keylen));
        entry.data_page = read_u24_be(full.data() + keylen);
        entry.data_row = full[keylen + 3];
        out.push_back(std::move(entry));
    }
    return out;
}

static std::vector<std::pair<std::uint32_t,std::uint8_t>> parse_leaf_rowids(const Page& page, const IndexPageInfo& info) {
    std::vector<std::pair<std::uint32_t,std::uint8_t>> out;
    for (const auto& entry : parse_leaf_entries(page, info)) {
        out.push_back({entry.data_page, entry.data_row});
    }
    return out;
}

Result<std::vector<std::pair<std::uint32_t,std::uint8_t>>> collect_index_leaf_rowids(
    std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page,
    std::uint32_t tdef_page) {
    std::vector<std::pair<std::uint32_t,std::uint8_t>> out;
    std::set<std::uint32_t> visited;
    std::function<Result<void>(std::uint32_t, int)> rec = [&](std::uint32_t pgno, int depth) -> Result<void> {
        if (depth > 128) return Status(ErrorCode::CorruptFile, "index tree too deep");
        if (visited.count(pgno)) return Status(ErrorCode::CorruptFile, "index cycle");
        visited.insert(pgno);
        Page pg = read_page(pgno);
        auto info_r = parse_index_page(pg);
        if (!info_r.ok()) return info_r.status();
        const IndexPageInfo& info = info_r.value();
        if (info.tdef_page != tdef_page) return Status(ErrorCode::CorruptFile, "index tdef mismatch");
        if (info.type == 0x04) {
            auto rows = parse_leaf_rowids(pg, info);
            out.insert(out.end(), rows.begin(), rows.end());
            return Status::Ok();
        }
        for (std::uint32_t child : info.child_pages) {
            if (child == 0) continue;
            auto r = rec(child, depth + 1);
            if (!r.ok()) return r;
        }
        if (info.child_tail_page != 0) {
            auto r = rec(info.child_tail_page, depth + 1);
            if (!r.ok()) return r;
        }
        return Status::Ok();
    };
    auto r = rec(root_page, 0);
    if (!r.ok()) return r.status();
    return out;
}

Result<std::vector<IndexEntry>> collect_index_entries(
    std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page,
    std::uint32_t tdef_page) {
    std::vector<IndexEntry> out;
    std::set<std::uint32_t> visited;
    std::function<Result<void>(std::uint32_t, int)> rec = [&](std::uint32_t pgno, int depth) -> Result<void> {
        if (depth > 128) return Status(ErrorCode::CorruptFile, "index tree too deep");
        if (visited.count(pgno)) return Status(ErrorCode::CorruptFile, "index cycle");
        visited.insert(pgno);
        Page pg = read_page(pgno);
        auto info_r = parse_index_page(pg);
        if (!info_r.ok()) return info_r.status();
        const IndexPageInfo& info = info_r.value();
        if (info.tdef_page != tdef_page) return Status(ErrorCode::CorruptFile, "index tdef mismatch");
        if (info.type == 0x04) {
            auto entries = parse_leaf_entries(pg, info);
            out.insert(out.end(), std::make_move_iterator(entries.begin()),
                       std::make_move_iterator(entries.end()));
            return Status::Ok();
        }
        for (std::uint32_t child : info.child_pages) {
            if (child == 0) continue;
            auto r = rec(child, depth + 1);
            if (!r.ok()) return r;
        }
        if (info.child_tail_page != 0) {
            auto r = rec(info.child_tail_page, depth + 1);
            if (!r.ok()) return r;
        }
        return Status::Ok();
    };
    auto r = rec(root_page, 0);
    if (!r.ok()) return r.status();
    return out;
}

namespace {

struct BuildEntry {
    std::vector<std::uint8_t> key;
    std::uint32_t page;
    std::uint8_t row;
};

size_t common_prefix(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    size_t n = std::min(a.size(), b.size());
    size_t p = 0;
    while (p < n && a[p] == b[p]) ++p;
    return p;
}

} // anon

namespace {

// Collect every page reachable from `root` (root first, then depth-first).
// Used by rebuild_index() so an existing tree is rewritten in place instead
// of being abandoned and leaked on every rebuild.
void collect_index_tree(const std::function<Page(std::uint32_t)>& read_page,
                        std::uint32_t root, std::vector<std::uint32_t>& out) {
    std::vector<std::uint32_t> stack{root};
    std::set<std::uint32_t> seen;
    while (!stack.empty()) {
        std::uint32_t p = stack.back();
        stack.pop_back();
        if (p == 0 || !seen.insert(p).second) continue;
        Page pg = read_page(p);
        if (pg.type() != 0x03 && pg.type() != 0x04) continue;
        auto info = parse_index_page(pg);
        if (!info.ok()) continue;
        out.push_back(p);
        if (pg.type() == 0x03) {
            for (auto it = info.value().child_pages.rbegin();
                 it != info.value().child_pages.rend(); ++it) {
                stack.push_back(*it);
            }
            if (info.value().child_tail_page != 0)
                stack.push_back(info.value().child_tail_page);
        }
    }
}

} // anon

Result<std::uint32_t> rebuild_index(TableDef& table, IndexDef& idx,
                                   const std::vector<Row>& rows,
                                   std::vector<Page>& pages) {
    // Every page that belongs to this index must be marked in the index's
    // owned-pages usage map (Jackcess IndexData keeps only an owned map,
    // there is no free-space map for indexes).
    auto mark_owned = [&](std::uint32_t page_no) {
        if (idx.owned_page == 0) return;
        (void)usage_map_set(pages, idx.owned_page, idx.owned_row, page_no, true);
    };
    // Reuse the pages of the current tree before appending new ones.  Without
    // this, every rebuild (e.g. the erase loop used to clear a table) leaked
    // the whole previous index, leaving "used but unowned" pages behind.
    std::vector<std::uint32_t> old_pages;
    collect_index_tree([&](std::uint32_t n) {
        if (n >= pages.size()) { Page p; p.number = n; p.data.fill(0); return p; }
        return pages[n];
    }, idx.root_page, old_pages);
    std::size_t reuse_pos = 0;
    auto take_page = [&]() -> std::uint32_t {
        while (reuse_pos < old_pages.size()) {
            std::uint32_t p = old_pages[reuse_pos++];
            if (p < pages.size()) return p;
        }
        std::uint32_t n = alloc_page(pages);
        if (n != 0) mark_owned(n);
        return n;
    };
    // Pages of the old tree that the rebuilt tree did not need are genuinely
    // free: clear them and drop them from the global usage map so validators
    // and compacters agree they can be reused.
    auto release_unused = [&]() -> Status {
        for (; reuse_pos < old_pages.size(); ++reuse_pos) {
            std::uint32_t p = old_pages[reuse_pos];
            if (p < 2 || p >= pages.size()) continue;
            pages[p].data.fill(0);
            pages[p].dirty = true;
            // A released page must leave BOTH maps: global (free) and this
            // index's owned map.  Clearing only the global bit left stale
            // owned bits that other readers would attribute to this index.
            if (idx.owned_page != 0) {
                auto st = usage_map_set(pages, idx.owned_page, idx.owned_row, p, false);
                if (!st.ok()) return st;
            }
            auto st = global_set_page_used(pages, p, false);
            if (!st.ok()) return st;
        }
        return Status::Ok();
    };
    std::vector<BuildEntry> entries;
    for (const auto& r : rows) {
        if (idx.ignore_nulls && index_entry_is_null(table, idx, r.values)) continue;
        auto k = encode_index_key(table, idx, r.values);
        if (!k.ok()) return k.status();
        entries.push_back({k.value(), r.page_number, (std::uint8_t)r.slot_index});
    }
    std::sort(entries.begin(), entries.end(), [](const BuildEntry&a, const BuildEntry&b){
        if (a.key != b.key) return a.key < b.key;
        if (a.page != b.page) return a.page < b.page;
        return a.row < b.row;
    });
    {
        std::uint32_t distinct = 0;
        for (std::size_t e = 0; e < entries.size(); ++e)
            if (e == 0 || entries[e].key != entries[e - 1].key) ++distinct;
        idx.unique_entry_count = distinct;
    }

    if (entries.empty()) {
        // Reuse the existing root leaf when possible; otherwise allocate one.
        // Never append a usage-map row to an arbitrary data page (that is a
        // table-data / catalog page and would corrupt its slot array).
        std::uint32_t root = take_page();
        if (root == 0) return Status(ErrorCode::DatabaseFull, "no page");
        Page& pg = pages[root];
        pg.data.fill(0);
        pg.data[0] = 0x04; pg.data[1] = 0x01;
        write_u16_le(pg.data.data() + 2, 3616);
        write_u32_le(pg.data.data() + 4, table.tdef_page);
        write_u16_le(pg.data.data() + 24, 0);
        pg.data[26] = 0;
        idx.root_page = root;
        mark_owned(root);
        auto rst = release_unused();
        if (!rst.ok()) return rst;
        return root;
    }

    // Build leaves
    std::vector<std::uint32_t> current;
    std::vector<std::vector<std::uint8_t>> current_max;
    size_t i = 0;
    while (i < entries.size()) {
        size_t j = i + 1;
        size_t prefix = (j < entries.size()) ? common_prefix(entries[i].key, entries[j].key) : entries[i].key.size();
        // greedily add
        while (j < entries.size()) {
            size_t newprefix = prefix;
            // update prefix with entries[j]
            newprefix = std::min(newprefix, common_prefix(entries[i].key, entries[j].key));
            // compute compressed size for i..j
            size_t sz = entries[i].key.size() + 4;
            for (size_t k = i + 1; k <= j; ++k) {
                sz += entries[k].key.size() - newprefix + 4;
            }
            if (sz <= 3616) {
                prefix = newprefix;
                ++j;
            } else {
                break;
            }
        }
        if (j == i) ++j;
        // write leaf
        std::uint32_t leafno = take_page();
        if (leafno == 0) return Status(ErrorCode::DatabaseFull, "no page");
        mark_owned(leafno);
        Page& pg = pages[leafno];
        pg.data[0] = 0x04; pg.data[1] = 0x01;
        write_u32_le(pg.data.data() + 4, table.tdef_page);
        write_u16_le(pg.data.data() + 24, (std::uint16_t)prefix);
        pg.data[26] = 0;
        // mask zeros
        for (int m = 27; m < 480; ++m) pg.data[m] = 0;
        size_t pos = 0;
        bool first = true;
        for (size_t k = i; k < j; ++k) {
            std::vector<std::uint8_t> entry;
            if (first) entry = entries[k].key;
            else {
                entry.insert(entry.end(), entries[k].key.begin() + prefix, entries[k].key.end());
            }
            // row id: 3-byte page (big-endian) + 1-byte row
            std::uint8_t pid[3];
            pid[0] = (entries[k].page >> 16) & 0xFF;
            pid[1] = (entries[k].page >> 8) & 0xFF;
            pid[2] = entries[k].page & 0xFF;
            entry.insert(entry.end(), pid, pid + 3);
            entry.push_back(entries[k].row);
            if (pos + entry.size() > 3616) return Status(ErrorCode::InternalError, "index entry exceeds page");
            std::memcpy(pg.data.data() + 480 + pos, entry.data(), entry.size());
            pos += entry.size();
            // set mask bit at pos
            pg.data[27 + (pos / 8)] |= (1 << (pos % 8));
            first = false;
        }
        // free_space
        write_u16_le(pg.data.data() + 2, (std::uint16_t)(4096 - (480 + pos)));
        // max key+rowid
        std::vector<std::uint8_t> maxkey = entries[j-1].key;
        std::uint8_t rid[4];
        rid[0] = (entries[j-1].page >> 16) & 0xFF;
        rid[1] = (entries[j-1].page >> 8) & 0xFF;
        rid[2] = entries[j-1].page & 0xFF;
        rid[3] = entries[j-1].row;
        maxkey.insert(maxkey.end(), rid, rid + 4);
        current.push_back(leafno);
        current_max.push_back(maxkey);
        i = j;
    }

    // link leaves
    for (size_t li = 0; li < current.size(); ++li) {
        if (li > 0) write_u32_le(pages[current[li]].data.data() + 12, current[li-1]);
        else write_u32_le(pages[current[li]].data.data() + 12, 0);
        if (li + 1 < current.size()) write_u32_le(pages[current[li]].data.data() + 16, current[li+1]);
        else write_u32_le(pages[current[li]].data.data() + 16, 0);
    }

    // build nodes
    int level = 1;
    while (current.size() > 1) {
        std::vector<std::uint32_t> next_level;
        std::vector<std::vector<std::uint8_t>> next_max;
        size_t i = 0;
        while (i < current.size()) {
            size_t j = i + 1;
            // greedily add children
            while (j < current.size()) {
                // number of separators if we include child j: (j - i) (children count = j-i+1, entries=j-i)
                size_t nsep = j - i;
                // compute prefix over separators for children i..j-1
                size_t prefix = 0;
                if (nsep > 0) {
                    // separator key for child i = current_max[i] without last 4
                    std::vector<std::uint8_t> firstsep(current_max[i].begin(), current_max[i].end() - 4);
                    prefix = firstsep.size();
                    for (size_t s = i + 1; s < j; ++s) {
                        std::vector<std::uint8_t> sep(current_max[s].begin(), current_max[s].end() - 4);
                        prefix = std::min(prefix, common_prefix(firstsep, sep));
                        // need common across all; recompute properly:
                    }
                    // recompute prefix across all separators
                    prefix = (current_max[i].size() >= 4) ? (current_max[i].size() - 4) : 0;
                    for (size_t s = i + 1; s < j; ++s) {
                        std::vector<std::uint8_t> sepa(current_max[s].begin(), current_max[s].end() - 4);
                        std::vector<std::uint8_t> sepb(current_max[i].begin(), current_max[i].end() - 4);
                        prefix = std::min(prefix, common_prefix(sepa, sepb));
                    }
                }
                // compressed size:
                size_t sz = 0;
                // first separator full + others suffix
                if (nsep > 0) {
                    std::vector<std::uint8_t> firstsep(current_max[i].begin(), current_max[i].end() - 4);
                    sz = firstsep.size();
                    for (size_t s = i + 1; s < j; ++s) {
                        std::vector<std::uint8_t> sep(current_max[s].begin(), current_max[s].end() - 4);
                        sz += sep.size() - prefix;
                    }
                    sz += 8 * nsep; // 3 page +1 row +4 child per entry
                }
                if (sz <= 3616) {
                    ++j;
                } else {
                    break;
                }
            }
            if (j == i + 1) {
                // need at least two children per node; if only one left, attach to previous? For simplicity, if last single, merge into previous node by extending? We'll just create node with one child (0 entries) tail=child, but then parent useless. Instead, if i>0 and j==current.size() and (j-i)==1, append child to previous node? Complex. For now, create node with one child.
            }
            size_t child_count = j - i;
            std::uint32_t nodeno = take_page();
            if (nodeno == 0) return Status(ErrorCode::DatabaseFull, "no page");
            mark_owned(nodeno);
            Page& pg = pages[nodeno];
            pg.data[0] = 0x03; pg.data[1] = 0x01;
            // prefix over separators (child_count-1)
            size_t nsep = child_count > 0 ? child_count - 1 : 0;
            size_t prefix = 0;
            if (nsep > 0) {
                std::vector<std::uint8_t> firstsep(current_max[i].begin(), current_max[i].end() - 4);
                prefix = firstsep.size();
                for (size_t s = i + 1; s < i + nsep; ++s) {
                    std::vector<std::uint8_t> sep(current_max[s].begin(), current_max[s].end() - 4);
                    prefix = std::min(prefix, common_prefix(firstsep, sep));
                }
                // recompute properly across all
                prefix = (current_max[i].size() >= 4) ? (current_max[i].size() - 4) : 0;
                for (size_t s = i + 1; s < i + nsep; ++s) {
                    std::vector<std::uint8_t> sepa(current_max[s].begin(), current_max[s].end() - 4);
                    std::vector<std::uint8_t> sepb(current_max[i].begin(), current_max[i].end() - 4);
                    prefix = std::min(prefix, common_prefix(sepa, sepb));
                }
            }
            write_u16_le(pg.data.data() + 24, (std::uint16_t)prefix);
            pg.data[26] = (std::uint8_t)level;
            write_u32_le(pg.data.data() + 4, table.tdef_page);
            // mask zeros
            for (int m = 27; m < 480; ++m) pg.data[m] = 0;
            size_t pos = 0;
            bool first = true;
            for (size_t s = 0; s < nsep; ++s) {
                size_t child_idx = i + s;
                std::vector<std::uint8_t> sep(current_max[child_idx].begin(), current_max[child_idx].end() - 4);
                std::vector<std::uint8_t> entry;
                if (first) entry = sep;
                else {
                    entry.insert(entry.end(), sep.begin() + prefix, sep.end());
                }
                // row id: 3-byte page + 1-byte row from child max
                const auto& mr = current_max[child_idx];
                entry.insert(entry.end(), mr.end() - 4, mr.end() - 1); // 3 bytes
                entry.push_back(mr.back()); // 1 byte
                // child page u32 BE
                std::uint8_t cb[4];
                std::uint32_t cp = current[child_idx];
                cb[0] = (cp >> 24) & 0xFF;
                cb[1] = (cp >> 16) & 0xFF;
                cb[2] = (cp >> 8) & 0xFF;
                cb[3] = cp & 0xFF;
                entry.insert(entry.end(), cb, cb + 4);
                if (pos + entry.size() > 3616) return Status(ErrorCode::InternalError, "index entry exceeds page");
            std::memcpy(pg.data.data() + 480 + pos, entry.data(), entry.size());
                pos += entry.size();
                pg.data[27 + (pos / 8)] |= (1 << (pos % 8));
                first = false;
            }
            // child_tail_page
            std::uint32_t tail = current[j-1];
            write_u32_le(pg.data.data() + 20, tail);
            write_u16_le(pg.data.data() + 2, (std::uint16_t)(4096 - (480 + pos)));
            // max key = tail child max
            next_max.push_back(current_max[j-1]);
            next_level.push_back(nodeno);
            i = j;
        }
        current = next_level;
        current_max = next_max;
        ++level;
    }

    idx.root_page = current[0];
    {
        auto rst = release_unused();
        if (!rst.ok()) return rst;
    }
    // Every page taken above was marked owned (new pages in take_page, all
    // pages via mark_owned in the leaf/node loops); unique_entry_count was
    // computed from the sorted entries before building.  patch_tdef /
    // serialize_tdef persist both.

    return idx.root_page;
}

} // namespace jet4
#include "jet4/usage_map.h"
#include "jet4/allocator.h"
#include "jet4/endian.h"
#include "jet4/page.h"
#include <cstring>

namespace jet4 {

static std::vector<std::uint8_t> row_body(const Page& page, std::uint8_t row) {
    std::uint16_t start = page.slot_offset(row);
    std::uint16_t end = page.row_end(row);
    std::vector<std::uint8_t> body;
    // Slot offsets are 13-bit and can exceed the page in a corrupt file;
    // unguarded, assign() reads past the Page array (fuzzer-found).
    if (end > start && end <= PAGE_SIZE) {
        body.assign(page.data.begin() + start, page.data.begin() + end);
    }
    return body;
}

Result<UsageMap> read_usage_map(const Page& page, std::uint8_t row, bool is_global) {
    if (page.type() != 0x01) {
        return Status(ErrorCode::CorruptFile, "usage map not on data page");
    }
    if (page.num_rows() > (PAGE_SIZE - 14) / 2 || row >= page.num_rows()) {
        return Status(ErrorCode::CorruptFile, "row index out of range");
    }
    auto body = row_body(page, row);
    if (body.empty()) {
        return Status(ErrorCode::CorruptUsageMap, "empty map row");
    }
    UsageMap m;
    m.is_global = is_global;
    std::uint8_t type = body[0];
    if (type == 0x00) {
        if (body.size() < 5) {
            return Status(ErrorCode::CorruptUsageMap, "inline row too short");
        }
        m.is_reference = false;
        m.start_page = read_u32_le(body.data() + 1);
        m.bitmap.assign(body.begin() + 5, body.end());
    } else if (type == 0x01) {
        if (body.size() < 5) {
            return Status(ErrorCode::CorruptUsageMap, "reference row too short");
        }
        m.is_reference = true;
        for (std::size_t off = 1; off + 4 <= body.size(); off += 4) {
            std::uint32_t mp = read_u32_le(body.data() + off);
            if (mp == 0) break;
            m.map_pages.push_back(mp);
        }
    } else {
        return Status(ErrorCode::BadUsageMapType, "bad map type");
    }
    return m;
}

bool UsageMap::is_free(std::uint32_t n) const {
    if (!is_global) return false;
    if (is_reference) {
        std::uint32_t idx = n / 32736u;
        if (idx >= map_pages.size()) return true; // outside represented range
        std::uint32_t page_no = map_pages[idx];
        if (page_no == 0) return true; // zero hole treated as free above extent
        // NOTE: a reference map's free/used answer requires reading the 0x05
        // map page. This helper does not cache pages; callers that need exact
        // answers (e.g. the allocator) must consult a PageCache. For Phase 1
        // the CLI and tests read map pages directly.
        return false;
    }
    if (n < start_page) return false; // below range (shouldn't happen; global anchored at 0)
    std::uint32_t off = n - start_page;
    std::uint32_t byte = off / 8;
    std::uint32_t bit = off % 8;
    if (byte >= bitmap.size()) return true; // outside range => free
    return (bitmap[byte] >> bit) & 1;
}

bool UsageMap::is_free(std::uint32_t n, const std::function<Page(std::uint32_t)>& read_page) const {
    if (!is_global) return false;
    if (!is_reference) {
        return is_free(n);
    }
    std::uint32_t idx = n / 32736u;
    if (idx >= map_pages.size()) return true; // outside represented range
    std::uint32_t page_no = map_pages[idx];
    if (page_no == 0) return true; // zero hole treated as free above extent? global
    Page pg = read_page(page_no);
    if (pg.type() != 0x05) return true;
    std::uint32_t local = n - idx * 32736u;
    std::uint32_t byte = local / 8;
    std::uint32_t bit = local % 8;
    if (4 + byte >= 4096) return true;
    return (pg.data[4 + byte] >> bit) & 1;
}

bool is_usage_map_declaration_page(const Page& page) {
    return page.type() == 0x01 && page.tdef_page() == 0;
}

bool write_usage_map(Page& page, std::uint8_t row, const UsageMap& m) {
    if (row >= page.num_rows()) return false;
    std::uint16_t start = page.slot_offset(row);
    std::uint16_t end = page.row_end(row);
    if (end <= start || end > PAGE_SIZE) return false;
    std::size_t capacity = static_cast<std::size_t>(end - start);

    std::vector<std::uint8_t> body;
    if (m.is_reference) {
        body.push_back(0x01);
        for (std::uint32_t p : m.map_pages) {
            std::uint8_t b[4];
            write_u32_le(b, p);
            body.insert(body.end(), b, b + 4);
        }
    } else {
        body.push_back(0x00);
        std::uint8_t b[4];
        write_u32_le(b, m.start_page);
        body.insert(body.end(), b, b + 4);
        body.insert(body.end(), m.bitmap.begin(), m.bitmap.end());
    }
    if (body.size() > capacity) return false;
    std::memcpy(page.data.data() + start, body.data(), body.size());
    std::memset(page.data.data() + start + body.size(), 0, capacity - body.size());
    return true;
}

namespace {

// Append a usage-map bitmap page (page type 0x05).  The bitmap lives at
// offset 4 and is zero-filled, i.e. no page is marked.
std::uint32_t append_bitmap_page(std::vector<Page>& pages) {
    // Reuse a freed page when one exists (the allocator zeroes it);
    // append only at EOF.  Append-only segments stranded every rebuild's
    // map pages at EOF, defeating compaction's trailing trim.
    std::uint32_t n = alloc_page(pages);
    pages[n].data[0] = 0x05;
    pages[n].data[1] = 0x01;
    // The segment page itself must be marked USED in the global map:
    // Jet/DAO validates this on open and rejects the database when a
    // referenced map page is marked free (Jackcess tolerates it, which
    // hid this in cross-checks).  Recursion terminates: global-map
    // promotion allocates its segments via allocator.cpp, not here.
    (void)global_set_page_used(pages, n, true);
    return n;
}

Status set_bitmap_bit(std::vector<Page>& pages, std::uint32_t bitmap_page,
                      std::uint32_t target, bool used) {
    if (bitmap_page == 0 || bitmap_page >= pages.size()) {
        return Status(ErrorCode::CorruptUsageMap, "bad bitmap page");
    }
    std::uint32_t byte = 4 + (target / 8) % 4092;
    std::uint32_t bit = target % 8;
    if (used) {
        pages[bitmap_page].data[byte] |= static_cast<std::uint8_t>(1u << bit);
    } else {
        pages[bitmap_page].data[byte] &= static_cast<std::uint8_t>(~(1u << bit));
    }
    return Status::Ok();
}

} // anon

Status usage_map_set(std::vector<Page>& pages, std::uint32_t map_page_no,
                     std::uint8_t map_row, std::uint32_t target, bool used) {
    if (map_page_no == 0 || map_page_no >= pages.size()) {
        return Status(ErrorCode::CorruptUsageMap, "usage map page out of range");
    }
    Page& mp = pages[map_page_no];
    auto mr = read_usage_map(mp, map_row, false);
    if (!mr.ok()) return mr.status();
    UsageMap m = mr.value();

    std::uint16_t row_start = mp.slot_offset(map_row);
    std::uint16_t row_end = mp.row_end(map_row);
    if (row_end <= row_start) return Status(ErrorCode::CorruptUsageMap, "bad usage map row");
    std::size_t row_len = static_cast<std::size_t>(row_end - row_start);

    if (!m.is_reference) {
        std::uint32_t max_pages = static_cast<std::uint32_t>(m.bitmap.size()) * 8u;
        if (target >= m.start_page && target < m.start_page + max_pages) {
            std::uint32_t off = target - m.start_page;
            if (used) m.bitmap[off / 8] |= static_cast<std::uint8_t>(1u << (off % 8));
            else      m.bitmap[off / 8] &= static_cast<std::uint8_t>(~(1u << (off % 8)));
            if (!write_usage_map(mp, map_row, m)) {
                return Status(ErrorCode::CorruptUsageMap, "usage map row too small");
            }
            return Status::Ok();
        }
        // Re-anchor at page zero only when the shifted bitmap still fits
        // the existing row (1 type byte + 4 start bytes + bitmap).  The
        // shifted bitmap needs (start_page+max_pages)/8 bytes, which can
        // exceed both the old bitmap and the row - sizing nb by the old
        // bitmap (the previous code) overflowed the heap, and writing it
        // back would have failed anyway.  Fall through to promotion then.
        const std::size_t avail_bitmap = row_len >= 5 ? row_len - 5 : 0;
        const std::size_t need_bytes =
            (static_cast<std::size_t>(m.start_page) + max_pages + 7) / 8;
        if (target < max_pages && need_bytes <= avail_bitmap) {
            std::vector<std::uint8_t> nb(need_bytes, 0);
            for (std::uint32_t p = m.start_page; p < m.start_page + max_pages; ++p) {
                std::uint32_t old = p - m.start_page;
                if ((m.bitmap[old / 8] >> (old % 8)) & 1u) nb[p / 8] |= static_cast<std::uint8_t>(1u << (p % 8));
            }
            m.start_page = 0;
            m.bitmap.swap(nb);
            if (used) m.bitmap[target / 8] |= static_cast<std::uint8_t>(1u << (target % 8));
            else      m.bitmap[target / 8] &= static_cast<std::uint8_t>(~(1u << (target % 8)));
            if (!write_usage_map(mp, map_row, m)) {
                return Status(ErrorCode::CorruptUsageMap, "usage map row too small");
            }
            return Status::Ok();
        }

        // Promote inline map to a reference map.
        std::size_t max_refs = (row_len >= 1) ? (row_len - 1) / 4 : 0;
        std::uint32_t need_idx = target / 32736u;
        // Old bits may extend past the target's segment when start_page is
        // large; cover both ranges (bounded by row capacity).
        const std::uint32_t old_last_seg =
            max_pages ? (m.start_page + max_pages - 1) / 32736u : 0;
        if (old_last_seg > need_idx) need_idx = old_last_seg;
        if (need_idx + 1 > max_refs) {
            return Status(ErrorCode::CorruptUsageMap, "usage map reference capacity exceeded");
        }
        UsageMap ref;
        ref.is_reference = true;
        ref.map_pages.assign(need_idx + 1, 0);
        for (std::uint32_t i = 0; i <= need_idx; ++i) {
            ref.map_pages[i] = append_bitmap_page(pages);
        }
        // Copy the old inline bits into the bitmap page covering page 0.
        for (std::uint32_t p = m.start_page; p < m.start_page + max_pages; ++p) {
            std::uint32_t off = p - m.start_page;
            if ((m.bitmap[off / 8] >> (off % 8)) & 1u) {
                auto st = set_bitmap_bit(pages, ref.map_pages[p / 32736u], p % 32736u, true);
                if (!st.ok()) return st;
            }
        }
        auto st = set_bitmap_bit(pages, ref.map_pages[need_idx], target % 32736u, used);
        if (!st.ok()) return st;
        // append_bitmap_page may have reallocated `pages`; never touch the
        // pre-append `mp` reference (use-after-free corrupted the map row
        // in-place and silently dropped owned pages - export-found).
        if (!write_usage_map(pages[map_page_no], map_row, ref)) {
            return Status(ErrorCode::CorruptUsageMap, "usage map row too small for reference");
        }
        return Status::Ok();
    }

    // Reference map.
    std::size_t max_refs = (row_len >= 1) ? (row_len - 1) / 4 : 0;
    std::uint32_t idx = target / 32736u;
    if (idx + 1 > max_refs) {
        return Status(ErrorCode::CorruptUsageMap, "usage map reference capacity exceeded");
    }
    while (m.map_pages.size() <= idx) m.map_pages.push_back(0);
    if (m.map_pages[idx] == 0) {
        m.map_pages[idx] = append_bitmap_page(pages);
    }
    auto st = set_bitmap_bit(pages, m.map_pages[idx], target % 32736u, used);
    if (!st.ok()) return st;
    // Re-acquire after the possible append above (see promotion note).
    if (!write_usage_map(pages[map_page_no], map_row, m)) {
        return Status(ErrorCode::CorruptUsageMap, "usage map row too small for reference");
    }
    return Status::Ok();
}

} // namespace jet4
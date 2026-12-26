#include "jet4/allocator.h"
#include "jet4/usage_map.h"
#include "jet4/endian.h"
#include <algorithm>
#include <cstring>
#include <vector>
#include <cstdio>

namespace jet4 {

std::uint32_t append_page(std::vector<Page>& pages) {
    std::uint32_t n = static_cast<std::uint32_t>(pages.size());
    pages.resize(n + 1);
    pages[n].number = n;
    pages[n].data.fill(0);
    pages[n].dirty = true;
    return n;
}

namespace {
// Read global map from page 1 row 0
UsageMap read_global(const Page& p1) {
    auto gm = read_usage_map(p1, 0, true);
    if (gm.ok()) return gm.value();
    UsageMap m; m.is_reference = false; m.start_page = 0; m.bitmap.assign(64, 0xFF); return m;
}

std::uint32_t alloc_bitmap_page(std::vector<Page>& pages, bool initial_free) {
    std::uint32_t n = append_page(pages);
    pages[n].data[0] = 0x05;
    pages[n].data[1] = 0x01;
    if (initial_free) {
        for (std::size_t i = 4; i < PAGE_SIZE; ++i) pages[n].data[i] = 0xFF;
    }
    return n;
}

void set_global_bit(std::vector<Page>& pages, std::uint32_t bitmap_page,
                    std::uint32_t page_in_bitmap, bool used) {
    if (bitmap_page == 0 || bitmap_page >= pages.size()) return;
    std::uint32_t byte = 4 + page_in_bitmap / 8;
    std::uint32_t bit = page_in_bitmap % 8;
    if (byte >= PAGE_SIZE) return;
    if (used) pages[bitmap_page].data[byte] &= static_cast<std::uint8_t>(~(1u << bit));
    else      pages[bitmap_page].data[byte] |= static_cast<std::uint8_t>(1u << bit);
}
} // anon

Status global_set_page_used(std::vector<Page>& pages, std::uint32_t page, bool used) {
    if (pages.size() < 2) return Status(ErrorCode::CorruptUsageMap, "no global usage map");
    auto mr = read_usage_map(pages[1], 0, true);
    if (!mr.ok()) return mr.status();
    UsageMap m = mr.value();

    if (!m.is_reference) {
        std::uint32_t max_pages = static_cast<std::uint32_t>(m.bitmap.size()) * 8u;
        if (m.start_page == 0 && page < max_pages) {
            std::uint32_t byte = page / 8;
            std::uint32_t bit = page % 8;
            if (used) m.bitmap[byte] &= static_cast<std::uint8_t>(~(1u << bit));
            else      m.bitmap[byte] |= static_cast<std::uint8_t>(1u << bit);
            if (!write_usage_map(pages[1], 0, m)) {
                return Status(ErrorCode::CorruptUsageMap, "global map row too small");
            }
            return Status::Ok();
        }
        // Promote to a reference map.  Existing pages up to the current
        // frontier are treated as used; everything beyond stays free.
        std::uint16_t start = pages[1].slot_offset(0);
        std::uint16_t end = pages[1].row_end(0);
        std::size_t row_len = (end > start) ? static_cast<std::size_t>(end - start) : 0;
        std::size_t max_refs = (row_len >= 1) ? (row_len - 1) / 4 : 0;
        std::uint32_t need_idx = page / 32736u;
        if (need_idx + 1 > max_refs) {
            return Status(ErrorCode::CorruptUsageMap, "global reference map too small");
        }
        UsageMap ref;
        ref.is_reference = true;
        ref.map_pages.assign(need_idx + 1, 0);
        for (std::uint32_t i = 0; i <= need_idx; ++i) {
            ref.map_pages[i] = alloc_bitmap_page(pages, true);
        }
        // Preserve the old inline map exactly.  Global usage-map bits are the
        // inverse of table usage maps: set means free, clear means used.
        std::uint32_t old_max = static_cast<std::uint32_t>(m.bitmap.size()) * 8u;
        for (std::uint32_t p = m.start_page; p < m.start_page + old_max; ++p) {
            std::uint32_t off = p - m.start_page;
            if (((m.bitmap[off / 8] >> (off % 8)) & 1u) == 0u) {
                set_global_bit(pages, ref.map_pages[p / 32736u], p % 32736u, true);
            }
        }
        set_global_bit(pages, ref.map_pages[need_idx], page % 32736u, used);
        // Segment pages themselves are used pages: clear their bits in
        // the new global bitmap (Jet/DAO rejects free-marked segments).
        for (std::uint32_t segp : ref.map_pages) {
            const std::uint32_t segi = segp / 32736u;
            if (segi < ref.map_pages.size())
                set_global_bit(pages, ref.map_pages[segi], segp % 32736u, true);
        }
        if (!write_usage_map(pages[1], 0, ref)) {
            return Status(ErrorCode::CorruptUsageMap, "global map row too small for reference");
        }
        return Status::Ok();
    }

    std::uint16_t start = pages[1].slot_offset(0);
    std::uint16_t end = pages[1].row_end(0);
    std::size_t row_len = (end > start) ? static_cast<std::size_t>(end - start) : 0;
    std::size_t max_refs = (row_len >= 1) ? (row_len - 1) / 4 : 0;
    std::uint32_t idx = page / 32736u;
    if (idx + 1 > max_refs) {
        return Status(ErrorCode::CorruptUsageMap, "global reference map too small");
    }
    while (m.map_pages.size() <= idx) m.map_pages.push_back(0);
    if (m.map_pages[idx] == 0) {
        m.map_pages[idx] = alloc_bitmap_page(pages, true);
        const std::uint32_t segp = m.map_pages[idx];
        const std::uint32_t segi = segp / 32736u;
        set_global_bit(pages,
                       segi < m.map_pages.size() ? m.map_pages[segi] : segp,
                       segp % 32736u, true);
    }
    set_global_bit(pages, m.map_pages[idx], page % 32736u, used);
    if (!write_usage_map(pages[1], 0, m)) {
        return Status(ErrorCode::CorruptUsageMap, "global map row too small for reference");
    }
    return Status::Ok();
}

std::uint32_t alloc_page(std::vector<Page>& pages) {
    // Reuse a page already returned to the global free pool (by
    // Table::clear, drop_table, index rebuild, ...) before growing the
    // file.  Without reuse every clear+rebuild cycle appended a full copy
    // of the table at EOF and left the old pages as deleted-row husks in
    // the owned map - rebuilt tables ended up at ~2x their native page
    // count, which blows Jet's lock budget when Access/Bahi-Khata scans
    // the table during a voucher save.
    {
        auto r = GlobalAllocator(pages).allocate();
        if (r.ok()) return r.value();
    }
    std::uint32_t n = append_page(pages);
    (void)global_set_page_used(pages, n, true);
    return n;
}

GlobalAllocator::GlobalAllocator(std::vector<Page>& pages) : pages_(pages) {}

std::uint32_t GlobalAllocator::capacity() const {
    if (pages_.size() < 2) return 0;
    UsageMap m = read_global(pages_[1]);
    if (m.is_reference) return (std::uint32_t)m.map_pages.size() * 32736u;
    return m.start_page + (std::uint32_t)m.bitmap.size() * 8;
}

std::uint32_t GlobalAllocator::find_free() const {
    if (pages_.size() < 2) return 0;
    UsageMap m = read_global(pages_[1]);
    if (m.is_reference) {

        for (std::size_t mi = 0; mi < m.map_pages.size(); ++mi) {
            std::uint32_t mp = m.map_pages[mi];
            if (mp == 0 || mp >= pages_.size()) continue;
            for (int i = 4; i < PAGE_SIZE; ++i) {
                std::uint8_t b = pages_[mp].data[i];
                if (b != 0) {
                    for (int j = 0; j < 8; ++j) {
                        if ((b >> j) & 1) {
                            std::uint32_t n = (std::uint32_t)(mi * 32736 + (i - 4) * 8 + j);
                            if (n < 2) continue;
                            // skip map pages
                            bool ismap = false;
                            for (std::uint32_t mpp : m.map_pages) if (mpp == n) { ismap = true; break; }
                            if (ismap) continue;
                            if (n < pages_.size() + 32736) return n;
                        }
                    }
                }
            }
        }
        // debug
        return 0;
    }
    std::uint32_t cap = m.start_page + (std::uint32_t)m.bitmap.size() * 8;
    for (std::uint32_t n = 2; n < cap; ++n) {
        if (m.is_free(n)) return n;
    }
    return 0;
}

bool GlobalAllocator::is_free(std::uint32_t n) const {
    if (pages_.size() < 2 || n >= pages_.size()) return false;
    UsageMap m = read_global(pages_[1]);
    return m.is_free(n);
}

// Promote inline global map to reference if needed, adding map pages.
static void ensure_capacity(std::vector<Page>& pages, std::uint32_t need) {
    if (pages.size() < 2) return;
    UsageMap m = read_global(pages[1]);
    if (m.is_reference) {
        while ((std::uint32_t)m.map_pages.size() * 32736u < need) {
            // allocate a map page
            std::uint32_t np = (std::uint32_t)pages.size();
            pages.resize(np + 1);
            pages[np].number = np;
            pages[np].data.fill(0);
            pages[np].data[0] = 0x05;
            pages[np].data[1] = 0x01;
            for (int i = 4; i < PAGE_SIZE; ++i) pages[np].data[i] = 0xFF;
            m.map_pages.push_back(np);
            {
                const std::uint32_t segi = np / 32736u;
                set_global_bit(pages,
                               segi < m.map_pages.size() ? m.map_pages[segi] : np,
                               np % 32736u, true);
            }
        }
        // write back reference map header
        std::vector<std::uint8_t> body;
        body.push_back(0x01);
        for (std::uint32_t p : m.map_pages) {
            for (int i = 0; i < 4; ++i) body.push_back((std::uint8_t)((p >> (i*8)) & 0xFF));
        }
        std::uint16_t slot = pages[1].slot_raw(0);
        if (slot == 0) return;
        std::uint16_t start = slot & 0x1FFF;
        if (start <= PAGE_SIZE && body.size() <= (std::size_t)(PAGE_SIZE - start)) {
            std::memcpy(pages[1].data.data() + start, body.data(), body.size());
            // zero trailing
            for (std::size_t i = body.size(); i < (std::size_t)(4096 - start); ++i) pages[1].data.data()[start + i] = 0;
        }
        return;
    }
    // inline: capacity
    std::uint32_t cap = m.start_page + (std::uint32_t)m.bitmap.size() * 8;
    if (need <= cap) return;
    // promote to reference
    // allocate one map page
    std::uint32_t mpage = (std::uint32_t)pages.size();
    pages.resize(mpage + 1);
    pages[mpage].number = mpage;
    pages[mpage].data.fill(0);
    pages[mpage].data[0] = 0x05;
    pages[mpage].data[1] = 0x01;
    for (std::size_t i = 0; i < m.bitmap.size() && (4 + i) < PAGE_SIZE; ++i) {
        pages[mpage].data[4 + i] = m.bitmap[i];
    }
    // set bits beyond original capacity as free (1) in map page
    for (std::size_t i = m.bitmap.size(); i < 4092 && (4 + i) < PAGE_SIZE; ++i) {
        pages[mpage].data[4 + i] = 0xFF;
    }
    if (mpage < 32736u) set_global_bit(pages, mpage, mpage % 32736u, true);
    // update page 1 row 0 to reference format
    std::vector<std::uint8_t> body;
    body.push_back(0x01);
    for (int i = 0; i < 4; ++i) body.push_back((std::uint8_t)((mpage >> (i*8)) & 0xFF));
    std::uint16_t slot = pages[1].slot_raw(0);
    if (slot != 0) {
        std::uint16_t start = slot & 0x1FFF;
        if (start <= PAGE_SIZE && body.size() <= (std::size_t)(PAGE_SIZE - start)) {
            std::memcpy(pages[1].data.data() + start, body.data(), body.size());
            // zero trailing
            for (std::size_t i = body.size(); i < (std::size_t)(4096 - start); ++i) pages[1].data.data()[start + i] = 0;
        }
    }
}

Result<std::uint32_t> GlobalAllocator::allocate() {
    std::uint32_t n = find_free();
    if (n == 0) {
        std::uint32_t need = (std::uint32_t)pages_.size() + 1;
        ensure_capacity(pages_, need);
        n = find_free();
    }
    if (n == 0) {
        std::uint32_t np = (std::uint32_t)pages_.size();
        ensure_capacity(pages_, np + 1);
        n = find_free();
        if (n == 0) return Status(ErrorCode::DatabaseFull, "no free pages");
    }
    if (n == 1) return Status(ErrorCode::InternalError, "allocator returned page 1");
    if (n >= pages_.size()) {
        pages_.resize(n + 1);
        pages_[n].number = n;
        pages_[n].data.fill(0);
    }
    auto st = mark_used(n);
    if (!st.ok()) return st;
    return n;
}

Status GlobalAllocator::mark_used(std::uint32_t n) {
    if (pages_.size() < 2) return Status(ErrorCode::CorruptUsageMap, "no global map");
    UsageMap m = read_global(pages_[1]);
    if (m.is_reference) {
        std::uint32_t mi = n / 32736u;
        if (mi >= m.map_pages.size()) {
            ensure_capacity(pages_, n + 1);
            m = read_global(pages_[1]);
            mi = n / 32736u;
            if (mi >= m.map_pages.size()) return Status(ErrorCode::CorruptUsageMap, "map page missing");
        }
        std::uint32_t mp = m.map_pages[mi];
        if (mp == 0 || mp >= pages_.size()) return Status(ErrorCode::CorruptUsageMap, "bad map page");
        std::uint32_t off = n - mi * 32736u;
        std::uint32_t byte = off / 8 + 4;
        std::uint32_t bit = off % 8;
        pages_[mp].data[byte] &= ~(1u << bit);
        pages_[n].data.fill(0);
        return Status::Ok();
    }
    std::uint32_t off = n - m.start_page;
    std::uint32_t byte = off / 8;
    std::uint32_t bit = off % 8;
    if (byte >= m.bitmap.size()) {
        ensure_capacity(pages_, n + 1);
        m = read_global(pages_[1]);
        off = n - m.start_page;
        byte = off / 8;
        bit = off % 8;
        if (byte >= m.bitmap.size()) return Status(ErrorCode::CorruptUsageMap, "page outside global map");
    }
    // update page 1 inline map
    // find slot
    std::uint16_t slot = pages_[1].slot_raw(0);
    if (slot == 0) return Status(ErrorCode::CorruptUsageMap, "empty slot");
    std::uint16_t start = slot & 0x1FFF;
    // rebuild body
    m.bitmap[byte] &= ~(1u << bit);
    std::vector<std::uint8_t> body;
    body.push_back(0x00);
    for (int i = 0; i < 4; ++i) body.push_back((std::uint8_t)((m.start_page >> (i*8)) & 0xFF));
    body.insert(body.end(), m.bitmap.begin(), m.bitmap.end());
    if (start > PAGE_SIZE || body.size() > (std::size_t)(PAGE_SIZE - start)) return Status(ErrorCode::CorruptUsageMap, "row too small");
    std::memcpy(pages_[1].data.data() + start, body.data(), body.size());
    pages_[n].data.fill(0);
    return Status::Ok();
}

Status GlobalAllocator::free_page(std::uint32_t n) {
    if (n == 0 || n == 1) return Status(ErrorCode::InvalidArgument, "cannot free page 0 or 1");
    if (n >= pages_.size()) return Status(ErrorCode::InvalidArgument, "page out of range");
    UsageMap m = read_global(pages_[1]);
    if (m.is_reference) {
        std::uint32_t mi = n / 32736u;
        if (mi >= m.map_pages.size()) return Status(ErrorCode::CorruptUsageMap, "map page missing");
        std::uint32_t mp = m.map_pages[mi];
        if (mp == 0 || mp >= pages_.size()) return Status(ErrorCode::CorruptUsageMap, "bad map page");
        std::uint32_t off = n - mi * 32736u;
        std::uint32_t byte = off / 8 + 4;
        std::uint32_t bit = off % 8;
        pages_[mp].data[byte] |= (1u << bit);
        pages_[n].data.fill(0);
        return Status::Ok();
    }
    std::uint32_t off = n - m.start_page;
    std::uint32_t byte = off / 8;
    std::uint32_t bit = off % 8;
    if (byte >= m.bitmap.size()) return Status(ErrorCode::CorruptUsageMap, "page outside global map");
    m.bitmap[byte] |= (1u << bit);
    std::uint16_t slot = pages_[1].slot_raw(0);
    if (slot == 0) return Status(ErrorCode::CorruptUsageMap, "empty slot");
    std::uint16_t start = slot & 0x1FFF;
    std::vector<std::uint8_t> body;
    body.push_back(0x00);
    for (int i = 0; i < 4; ++i) body.push_back((std::uint8_t)((m.start_page >> (i*8)) & 0xFF));
    body.insert(body.end(), m.bitmap.begin(), m.bitmap.end());
    if (start > PAGE_SIZE || body.size() > (std::size_t)(PAGE_SIZE - start)) return Status(ErrorCode::CorruptUsageMap, "row too small");
    std::memcpy(pages_[1].data.data() + start, body.data(), body.size());
    pages_[n].data.fill(0);
    return Status::Ok();
}

} // namespace jet4
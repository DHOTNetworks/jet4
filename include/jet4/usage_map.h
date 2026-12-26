#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>
#include "jet4/status.h"
#include "jet4/page.h"

namespace jet4 {

struct UsageMap {
    bool is_global = false;
    bool is_reference = false;
    // inline
    std::uint32_t start_page = 0;
    std::vector<std::uint8_t> bitmap;
    // reference
    std::vector<std::uint32_t> map_pages;
    std::uint32_t page_count = 0; // for global free computation

    // covered pages for inline
    std::uint32_t covered_pages() const {
        if (is_reference) {
            return static_cast<std::uint32_t>(map_pages.size()) * 32736u;
        }
        return start_page + static_cast<std::uint32_t>(bitmap.size() * 8);
    }
    bool is_free(std::uint32_t n) const; // global only (inline only)
    bool is_free(std::uint32_t n, const std::function<Page(std::uint32_t)>& read_page) const; // global only
};

// read a map from a data page row
Result<UsageMap> read_usage_map(const Page& page, std::uint8_t row, bool is_global);

// Serialize `m` back into the row it was read from.  Returns false when the
// encoded body would not fit the row's existing length.
bool write_usage_map(Page& page, std::uint8_t row, const UsageMap& m);

// Mark `target` as used/free in the usage-map declaration stored at
// (map_page_no, map_row).  Handles inline maps, inline range growth and
// promotion to a reference map (allocating 0x05 bitmap pages as needed).
// Only table/index/lval maps should use this; the global map has its own
// allocator in allocator.h.
Status usage_map_set(std::vector<Page>& pages, std::uint32_t map_page_no,
                     std::uint8_t map_row, std::uint32_t target, bool used);

// True when a page looks like a usage-map declaration page (data page whose
// table-definition pointer is zero).  Table data pages always carry a TDEF
// page number, so this is the reliable discriminator.
bool is_usage_map_declaration_page(const Page& page);

} // namespace jet4
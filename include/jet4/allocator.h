#pragma once
#include <cstdint>
#include <functional>
#include <vector>
#include "jet4/status.h"
#include "jet4/page.h"

namespace jet4 {

// Append a new, zeroed page at the end of the database image.  No bookkeeping
// is performed; callers usually want alloc_page() instead.
std::uint32_t append_page(std::vector<Page>& pages);

// Mark a page as used/free in the database-wide usage map (page 1 row 0).
// Handles inline maps and promotes them to reference maps when they outgrow
// their inline range.
Status global_set_page_used(std::vector<Page>& pages, std::uint32_t page, bool used);

// Append a page and mark it used in the global usage map.  This is the single
// allocation primitive used by the writer paths.
std::uint32_t alloc_page(std::vector<Page>& pages);

class GlobalAllocator {
public:
    explicit GlobalAllocator(std::vector<Page>& pages);

    // Find a free page, mark it used, zero it, and return its number.
    Result<std::uint32_t> allocate();

    // Mark a page free and zero it. Page 0 and 1 are never freed.
    Status free_page(std::uint32_t n);

    bool is_free(std::uint32_t n) const;
    std::uint32_t capacity() const;

    std::uint32_t page_count() const { return (std::uint32_t)pages_.size(); }

private:
    std::vector<Page>& pages_;
    std::uint32_t find_free() const;
    Status mark_used(std::uint32_t n);
};

} // namespace jet4
#pragma once
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>

namespace jet4 {

constexpr std::size_t PAGE_SIZE = 4096;

enum class PageType : std::uint8_t {
    Invalid = 0x00,
    Data = 0x01,
    TableDef = 0x02,
    IndexNode = 0x03,
    IndexLeaf = 0x04,
    UsageMap = 0x05,
    Unknown8 = 0x08,
    Dead = 0x09,
};

inline bool is_known_page_type(std::uint8_t t) {
    return t == 0x00 || t == 0x01 || t == 0x02 || t == 0x03 ||
           t == 0x04 || t == 0x05 || t == 0x09;
}

struct Page {
    std::uint32_t number = 0;
    std::array<std::uint8_t, PAGE_SIZE> data{};
    bool dirty = false;

    std::uint8_t type() const { return data[0]; }
    std::uint8_t constant() const { return data[1]; }
    std::uint16_t free_space() const {
        return static_cast<std::uint16_t>(data[2]) |
               (static_cast<std::uint16_t>(data[3]) << 8);
    }
    std::uint32_t tdef_page() const {
        return static_cast<std::uint32_t>(data[4]) |
               (static_cast<std::uint32_t>(data[5]) << 8) |
               (static_cast<std::uint32_t>(data[6]) << 16) |
               (static_cast<std::uint32_t>(data[7]) << 24);
    }
    std::uint32_t next_tdef_page() const { return tdef_page(); } // TDEF page header offset 4 = next_tdef_page
    std::uint32_t write_stamp() const {
        return static_cast<std::uint32_t>(data[8]) |
               (static_cast<std::uint32_t>(data[9]) << 8) |
               (static_cast<std::uint32_t>(data[10]) << 16) |
               (static_cast<std::uint32_t>(data[11]) << 24);
    }
    std::uint16_t num_rows() const {
        return static_cast<std::uint16_t>(data[12]) |
               (static_cast<std::uint16_t>(data[13]) << 8);
    }
    // slot offset array starts at 14 for data pages
    std::uint16_t slot_raw(std::size_t i) const {
        // Slot array occupies bytes [14, 4096); i beyond 2040 reads past the
        // page.  Corrupt num_rows values reach here from validator loops on
        // mutated files, so return the empty-slot sentinel instead of UB
        // (assert keeps catching logic errors in debug builds).
        assert(i < (PAGE_SIZE - 14) / 2);
        if (i >= (PAGE_SIZE - 14) / 2) return 0;
        return static_cast<std::uint16_t>(data[14 + 2 * i]) |
               (static_cast<std::uint16_t>(data[15 + 2 * i]) << 8);
    }
    std::uint16_t slot_offset(std::size_t i) const { return slot_raw(i) & 0x1FFF; }
    // Row-location flag bits (Jet / Jackcess): bit 15 marks a deleted row,
    // bit 14 marks an overflow (continuation) row.  These were historically
    // swapped here, which made slot_deleted()/slot_overflow() disagree with
    // RowCodec::decode and with every other consumer.
    static constexpr std::uint16_t DELETED_ROW_MASK = 0x8000;
    static constexpr std::uint16_t OVERFLOW_ROW_MASK = 0x4000;
    bool slot_deleted(std::size_t i) const { return (slot_raw(i) & DELETED_ROW_MASK) != 0; }
    bool slot_overflow(std::size_t i) const { return (slot_raw(i) & OVERFLOW_ROW_MASK) != 0; }
    // row end for index i: 4096 if i==0 else previous slot offset
    std::uint16_t row_end(std::size_t i) const {
        if (i == 0) return PAGE_SIZE;
        return slot_offset(i - 1);
    }
    std::uint16_t row_start(std::size_t i) const { return slot_offset(i); }
};

} // namespace jet4
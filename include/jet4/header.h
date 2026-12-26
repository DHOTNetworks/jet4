#pragma once
#include <array>
#include <cstdint>
#include <string>

namespace jet4 {

constexpr std::size_t HEADER_SIZE = 2048;
constexpr std::size_t MASKED_REGION_OFFSET = 24;
constexpr std::size_t MASKED_REGION_SIZE = 128;

// Defined in header.cpp
extern const std::uint8_t BASE_HEADER_MASK[MASKED_REGION_SIZE];

struct DbHeader {
    std::uint32_t magic = 0;          // offset 0
    char signature[16]{};             // offset 4
    std::uint8_t version = 0;         // offset 20
    std::uint16_t code_page = 0;      // offset 60
    std::uint16_t encoding_key = 0;   // offset 62
    std::uint32_t sort_order = 0;     // offset 110
    // Offset 124 is NOT a page count.  Every native Jet4 file (Access -
    // and Jackcess-created - templates included) stores 0 here, and
    // Microsoft Jet/DAO rejects the whole database on open (error 3033)
    // when it is nonzero - verified against DAO.DBEngine.36.  Page count
    // is derived from the file size.  Kept only so the validator can
    // flag files written by older (buggy) writers; write_header always
    // stores 0.
    std::uint32_t reserved_124 = 0;
    // header date at 114 (8 bytes) omitted for brevity
};

DbHeader read_header(const std::uint8_t* page0);
void write_header(std::uint8_t* page0, const DbHeader& h);
void apply_header_mask(std::uint8_t* header, bool mask);

} // namespace jet4
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include "jet4/status.h"
#include "jet4/types.h"
#include "jet4/page.h"
#include "jet4/endian.h"

namespace jet4 {

struct LvalRef {
    std::uint16_t column_number = 0;
    std::uint8_t owned_row = 0;
    std::uint32_t owned_page = 0;
    std::uint8_t free_row = 0;
    std::uint32_t free_page = 0;
};

struct ColumnDef {
    std::uint16_t column_number = 0; // logical order
    std::uint16_t type = 0;
    std::uint16_t size = 0; // bytes (text/binary max)
    std::uint16_t variable_table_index = 0;
    std::uint16_t column_id = 0;
    std::uint32_t precision_scale_or_sort = 0;
    std::uint8_t flags = 0; // offset 15
    std::uint8_t ext_flags = 0; // offset 16
    std::uint16_t fixed_data_offset = 0;
    bool fixed = false;
    std::string name;

    // TDEF byte 11/12 overlap: numeric columns store precision/scale there,
    // text columns store a 16-bit sort order plus variant and version bytes.
    std::uint8_t precision() const {
        return static_cast<std::uint8_t>(precision_scale_or_sort & 0xFFu);
    }
    std::int8_t scale() const {
        return static_cast<std::int8_t>((precision_scale_or_sort >> 8) & 0xFFu);
    }
    std::uint16_t sort_order() const {
        return static_cast<std::uint16_t>(precision_scale_or_sort & 0xFFFFu);
    }
    std::int8_t sort_order_version() const {
        return static_cast<std::int8_t>((precision_scale_or_sort >> 24) & 0xFFu);
    }
    bool is_text_type() const { return type == 0x0A || type == 0x0C; }
    bool is_number_type() const { return type == 0x10; }
    bool is_long_value_type() const { return type == 0x0B || type == 0x0C; }

    // Column flag bits, matching Jackcess ColumnImpl.  Keeping these named
    // (instead of scattering 0x01/0x02 literals) is what makes the schema API
    // safe to use for DDL: each predicate is derived from the file bit that
    // Jackcess/ACE itself uses.
    bool is_fixed() const { return (flags & 0x01) != 0; }
    bool is_variable() const { return !is_fixed(); }
    bool is_updatable() const { return (flags & 0x02) != 0; }
    bool is_auto_number() const { return (flags & 0x44) != 0; }
    bool is_auto_number_guid() const { return (flags & 0x40) != 0; }
    bool is_hidden() const { return (flags & 0x10) != 0; }
    bool is_security_identifier() const { return (flags & 0x20) != 0; }
    bool is_hyperlink() const { return (flags & 0x80) != 0; }
    bool is_compressed_unicode() const { return (ext_flags & 0x01) != 0; }
    bool is_calculated() const { return (ext_flags & 0xC0) != 0; }
    bool is_complex_foreign_key() const { return (ext_flags & 0x08) != 0; }
    bool is_complex() const { return type == 0x12; }
};

struct IndexDef {
    std::uint32_t physical_index_number = 0; // 0-based among physical blocks
    // Offset of this index's 52-byte block inside the TDEF stream.  Filled in
    // by parse_tdef() and used for cheap in-place patching of root/map fields.
    std::uint32_t tdef_offset = 0;
    std::uint8_t owned_row = 0;
    std::uint32_t owned_page = 0;
    std::uint32_t root_page = 0;
    // Number of distinct key byte strings in this index (Jackcess
    // IndexData.uniqueEntryCount).  Stored in the 12-byte index row-count
    // block before the index definition blocks.
    std::uint32_t unique_entry_count = 0;
    // Offset of unique_entry_count inside the TDEF stream.  Filled in by
    // parse_tdef(); patch_tdef() writes the live value without a full rewrite.
    std::uint32_t unique_count_offset = 0;
    std::uint16_t num_columns = 0;
    std::vector<std::uint16_t> column_numbers;
    std::vector<bool> descending;
    bool unique = false;
    bool primary_key = false;
    bool ignore_nulls = false;
    bool required = false; // index flag 0x08: no null in any index column
    std::string name;
};

struct TableDef {
    std::string name;
    std::uint32_t tdef_page = 0;
    std::uint32_t row_count = 0;
    std::uint32_t last_autonumber = 0;
    std::uint16_t max_columns = 0;
    std::uint16_t num_variable_columns = 0;
    // usage maps
    std::uint8_t owned_row = 0;
    std::uint32_t owned_page = 0;
    std::uint8_t free_row = 0;
    std::uint32_t free_page = 0;
    std::vector<ColumnDef> columns;
    std::vector<IndexDef> indexes;
    std::vector<LvalRef> lval_refs; // one per memo/ole column that has LVAL
    // raw continuation count
    std::uint32_t num_pages = 1;
    std::uint32_t tdef_len = 0;
    // flags
    bool system_table = false;
};

// Parse a TDEF starting at root page. page_cache is a function to read a page by number.
Result<TableDef> parse_tdef(std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page);

// Serialize a TableDef into a chain of 0x02 pages. first_page_no is the
// page number assigned to the root (continuations follow sequentially).
std::vector<Page> serialize_tdef(const TableDef& t, std::uint32_t first_page_no = 1000);

// Rewrite a table definition into its existing TDEF page chain.  Continuation
// pages are reused; only a size change allocates or releases pages.  This is
// the structural rewrite used after schema-level changes (index splits that
// change the root page, map relocations, ...).  Updates t.num_pages.
Status write_tdef(std::vector<Page>& pages, TableDef& t);

// Update the frequently changing fields of a TDEF in place: row count,
// autonumber and each index's owned map/root page.  Returns false when the
// definition chain is malformed or a field lies outside the stream.
bool patch_tdef(std::vector<Page>& pages, const TableDef& t);

} // namespace jet4
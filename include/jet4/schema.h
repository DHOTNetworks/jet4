#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include "jet4/bytes.h"
#include "jet4/status.h"
#include "jet4/tdef.h"
#include "jet4/types.h"

namespace jet4 {

// ---------------------------------------------------------------------------
// Property maps
//
// Jet stores table/column/index properties (Description, Format, Caption,
// ValidationRule, ...) as a compressed binary blob in the MSysObjects.LvProp
// long-value column.  The blob is a sequence of blocks:
//
//   "MR2\0"                        (Jet4; "KKD\0" for Jet3)
//   block: u32 length, u16 type, payload
//     type 0x80  property-name list: repeated (u16 len, charset bytes)
//     type 0x00  default (table/database) values
//     type 0x01  column values
//     type 0x02  index values
//
// A value block starts with a name block (u32 length, then (u16, bytes) when
// length > 6) followed by values: (u16 length, u8 flags, u8 type, u16 name
// index, u16 data size, data).  This mirrors Jackcess PropertyMaps.Handler.
// ---------------------------------------------------------------------------

using PropertyValue = std::variant<std::monostate, bool, std::uint8_t,
                                   std::int16_t, std::int32_t, std::int64_t,
                                   float, double, std::string, Bytes, Guid,
                                   Numeric, Money, DateTime, ExtDateTime>;

struct Property {
    std::string name;
    std::uint8_t flags = 0;
    std::uint8_t type = 0; // Jet column type used to store the value
    PropertyValue value;
};

class PropertyMap {
public:
    bool empty() const { return properties_.empty(); }
    std::size_t size() const { return properties_.size(); }
    const std::vector<Property>& properties() const { return properties_; }

    // Case-insensitive, matching Access property lookup.
    const Property* find(const std::string& name) const;
    const Property* find(std::string_view name) const;

    const PropertyValue* value(const std::string& name) const;
    std::string text(const std::string& name, const std::string& fallback = {}) const;
    bool boolean(const std::string& name, bool fallback = false) const;
    std::optional<std::int64_t> integer(const std::string& name) const;

    void clear() { properties_.clear(); }
    void add(Property prop);

private:
    std::vector<Property> properties_;
};

// All property maps decoded from one LvProp blob.  `default_map` holds table
// (or database) properties; `columns` and `indexes` are keyed by the property
// map name (usually the column or index name).
class PropertyMaps {
public:
    bool empty() const {
        return default_map_.empty() && columns_.empty() && indexes_.empty();
    }
    const PropertyMap& default_map() const { return default_map_; }
    PropertyMap& default_map() { return default_map_; }

    const PropertyMap* column(const std::string& name) const;
    const PropertyMap* index(const std::string& name) const;
    const std::map<std::string, PropertyMap>& columns() const { return columns_; }
    const std::map<std::string, PropertyMap>& indexes() const { return indexes_; }

    PropertyMap& column(const std::string& name);
    PropertyMap& index(const std::string& name);

    // DDL helpers.  Map keys are case-insensitive, so renames preserve the
    // original property order while changing only the lookup key.
    bool rename_column(const std::string& from, const std::string& to);
    bool erase_column(const std::string& name);
    bool rename_index(const std::string& from, const std::string& to);
    bool erase_index(const std::string& name);

private:
    PropertyMap default_map_;
    std::map<std::string, PropertyMap> columns_;
    std::map<std::string, PropertyMap> indexes_;
};

// Decode an LvProp blob.  An empty blob yields empty maps.  A malformed blob
// returns CorruptFile with the offending offset in the message, never a
// silently truncated map.
Result<PropertyMaps> decode_property_maps(const Bytes& blob);

// Encode property maps back into an LvProp blob.  The inverse of
// decode_property_maps for every value type the decoder produces.
Result<Bytes> encode_property_maps(const PropertyMaps& maps);

// Windows-1252 codec used by property names/values (Jet4's default charset).
std::string decode_cp1252(const std::uint8_t* data, std::size_t len);
Bytes encode_cp1252(const std::string& text);

// ---------------------------------------------------------------------------
// Catalog
// ---------------------------------------------------------------------------

// One row of MSysObjects.  Long-value columns are kept as raw bytes so a
// compact/repair can copy them byte-for-byte even for binary property blobs.
struct CatalogObject {
    std::int32_t id = 0;
    std::int32_t parent_id = 0;
    std::string name;
    std::int16_t type = 0;
    std::uint32_t flags = 0;
    double date_create = 0.0;
    double date_update = 0.0;
    Bytes owner;
    std::string database;
    std::string connect;
    std::string foreign_name;
    Bytes rmt_short;
    Bytes rmt_long;
    Bytes lv;
    Bytes lv_prop;
    Bytes lv_module;
    Bytes lv_extra;
    std::uint32_t row_page = 0;
    std::uint16_t row_slot = 0;

    bool is_table() const { return type == 1; }
    // Jackcess DatabaseImpl.SYSTEM_OBJECT_FLAGS: a table is "normal" only when
    // neither the system nor the alternate-system flag is set.  The name is
    // deliberately not part of the rule (MSysCompactError is a normal table).
    bool is_system() const { return (flags & 0x80000002u) != 0; }
    bool is_container() const { return type == 3; }
    bool is_relationship() const { return type == 8; }
};

// System object type codes (Jackcess DatabaseImpl).
enum class CatalogType : std::int16_t {
    Table = 1,
    LinkedOdbcTable = 4,
    Query = 5,
    LinkedTable = 6,
    Relationship = 8,
    Form = -32768,
    Module = -32761,
    Macro = -32766,
    Report = -32764,
    DatabaseProperty = -32757,
    DatabaseUser = -32758,
    Container = 3,
};

struct ColumnInfo {
    ColumnDef def;
    PropertyMap properties;
};

struct IndexInfo {
    IndexDef def;
    PropertyMap properties;
};

struct TableInfo {
    CatalogObject object;
    TableDef def;
    PropertyMaps properties;
};

struct RelationshipColumn {
    std::string to_column;
    std::string from_column;
};

struct Relationship {
    std::string name;
    std::uint32_t flags = 0;
    std::string to_table;
    std::string from_table;
    std::vector<RelationshipColumn> columns;

    bool one_to_one() const { return (flags & 0x00000001) != 0; }
    bool referential_integrity() const { return (flags & 0x00000002) == 0; }
    bool cascade_updates() const { return (flags & 0x00000100) != 0; }
    bool cascade_deletes() const { return (flags & 0x00001000) != 0; }
    bool cascade_null_on_delete() const { return (flags & 0x00002000) != 0; }
    bool left_outer_join() const { return (flags & 0x01000000) != 0; }
    bool right_outer_join() const { return (flags & 0x02000000) != 0; }
};

// Metadata supplied when creating a table so that a compact/repair can carry
// the original catalog row (dates, owner, flags, property blobs) across.
struct CatalogMeta {
    std::int32_t parent_id = 251658241; // Tables container
    std::int16_t type = 1;
    std::uint32_t flags = 0;
    double date_create = 0.0;
    double date_update = 0.0;
    Bytes owner;
    std::string database;
    std::string connect;
    std::string foreign_name;
    Bytes rmt_short;
    Bytes rmt_long;
    Bytes lv;
    Bytes lv_prop;
    Bytes lv_module;
    Bytes lv_extra;
    // TDEF header autonumber counter.  create_table() takes this from here so
    // compact/repair do not reset the sequence to zero.
    std::uint32_t last_autonumber = 0;
};

// ---------------------------------------------------------------------------
// DDL specifications
//
// These describe the subset of schema changes that can be represented
// faithfully in a Jet4 TDEF.  Forms, reports, macros, modules and saved
// queries are deliberately not editable: they are preserved byte-for-byte by
// compact/repair, and structural DDL is rejected when it could invalidate
// them.
// ---------------------------------------------------------------------------

struct ColumnSpec {
    std::string name;
    std::uint16_t type = 0x0A; // Jet column type, e.g. 0x04 LONG, 0x0A TEXT
    // TEXT/BINARY length in bytes.  Zero uses the type's natural default.
    std::uint16_t size = 0;
    // Fixed/variable layout.  Unset means "the type's natural layout"
    // (Jackcess ColumnBuilder semantics).  Set true/false to override, which
    // is occasionally needed for system tables that store e.g. a variable
    // LONG.
    std::optional<bool> fixed_length;
    // Jet column flags (fixed/updatable/auto/hidden/...).  Bit 0x01 is
    // derived from fixed_length; the remaining bits are taken verbatim.
    std::uint8_t flags = 0x02;
    std::uint8_t ext_flags = 0;
    std::uint8_t precision = 0;
    std::uint8_t scale = 0;
    // Text sort order (lower 16 bits) and version byte.  Ignored for numeric.
    std::uint16_t sort_order = 0;
    std::int8_t sort_order_version = 0;
    // Property map for the new column (Caption, Description, ValidationRule,
    // Format, ...).  Encoded into the table's LvProp blob.
    PropertyMap properties;
};

struct IndexSpec {
    std::string name;
    std::vector<std::string> columns;
    std::vector<bool> descending; // empty means all ascending
    bool unique = false;
    bool primary_key = false;
    bool ignore_nulls = false;
    PropertyMap properties;
};

// Project a catalog row onto the metadata carried by create_table().  Compact
// and repair use this so a table round trip keeps its dates, owner, flags and
// property blobs.
CatalogMeta catalog_meta_from_object(const CatalogObject& object);

} // namespace jet4

#include "jet4/tdef.h"
#include "jet4/allocator.h"
#include "jet4/endian.h"
#include "jet4/page.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>

namespace jet4 {

static std::uint16_t ru16(const std::vector<std::uint8_t>& b, std::size_t off) {
    return read_u16_le(b.data() + off);
}
static std::uint32_t ru32(const std::vector<std::uint8_t>& b, std::size_t off) {
    return read_u32_le(b.data() + off);
}

Result<TableDef> parse_tdef(std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page) {
    try {
    // read root
    Page root = read_page(root_page);
    if (root.type() != 0x02) {
        return Status(ErrorCode::CorruptFile, "TDEF root not type 0x02");
    }
    std::uint32_t next = root.next_tdef_page();
    std::uint32_t tdef_len = read_u32_le(root.data.data() + 8);
    if (tdef_len < 63 || tdef_len > 100000) {
        return Status(ErrorCode::TdefLengthMismatch, "bad tdef_len");
    }

    // compute num_pages
    std::size_t num_pages = 1;
    if (tdef_len > 4096) {
        num_pages = 1 + (tdef_len - 4096 + 4087) / 4088;
    }

    // collect pages
    std::vector<Page> pages;
    pages.push_back(root);
    std::uint32_t cur = next;
    std::set<std::uint32_t> seen;
    seen.insert(root_page);
    while (pages.size() < num_pages) {
        if (cur == 0) {
            return Status(ErrorCode::TdefLengthMismatch, "TDEF chain too short");
        }
        if (seen.count(cur)) {
            return Status(ErrorCode::TdefCycle, "TDEF chain cycle");
        }
        seen.insert(cur);
        Page pg = read_page(cur);
        if (pg.type() != 0x02) {
            return Status(ErrorCode::CorruptFile, "TDEF continuation not type 0x02");
        }
        pages.push_back(pg);
        cur = pg.next_tdef_page();
    }

    // build stream
    std::vector<std::uint8_t> stream;
    stream.reserve(tdef_len);
    // first page: all 4096 bytes
    stream.insert(stream.end(), pages[0].data.begin(), pages[0].data.end());
    for (std::size_t i = 1; i < pages.size(); ++i) {
        // continuation: bytes [8, 4096)
        stream.insert(stream.end(), pages[i].data.begin() + 8, pages[i].data.end());
    }
    if (stream.size() < tdef_len) {
        return Status(ErrorCode::TruncatedPage, "TDEF stream truncated");
    }
    stream.resize(tdef_len);

    // parse header from stream
    if (stream.size() < 63) {
        return Status(ErrorCode::TdefLengthMismatch, "stream too short");
    }
    TableDef td;
    td.tdef_page = root_page;
    td.tdef_len = read_u32_le(stream.data() + 8);
    // magic at 12 = 1625
    td.row_count = read_u32_le(stream.data() + 16);
    td.last_autonumber = read_u32_le(stream.data() + 20);
    td.system_table = (stream[40] == 0x53);
    td.max_columns = read_u16_le(stream.data() + 41);
    td.num_variable_columns = read_u16_le(stream.data() + 43);
    std::uint16_t num_cols = read_u16_le(stream.data() + 45);
    std::uint32_t num_logical_idx = read_u32_le(stream.data() + 47);
    std::uint32_t num_idx = read_u32_le(stream.data() + 51);
    // Validate counts against the stream size BEFORE allocating vectors sized
    // by them: a crafted count must be a length error, not an OOM/exception.
    if (num_idx > (stream.size() - 63) / 12 ||
        num_logical_idx > stream.size() / 28) {
        return Status(ErrorCode::TdefLengthMismatch, "index count exceeds TDEF stream");
    }
    td.owned_row = stream[55];
    td.owned_page = read_u24_le(stream.data() + 56);
    td.free_row = stream[59];
    td.free_page = read_u24_le(stream.data() + 60);
    td.num_pages = static_cast<std::uint32_t>(num_pages);

    // parse blocks starting at offset 63
    std::size_t off = 63;

    // index row-count blocks: num_indexes * 12
    std::vector<std::uint32_t> index_unique_counts(num_idx, 0);
    for (std::uint32_t i = 0; i < num_idx; ++i) {
        if (off + 12 > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "index row-count block OOB");
        // magic 1625 at off
        index_unique_counts[i] = read_u32_le(stream.data() + off + 4);
        off += 12;
    }

    // column blocks: num_columns * 25
    std::vector<ColumnDef> col_blocks(num_cols);
    for (std::uint16_t i = 0; i < num_cols; ++i) {
        if (off + 25 > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "column block OOB");
        ColumnDef c;
        c.type = stream[off + 0];
        // magic at off+1 = 1625
        c.column_number = read_u16_le(stream.data() + off + 5);
        c.variable_table_index = read_u16_le(stream.data() + off + 7);
        c.column_id = read_u16_le(stream.data() + off + 9);
        c.precision_scale_or_sort = read_u32_le(stream.data() + off + 11);
        c.flags = stream[off + 15];
        c.ext_flags = stream[off + 16];
        c.fixed = (c.flags & 0x01) != 0;
        // off+17..20 zeros
        c.fixed_data_offset = read_u16_le(stream.data() + off + 21);
        c.size = read_u16_le(stream.data() + off + 23);
        col_blocks[i] = c;
        // (debug removed)
        off += 25;
    }

    // column names: num_columns * (u16 length + bytes)
    for (std::uint16_t i = 0; i < num_cols; ++i) {
        if (off + 2 > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "column name len OOB");
        std::uint16_t len = read_u16_le(stream.data() + off);
        off += 2;
        if (off + len > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "column name OOB");
        // Jet4 names are UTF-16LE; decode to UTF-8
        std::string name;
        for (std::size_t k = 0; k + 1 < (std::size_t)len; k += 2) {
            std::uint16_t cp = read_u16_le(stream.data() + off + k);
            if (cp < 0x80) name.push_back((char)cp);
            else if (cp < 0x800) {
                name.push_back((char)(0xC0 | (cp >> 6)));
                name.push_back((char)(0x80 | (cp & 0x3F)));
            } else {
                name.push_back((char)(0xE0 | (cp >> 12)));
                name.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                name.push_back((char)(0x80 | (cp & 0x3F)));
            }
        }
        col_blocks[i].name = name;
        off += len;
    }

    // sort columns by column_number for logical order
    std::vector<ColumnDef> cols = col_blocks;
    std::sort(cols.begin(), cols.end(), [](const ColumnDef& a, const ColumnDef& b) {
        return a.column_number < b.column_number;
    });

    // index data blocks: num_indexes * 52
    std::vector<IndexDef> idxs(num_idx);
    for (std::uint32_t i = 0; i < num_idx; ++i) {
        if (off + 52 > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "index data block OOB");
        IndexDef idx;
        idx.physical_index_number = i;
        idx.tdef_offset = static_cast<std::uint32_t>(off);
        idx.unique_entry_count = index_unique_counts[i];
        idx.unique_count_offset = 63 + i * 12 + 4;
        // magic at off = 1625
        // 10 column slots at off+4
        for (int s = 0; s < 10; ++s) {
            std::uint16_t colnum = read_u16_le(stream.data() + off + 4 + s * 3);
            std::uint8_t slot_flags = stream[off + 4 + s * 3 + 2];
            if (colnum == 0xFFFF) continue;
            idx.column_numbers.push_back(colnum);
            idx.descending.push_back(!(slot_flags & 0x01));
        }
        idx.owned_row = stream[off + 34];
        idx.owned_page = read_u24_le(stream.data() + off + 35);
        idx.root_page = read_u32_le(stream.data() + off + 38);
        // reserved at 42
        std::uint8_t flags = stream[off + 46];
        idx.unique = (flags & 0x01) != 0;
        idx.ignore_nulls = (flags & 0x02) != 0;
        idx.required = (flags & 0x08) != 0;
        idx.num_columns = (std::uint16_t)idx.column_numbers.size();
        // 0x08 REQUIRED
        // complex marker at 47
        idxs[i] = idx;
        off += 52;
    }

    // logical index blocks: num_logical_indexes * 28
    // map physical index number -> list of logical names
    std::vector<std::string> logical_names;
    // read blocks first
    struct LogIdx { std::uint32_t log_num; std::uint32_t phys_num; std::uint8_t type; };
    std::vector<LogIdx> logicals(num_logical_idx);
    for (std::uint32_t i = 0; i < num_logical_idx; ++i) {
        if (off + 28 > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "logical index block OOB");
        LogIdx li;
        // magic at off
        li.log_num = read_u32_le(stream.data() + off + 4);
        li.phys_num = read_u32_le(stream.data() + off + 8);
        // related table type at 12
        // related index at 13 (4 bytes)
        // related table page at 17 (4 bytes)
        // cascade at 21,22
        li.type = stream[off + 23];
        logicals[i] = li;
        off += 28;
    }
    // logical index names
    for (std::uint32_t i = 0; i < num_logical_idx; ++i) {
        if (off + 2 > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "logical index name len OOB");
        std::uint16_t len = read_u16_le(stream.data() + off);
        off += 2;
        if (off + len > stream.size()) return Status(ErrorCode::TdefLengthMismatch, "logical index name OOB");
        std::string name;
        for (std::size_t k = 0; k + 1 < (std::size_t)len; k += 2) {
            std::uint16_t cp = read_u16_le(stream.data() + off + k);
            if (cp < 0x80) name.push_back((char)cp);
            else if (cp < 0x800) {
                name.push_back((char)(0xC0 | (cp >> 6)));
                name.push_back((char)(0x80 | (cp & 0x3F)));
            } else {
                name.push_back((char)(0xE0 | (cp >> 12)));
                name.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                name.push_back((char)(0x80 | (cp & 0x3F)));
            }
        }
        logical_names.push_back(name);
        off += len;
    }
    // assign names to physical indexes: for primary key type=1, name; for normal, name
    // We'll store logical names on the physical index by matching phys_num
    for (std::uint32_t i = 0; i < num_logical_idx; ++i) {
        std::uint32_t phys = logicals[i].phys_num;
        if (phys < idxs.size()) {
            if (idxs[phys].name.empty()) idxs[phys].name = logical_names[i];
            if (logicals[i].type == 1) idxs[phys].primary_key = true;
        }
    }

    // LVAL refs: read 10-byte entries until FF FF
    while (off + 2 <= stream.size()) {
        if (stream[off] == 0xFF && stream[off+1] == 0xFF) {
            off += 2;
            break;
        }
        if (off + 10 > stream.size()) {
            return Status(ErrorCode::TdefLengthMismatch, "LVAL ref OOB");
        }
        LvalRef lr;
        lr.column_number = read_u16_le(stream.data() + off + 0);
        lr.owned_row = stream[off + 2];
        lr.owned_page = read_u24_le(stream.data() + off + 3);
        lr.free_row = stream[off + 6];
        lr.free_page = read_u24_le(stream.data() + off + 7);
        td.lval_refs.push_back(lr);
        off += 10;
    }

    // assign columns and indexes
    td.columns = cols;
    td.indexes = idxs;

    // system table flag
    // (already set from table_type)

    return td;

    } catch (const std::exception& e) {
        return Status(ErrorCode::InternalError, e.what());
    } catch (...) {
        return Status(ErrorCode::InternalError, "unknown exception");
    }
}

// UTF-8 -> UTF-16LE bytes
static std::vector<std::uint8_t> utf8ToUtf16Bytes(const std::string& s) {
    std::vector<std::uint16_t> cps;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        char32_t cp;
        auto cont = [&](size_t k) -> bool {
            return k < s.size() && ((static_cast<unsigned char>(s[k]) >> 6) == 0x02);
        };
        if (c < 0x80) { cp = c; ++i; }
        else if ((c >> 5) == 0x06 && cont(i + 1)) { cp = ((c & 0x1F) << 6) | (s[i+1] & 0x3F); i += 2; }
        else if ((c >> 4) == 0x0E && cont(i + 1) && cont(i + 2)) { cp = ((c & 0x0F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F); i += 3; }
        else if ((c >> 3) == 0x1E && cont(i + 1) && cont(i + 2) && cont(i + 3)) { cp = ((c & 0x07) << 18) | ((s[i+1] & 0x3F) << 12) | ((s[i+2] & 0x3F) << 6) | (s[i+3] & 0x3F); i += 4; }
        else { cp = 0xFFFD; ++i; }
        if (cp <= 0xFFFF) cps.push_back((std::uint16_t)cp);
        else {
            cp -= 0x10000;
            cps.push_back((std::uint16_t)(0xD800 + (cp >> 10)));
            cps.push_back((std::uint16_t)(0xDC00 + (cp & 0x3FF)));
        }
    }
    std::vector<std::uint8_t> out;
    out.resize(cps.size() * 2);
    for (size_t j = 0; j < cps.size(); ++j) write_u16_le(out.data() + j*2, cps[j]);
    return out;
}

std::vector<Page> serialize_tdef(const TableDef& t, std::uint32_t first_page_no) {
    // Build body (definition after 8-byte page header)
    std::vector<std::uint8_t> body;
    auto w32 = [&body](std::uint32_t v){ std::uint8_t b[4]; write_u32_le(b,v); body.insert(body.end(), b, b+4); };
    auto w16 = [&body](std::uint16_t v){ std::uint8_t b[2]; write_u16_le(b,v); body.insert(body.end(), b, b+2); };
    auto w8  = [&body](std::uint8_t v){ body.push_back(v); };
    auto w24 = [&body](std::uint32_t v){ std::uint8_t b[3]; write_u24_le(b,v); body.insert(body.end(), b, b+3); };
    auto wname = [&body, &w16](const std::string& name){ auto b = utf8ToUtf16Bytes(name); w16((std::uint16_t)b.size()); body.insert(body.end(), b.begin(), b.end()); };

    // placeholder tdef_len
    w32(0);
    w32(1625);
    w32(t.row_count);
    w32((std::uint32_t)t.last_autonumber);
    w8(0x01);
    for (int i=0;i<15;++i) w8(0);
    w8(t.system_table ? 0x53 : 0x4E);
    w16(t.max_columns);
    w16(t.num_variable_columns);
    w16((std::uint16_t)t.columns.size());
    // num_logical_indexes, num_indexes
    std::uint32_t nidx = (std::uint32_t)t.indexes.size();
    w32((std::uint32_t)t.indexes.size()); // logical = physical for v1
    w32(nidx);
    // owned/free maps
    w8(t.owned_row); w24(t.owned_page);
    w8(t.free_row); w24(t.free_page);

    // index row-count blocks: num_indexes * 12
    for (std::uint32_t i=0;i<nidx;++i) {
        w32(1625);
        w32(t.indexes[i].unique_entry_count);
        w32(0);
    }

    // column blocks: num_columns * 25
    for (const auto& c : t.columns) {
        w8((std::uint8_t)c.type);
        w32(1625);
        w16(c.column_number);
        w16(c.variable_table_index);
        w16(c.column_id);
        w32(c.precision_scale_or_sort);
        w8(c.flags);
        w8(c.ext_flags);
        // 4 zeros
        for (int i=0;i<4;++i) w8(0);
        w16(c.fixed_data_offset);
        w16(c.size);
    }
    // column names
    for (const auto& c : t.columns) {
        wname(c.name);
    }

    // index data blocks: num_indexes * 52
    for (const auto& idx : t.indexes) {
        w32(1625);
        // 10 column slots
        for (int s=0;s<10;++s) {
            if (s < (int)idx.column_numbers.size()) {
                w16(idx.column_numbers[s]);
                w8(idx.descending.size()> (size_t)s && idx.descending[s] ? 0x00 : 0x01);
            } else {
                w16(0xFFFF);
                w8(0);
            }
        }
        w8(idx.owned_row);
        w24(idx.owned_page);
        // root page u32
        // write u32 (4 bytes) not u24
        {
            std::uint8_t b[4]; write_u32_le(b, idx.root_page); body.insert(body.end(), b, b+4);
        }
        w32(0); // reserved
        std::uint8_t flags = 0;
        if (idx.unique) flags |= 0x01;
        if (idx.ignore_nulls) flags |= 0x02;
        if (idx.required) flags |= 0x08;
        // required? unknown in IndexDef; leave
        flags |= 0x80; // unknown always set
        w8(flags);
        w8(0); // complex marker
        w32(0); // reserved
    }

    // logical index blocks: num_logical_indexes * 28
    std::uint32_t nlog = (std::uint32_t)t.indexes.size();
    for (std::uint32_t i=0;i<nlog;++i) {
        w32(1625);
        w32(i); // logical index number
        w32(i); // physical index number
        w8(0); // related table type
        // related index u32 0xFFFFFFFF
        {
            std::uint8_t b[4]; write_u32_le(b, 0xFFFFFFFF); body.insert(body.end(), b, b+4);
        }
        w32(0); // related table page
        w8(0); // cascade updates
        w8(0); // cascade deletes
        w8(t.indexes[i].primary_key ? 1 : 0); // index type
        w32(0); // zero
    }
    // logical index names
    for (const auto& idx : t.indexes) {
        wname(idx.name.empty() ? std::string() : idx.name);
    }

    // LVAL refs: 10 bytes each
    std::vector<LvalRef> lvalRefs = t.lval_refs;
    if (lvalRefs.empty()) {
        for (const auto& c : t.columns) {
            if (c.type == 0x0B || c.type == 0x0C) {
                LvalRef lr; lr.column_number = c.column_number; lvalRefs.push_back(lr);
            }
        }
    } else {
        std::vector<std::uint16_t> memoCols;
        for (const auto& c : t.columns) if (c.type == 0x0B || c.type == 0x0C) memoCols.push_back(c.column_number);
        for (size_t i=0;i<lvalRefs.size() && i<memoCols.size();++i) {
            if (lvalRefs[i].column_number == 0) lvalRefs[i].column_number = memoCols[i];
        }
    }
    for (const auto& lr : lvalRefs) {
        w16(lr.column_number);
        w8(lr.owned_row);
        w24(lr.owned_page);
        w8(lr.free_row);
        w24(lr.free_page);
    }
    // trailer
    w16(0xFFFF);

    // patch tdef_len at body[0]
    std::uint32_t tdef_len = (std::uint32_t)(body.size() + 8);
    write_u32_le(body.data(), tdef_len);

    // Build pages
    std::size_t B = body.size();
    std::size_t num_pages = (B + 4087) / 4088;
    if (num_pages == 0) num_pages = 1;
    std::vector<Page> pages;
    pages.resize(num_pages);
    for (std::size_t pi = 0; pi < num_pages; ++pi) {
        pages[pi].number = first_page_no + (std::uint32_t)pi;
        pages[pi].data.fill(0);
        std::size_t off = pi * 4088;
        std::size_t chunk = std::min<std::size_t>(4088, B - off);
        std::memcpy(pages[pi].data.data() + 8, body.data() + off, chunk);
        // header
        pages[pi].data[0] = 0x02;
        pages[pi].data[1] = 0x01;
        std::size_t used = 8 + chunk;
        std::uint16_t free_sp = (std::uint16_t)(4096 - used);
        write_u16_le(pages[pi].data.data() + 2, free_sp);
        std::uint32_t next = (pi + 1 < num_pages) ? (first_page_no + (std::uint32_t)pi + 1) : 0;
        write_u32_le(pages[pi].data.data() + 4, next);
    }
    return pages;
}

namespace {

// Map a byte offset inside the logical TDEF stream to (page index, offset).
// Stream layout matches parse_tdef: the whole root page (4096 bytes) followed
// by bytes [8,4096) of each continuation page.
bool tdef_locate(const std::vector<Page>& pages, const TableDef& t, std::uint32_t off,
                 std::uint32_t& page_no, std::uint32_t& page_off) {
    if (t.tdef_page >= pages.size()) return false;
    std::uint32_t cur = t.tdef_page;
    std::uint32_t base = 0;
    std::size_t guard = 0;
    while (cur != 0 && cur < pages.size() && guard++ < 10000) {
        std::uint32_t cap = (base == 0) ? 4096u : 4088u;
        if (off < base + cap) {
            page_no = cur;
            page_off = (base == 0 ? 0u : 8u) + (off - base);
            return true;
        }
        base += cap;
        cur = pages[cur].next_tdef_page();
        if (cur == t.tdef_page) return false;
    }
    return false;
}

bool tdef_poke(std::vector<Page>& pages, const TableDef& t, std::uint32_t off,
               const std::uint8_t* data, std::size_t len) {
    while (len > 0) {
        std::uint32_t page_no = 0, page_off = 0;
        if (!tdef_locate(pages, t, off, page_no, page_off)) return false;
        std::uint32_t room = 4096u - page_off;
        std::size_t n = std::min<std::size_t>(len, room);
        std::memcpy(pages[page_no].data.data() + page_off, data, n);
        off += static_cast<std::uint32_t>(n);
        data += n;
        len -= n;
    }
    return true;
}

} // anon

Status write_tdef(std::vector<Page>& pages, TableDef& t) {
    if (t.tdef_page == 0 || t.tdef_page >= pages.size()) {
        return Status(ErrorCode::CorruptFile, "bad TDEF root");
    }
    auto chunks = serialize_tdef(t, t.tdef_page);
    if (chunks.empty()) return Status(ErrorCode::CorruptFile, "empty TDEF");

    // Collect the existing continuation chain.
    std::vector<std::uint32_t> chain;
    std::uint32_t cur = t.tdef_page;
    while (cur != 0 && cur < pages.size() && chain.size() < 10000) {
        if (std::find(chain.begin(), chain.end(), cur) != chain.end()) break;
        chain.push_back(cur);
        cur = pages[cur].next_tdef_page();
    }
    if (chain.empty()) return Status(ErrorCode::CorruptFile, "broken TDEF chain");

    while (chain.size() < chunks.size()) chain.push_back(alloc_page(pages));

    for (std::size_t i = 0; i < chunks.size(); ++i) {
        std::uint32_t pg = chain[i];
        pages[pg].data = chunks[i].data;
        std::uint32_t next = (i + 1 < chunks.size()) ? chain[i + 1] : 0;
        write_u32_le(pages[pg].data.data() + 4, next);
    }
    // Release surplus continuation pages that are no longer part of the chain.
    for (std::size_t i = chunks.size(); i < chain.size(); ++i) {
        if (chain[i] == 0 || chain[i] >= pages.size()) continue;
        pages[chain[i]].data.fill(0);
        (void)global_set_page_used(pages, chain[i], false);
    }
    t.num_pages = static_cast<std::uint32_t>(chunks.size());
    return Status::Ok();
}

bool patch_tdef(std::vector<Page>& pages, const TableDef& t) {
    if (t.tdef_page == 0 || t.tdef_page >= pages.size()) return false;
    std::uint8_t b4[4];
    write_u32_le(b4, t.row_count);
    if (!tdef_poke(pages, t, 16, b4, 4)) return false;
    write_u32_le(b4, static_cast<std::uint32_t>(t.last_autonumber));
    if (!tdef_poke(pages, t, 20, b4, 4)) return false;

    for (const auto& idx : t.indexes) {
        std::uint32_t count_off = idx.unique_count_offset != 0
            ? idx.unique_count_offset
            : 63u + idx.physical_index_number * 12u + 4u;
        write_u32_le(b4, idx.unique_entry_count);
        if (!tdef_poke(pages, t, count_off, b4, 4)) return false;
        if (idx.tdef_offset == 0) continue;
        std::uint32_t base = idx.tdef_offset;
        std::uint8_t owned = idx.owned_row;
        if (!tdef_poke(pages, t, base + 34, &owned, 1)) return false;
        std::uint8_t pg3[3];
        write_u24_le(pg3, idx.owned_page);
        if (!tdef_poke(pages, t, base + 35, pg3, 3)) return false;
        write_u32_le(b4, idx.root_page);
        if (!tdef_poke(pages, t, base + 38, b4, 4)) return false;
    }
    return true;
}

} // namespace jet4
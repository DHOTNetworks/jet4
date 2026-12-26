// Repair the text obfuscation injected by a broken Bahi-Khata update.
//
// The update added 0x23 to every cp1252 byte of selected text columns and
// rewrote the value as UTF-16.  Reversing it is a lossless per-character
// operation.  The engine's Table::update is slow because it rebuilds the index
// for every row, so this tool reads the affected tables, decodes the text,
// clears each table once (which rebuilds its indexes once) and reinserts the
// repaired rows.
//
// CompanyInfo.CompanyName was overwritten with random bytes, so it cannot be
// decoded; pass --company-name to restore the known value.  CompanyInfo.Passwd
// was replaced by the encrypted sentinel "_Suspect"; --clear-passwd removes the
// unexpected prompt, or --set-passwd sets a known password.

#include "jet4/database.h"
#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/row.h"
#include "jet4/table.h"
#include "jet4/types.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct Options {
    std::string in;
    std::string out;
    std::string company_name;
    std::string set_passwd;
    std::string template_path;
    bool clear_passwd = false;
    bool no_compact = false;
    bool keep_work = false;
    bool verbose = false;
};

struct Job {
    std::string table;
    std::string column;
    std::vector<jet4::Row> rows;
};

const std::unordered_map<unsigned, unsigned>& cp1252_reverse() {
    static const std::unordered_map<unsigned, unsigned> map = {
        {0x20AC,0x80},{0x201A,0x82},{0x0192,0x83},{0x201E,0x84},{0x2026,0x85},
        {0x2020,0x86},{0x2021,0x87},{0x02C6,0x88},{0x2030,0x89},{0x0160,0x8A},
        {0x2039,0x8B},{0x0152,0x8C},{0x017D,0x8E},{0x2018,0x91},{0x2019,0x92},
        {0x201C,0x93},{0x201D,0x94},{0x2022,0x95},{0x2013,0x96},{0x2014,0x97},
        {0x02DC,0x98},{0x2122,0x99},{0x0161,0x9A},{0x203A,0x9B},{0x0153,0x9C},
        {0x017E,0x9E},{0x0178,0x9F}
    };
    return map;
}

void append_utf8(std::string& out, unsigned cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// UTF-8 (as the engine returns text) -> deobfuscated ASCII UTF-8.
bool decode_text(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size();) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        unsigned cp = 0;
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c >> 5) == 0x6 && i + 1 < in.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(in[i + 1]) & 0x3F);
            i += 2;
        } else if ((c >> 4) == 0xE && i + 2 < in.size()) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<unsigned char>(in[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(in[i + 2]) & 0x3F);
            i += 3;
        } else if ((c >> 3) == 0x1E && i + 3 < in.size()) {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<unsigned char>(in[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(in[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(in[i + 3]) & 0x3F);
            i += 4;
        } else {
            return false;
        }

        unsigned byte;
        if (cp <= 0xFF) {
            // U+0080..U+009F appear for cp1252 bytes with no assigned glyph.
            byte = cp;
        } else {
            auto it = cp1252_reverse().find(cp);
            if (it == cp1252_reverse().end()) return false;
            byte = it->second;
        }
        unsigned decoded = (byte - 0x23) & 0xFF;
        // Ledger names can contain embedded newlines (the party station is
        // often written on a second line), so tab/CR/LF are valid output.
        bool whitespace = decoded == '\t' || decoded == '\n' || decoded == '\r';
        if ((decoded < 0x20 && !whitespace) || decoded > 0x7E) return false;
        out.push_back(static_cast<char>(decoded));
    }
    return true;
}

// Bahi-Khata password storage: C[i] = P[i] + (i + 1) * 5, as cp1252 bytes.
std::string encode_password(const std::string& plain) {
    std::string out;
    out.reserve(plain.size());
    for (std::size_t i = 0; i < plain.size(); ++i) {
        unsigned byte = (static_cast<unsigned char>(plain[i]) + (i + 1) * 5) & 0xFF;
        if (byte >= 0x80 && byte <= 0x9F) {
            static const unsigned high[32] = {
                0x20AC,0,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,
                0x02C6,0x2030,0x0160,0x2039,0x0152,0,0x017D,0,
                0,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,
                0x02DC,0x2122,0x0161,0x203A,0x0153,0,0x017E,0x0178
            };
            unsigned cp = high[byte - 0x80];
            if (cp == 0) return std::string(); // unreachable for ASCII input
            append_utf8(out, cp);
        } else {
            append_utf8(out, byte);
        }
    }
    return out;
}

bool repair_tables(jet4::Database& db, const Options& opt) {
    const std::pair<const char*, const char*> specs[] = {
        {"Ledgers", "LedgerName"},
        {"StockItems", "ItemName"},
        {"Transactions", "TransType"},
        {"SaleTransportationDetail", "TransType"},
        {"StockTransactions", "TransType"},
    };

    std::vector<Job> jobs;
    for (const auto& spec : specs) {
        auto table = db.table(spec.first);
        if (!table.ok()) {
            std::fprintf(stderr, "table %s: %s\n", spec.first, table.status().message().c_str());
            return false;
        }
        int column = table.value().column_index(spec.second);
        if (column < 0) {
            std::fprintf(stderr, "column %s.%s not found\n", spec.first, spec.second);
            return false;
        }
        auto rows = table.value().scan_rows();
        if (!rows.ok()) {
            std::fprintf(stderr, "scan %s: %s\n", spec.first, rows.status().message().c_str());
            return false;
        }
        Job job;
        job.table = spec.first;
        job.column = spec.second;
        job.rows = std::move(rows.value());
        int bad = 0;
        for (auto& row : job.rows) {
            if (static_cast<std::size_t>(column) >= row.values.size()) continue;
            auto* value = std::get_if<std::string>(&row.values[column]);
            if (!value || value->empty()) continue;
            std::string fixed;
            if (!decode_text(*value, fixed)) {
                ++bad;
                if (opt.verbose) {
                    std::fprintf(stderr, "  %s.%s cannot decode row %u:%u\n",
                                 spec.first, spec.second, row.page_number, row.slot_index);
                }
                continue;
            }
            row.values[column] = fixed;
        }
        if (bad != 0) {
            std::fprintf(stderr, "%s.%s: %d value(s) did not match the +0x23 pattern; aborting\n",
                         spec.first, spec.second, bad);
            return false;
        }
        jobs.push_back(std::move(job));
    }

    for (auto& job : jobs) {
        auto table = db.table(job.table);
        auto cleared = table.value().clear();
        if (!cleared.ok()) {
            std::fprintf(stderr, "clear %s: %s\n", job.table.c_str(), cleared.message().c_str());
            return false;
        }
        for (const auto& row : job.rows) {
            auto inserted = table.value().insert(row.values);
            if (!inserted.ok()) {
                std::fprintf(stderr, "insert %s: %s\n", job.table.c_str(), inserted.status().message().c_str());
                return false;
            }
        }
        std::printf("repaired %-28s %-12s rows=%zu\n",
                    job.table.c_str(), job.column.c_str(), job.rows.size());
    }
    return true;
}

bool repair_company(jet4::Database& db, const Options& opt) {
    if (opt.company_name.empty() && !opt.clear_passwd && opt.set_passwd.empty()) return true;
    auto table = db.table("CompanyInfo");
    if (!table.ok()) {
        std::fprintf(stderr, "CompanyInfo: %s\n", table.status().message().c_str());
        return false;
    }
    int name_column = table.value().column_index("CompanyName");
    int pass_column = table.value().column_index("Passwd");
    auto rows = table.value().scan_rows();
    if (!rows.ok()) {
        std::fprintf(stderr, "scan CompanyInfo: %s\n", rows.status().message().c_str());
        return false;
    }
    std::string encoded;
    if (!opt.set_passwd.empty()) {
        encoded = encode_password(opt.set_passwd);
        if (encoded.empty()) {
            std::fprintf(stderr, "could not encode password\n");
            return false;
        }
    }
    int changed = 0;
    for (auto& row : rows.value()) {
        if (!opt.company_name.empty() && name_column >= 0) row.values[name_column] = opt.company_name;
        if (pass_column >= 0) {
            if (opt.clear_passwd) row.values[pass_column] = std::string();
            else if (!encoded.empty()) row.values[pass_column] = encoded;
        }
        auto updated = table.value().update(jet4::RowId{row.page_number, row.slot_index}, row.values);
        if (!updated.ok()) {
            std::fprintf(stderr, "update CompanyInfo: %s\n", updated.message().c_str());
            return false;
        }
        ++changed;
    }
    std::printf("updated CompanyInfo rows=%d%s%s\n", changed,
                opt.company_name.empty() ? "" : " name",
                opt.clear_passwd ? " cleared-passwd" : (opt.set_passwd.empty() ? "" : " set-passwd"));
    return true;
}

bool copy_file(const std::string& src, const std::string& dst) {
    std::error_code ec;
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::fprintf(stderr, "copy %s -> %s: %s\n", src.c_str(), dst.c_str(), ec.message().c_str());
        return false;
    }
    return true;
}

bool fix_header_pages(const std::string& path) {
    auto data = jet4::File::read_all(path);
    if (!data.ok()) return false;
    auto buf = data.value();
    if (buf.size() < jet4::HEADER_SIZE) return false;
    auto header = jet4::read_header(buf.data());
    header.reserved_124 = 0; // native value; nonzero breaks Jet/DAO open
    jet4::write_header(buf.data(), header);
    return jet4::File::write_all(path, buf).ok();
}

void usage() {
    std::fprintf(stderr,
        "usage: jet4_uncorrupt --in <mdb> --out <mdb> [options]\n"
        "  --company-name <name>   restore CompanyInfo.CompanyName\n"
        "  --clear-passwd          clear CompanyInfo.Passwd\n"
        "  --set-passwd <plain>    set a known CompanyInfo password\n"
        "  --no-compact            keep deleted pages (do not rebuild the file)\n"
        "  --template <empty.mdb>  empty Jet4 database used by compaction\n"
        "  --keep-work             keep the intermediate repaired file\n"
        "  --verbose               print per-value diagnostics\n");
}

Options parse(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", arg.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--in") opt.in = next();
        else if (arg == "--out") opt.out = next();
        else if (arg == "--company-name") opt.company_name = next();
        else if (arg == "--set-passwd") opt.set_passwd = next();
        else if (arg == "--template") opt.template_path = next();
        else if (arg == "--clear-passwd") opt.clear_passwd = true;
        else if (arg == "--no-compact") opt.no_compact = true;
        else if (arg == "--keep-work") opt.keep_work = true;
        else if (arg == "--verbose") opt.verbose = true;
        else if (arg == "--help" || arg == "-h") { usage(); std::exit(0); }
        else { std::fprintf(stderr, "unknown option: %s\n", arg.c_str()); usage(); std::exit(2); }
    }
    if (opt.in.empty() || opt.out.empty()) { usage(); std::exit(2); }
    if (!opt.set_passwd.empty() && opt.clear_passwd) {
        std::fprintf(stderr, "--clear-passwd and --set-passwd are mutually exclusive\n");
        std::exit(2);
    }
    if (!opt.no_compact && opt.template_path.empty()) {
        std::fprintf(stderr, "--template is required unless --no-compact is used\n");
        std::exit(2);
    }
    return opt;
}

} // namespace

int main(int argc, char** argv) {
    Options opt = parse(argc, argv);
    const std::string work = opt.no_compact ? opt.out : opt.out + ".work";

    if (opt.in != work && !copy_file(opt.in, work)) return 1;

    {
        auto db = jet4::Database::open(work);
        if (!db.ok()) {
            std::fprintf(stderr, "open %s: %s\n", work.c_str(), db.status().message().c_str());
            return 1;
        }
        auto tx = db.value().begin();
        if (!tx.ok()) {
            std::fprintf(stderr, "begin: %s\n", tx.status().message().c_str());
            return 1;
        }
        if (!repair_tables(db.value(), opt)) return 1;
        if (!repair_company(db.value(), opt)) return 1;
        auto committed = tx.value().commit();
        if (!committed.ok()) {
            std::fprintf(stderr, "commit: %s\n", committed.message().c_str());
            return 1;
        }
    }

    if (!opt.no_compact) {
        auto compacted = jet4::Database::compact(work, opt.out, opt.template_path);
        if (!compacted.ok()) {
            std::fprintf(stderr, "compact: %s\n", compacted.message().c_str());
            return 1;
        }
        if (!fix_header_pages(opt.out)) {
            std::fprintf(stderr, "could not update header page count\n");
            return 1;
        }
        std::printf("compacted -> %s\n", opt.out.c_str());
        if (!opt.keep_work) {
            std::error_code ec;
            std::filesystem::remove(work, ec);
        }
    }
    return 0;
}

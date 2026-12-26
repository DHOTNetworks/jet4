#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "jet4/status.h"
#include "jet4/page.h"

namespace jet4 {

enum class Check {
    Header,
    Structure,
    Rows,
    Indexes,
    LongValues,
    Cross,
    Full,
    // Full, plus: advisory warnings are promoted to errors (row-count
    // drift, leaked/unowned pages, index unique-count drift, unreferenced
    // LVAL pages, header page-count mismatch, used-page-marked-free) and
    // row scans do not salvage stale usage maps, so a file that only reads
    // correctly by guessing is reported instead of silently accepted.
    Strict
};

enum class Severity { Info, Warning, Error, Fatal };

struct ValidationIssue {
    Severity severity = Severity::Error;
    std::string code;
    std::uint32_t page = 0;
    std::string table;
    std::string column;
    std::uint32_t row = 0;
    std::string detail;
};

struct ValidationReport {
    Check level = Check::Full;
    std::vector<ValidationIssue> issues;
    bool ok() const;
    // Machine-readable form:
    // {"level":"Full","ok":true,"issues":[{"severity":..,"code":..,
    //   "table":..,"column":..,"page":N,"row":N,"detail":..}, ...]}
    std::string to_json() const;
};

const char* check_level_name(Check level);
const char* severity_name(Severity severity);

class Validator {
public:
    static ValidationReport validate(const std::string& path, Check level = Check::Full);
    static ValidationReport validate(const std::function<Page(std::uint32_t)>& read_page,
                                    std::size_t page_count, Check level = Check::Full);
};

} // namespace jet4
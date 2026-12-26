<div align="center">

# jet4

### A fully functional Jet4 (Access 2000/2003) database engine, written from scratch in C++20

**Read · Write · DDL · Indexes · Transactions · Validation · Repair · Compact · Import/Export**

[![Version](https://img.shields.io/badge/version-0.4.5-blue.svg)]()
[![Language](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)]()
[![Build](https://img.shields.io/badge/CMake-3.20%2B-064F8C.svg)]()
[![Platforms](https://img.shields.io/badge/macOS%20%7C%20Linux%20%7C%20Windows-supported-green.svg)]()
[![Dependencies](https://img.shields.io/badge/engine%20dependencies-none-brightgreen.svg)]()
[![License](https://img.shields.io/badge/license-Proprietary-red.svg)](LICENSE)

[License](#license) · [Quick start](#quick-start) · [Features](#features) · [Architecture](#architecture) · [CLI](#cli-jet4_map) · [Performance](#performance) · [Testing](#testing)

</div>

---

## The achievement

`jet4` is a complete, production-grade Jet4 database engine implemented
from scratch in modern C++20 — no libmdb, no Java, no Qt, no runtime
dependencies in the engine itself. It reads and writes real-world
Access 2000/2003 `.mdb` files byte-compatibly enough that **Microsoft
Jet/DAO itself opens, reads, edits, and saves the files it produces**,
and it passes a full behavioral-parity gate against the reference
implementation (Jackcess) on a 76 MB, 151-table production database:

| Proof | Result |
|---|---|
| Canonical dump parity vs Jackcess (`Data.002`, 151 tables, 77,196 rows) | **0 differing cells** out of 4,821,391 |
| Index audit (74 indexes) | **292,191 entries, 0 structural errors** |
| Long-value (MEMO/OLE) audit | **8,559 referenced = 8,559 owned, 0 missing** |
| Full CTest suite | **20/20 tests passing** (incl. Jackcess-oracle gates) |
| DAO (Microsoft Jet 4.0) open/read/**write** verification | **Clean** — edits made by DAO itself re-validate in jet4 |
| Fuzzing (seeded mutation harness, ASan/UBSan builds) | Clean; deterministic seed+iteration repro |

What makes this notable: Jet4 is a hostile format to reimplement —
usage-map ownership graphs with two opposite bit polarities, TDEF
catalog pages with in-place patching, prefix-compressed index trees,
chained long values with packed fragments, several distinct
numeric/datetime representations, and DAO-strictness traps that
tolerant readers (including Jackcess) accept but the real Microsoft
engine rejects on open. Every one of those was found, understood, and
handled — including three writer bugs that only showed up when a real
application (Bahi-Khata, a VB6/DAO accounting product) tried to open
and edit exported files: header reserved-field handling, missing
MSysACEs rows for newly created tables, and usage-map segment pages
left marked free. All three are now guarded permanently by the
validator (`HeaderReservedNonZero`, `MissingAccessControlEntry`,
`MapSegmentMarkedFree`), so commit-time validation rejects a
regression before it ever reaches disk.

**Parity level: P5** — read (P0/P1), schema/DDL (P2), index + write +
transactions (P3), validation/repair (P4), import bridge + performance
(P5), all implemented and oracle-gated, with documented exceptions:
`COMPLEX_TYPE` column values are rejected, encrypted databases are
detected but not read, `ValidationRule` expressions are not evaluated,
and referential integrity is stored but not enforced on row writes.
See [`JET4_PARITY_ROADMAP.md`](JET4_PARITY_ROADMAP.md) for the full
phase-by-phase proof record.

---

## Quick start

### Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Requirements: CMake ≥ 3.20 and a C++20 compiler (Clang, GCC, or MSVC).
The engine has **zero third-party dependencies**. The optional
`jet4_map` CLI additionally links SQLite3 (`-DJET4_BUILD_MAP=ON`, the
default; turn it off for engine-only deployments, e.g. Windows).

### Your first database

```cpp
#include "jet4/database.h"
#include "jet4/table.h"
#include "jet4/validator.h"
#include <iostream>

int main() {
    // Open (read/write). Encrypted databases are rejected at open.
    auto db = jet4::Database::open("Data.002", jet4::OpenOptions{});
    if (!db.ok()) { std::cerr << db.status().message() << "\n"; return 1; }

    // Transactional write — commit validates the whole image first and
    // writes atomically (O_EXCL temp + fsync + rename + dir fsync).
    auto tx = db.value().begin();
    auto ledgers = db.value().table("Ledgers");
    if (!ledgers.ok()) return 1;

    auto rows = ledgers.value().scan_rows();
    for (auto& row : rows.value()) {
        // ... inspect / modify row.values ...
        auto st = ledgers.value().update(
            jet4::RowId{row.page_number, row.slot_index}, row.values);
        if (!st.ok()) { std::cerr << st.message() << "\n"; return 1; }
    }
    auto committed = tx.value().commit();
    if (!committed.ok()) { std::cerr << committed.message() << "\n"; return 1; }

    // Validate any file at any strictness level.
    auto report = jet4::Validator::validate("Data.002", jet4::Check::Full);
    std::cout << "issues=" << report.issues.size()
              << " ok=" << report.ok() << "\n";
    return 0;
}
```

### Dependencies at a glance

| Component | Depends on |
|---|---|
| `libjet4` engine | nothing (C++20 standard library only) |
| `jet4_map` CLI | libjet4 + SQLite3 |
| Tests | Java 17 + Jackcess oracle (built offline from source into `tests/oracle/`, only for parity gates) |

---

## Features

- **Full read path** — whole-file and paged (`pread` LRU, bounded RSS)
  read-only opens; all Jet4 column types with exact typed values
  (`Money`, `Numeric`, `ExtDateTime`, `Guid` are first-class, never
  lossy strings).
- **Full write path** — insert/update/delete/clear with stable RowIds,
  Jackcess-layout overflow relocation on growth, packed-page rewrite on
  shrink, and failure-atomic single-row writes inside snapshot
  transactions.
- **DDL** — create/drop/rename tables; add/drop/rename columns; create/
  drop/rename indexes; relationships — all in-place on the existing
  TDEF/catalog identity, with ACL (MSysACEs) maintenance.
- **Indexes** — prefix-compressed B-tree maintenance (balanced multi-way
  splits), unique/PK/required/ignore-nulls, descending and composite
  keys, tree-descent seek/range, snapshot cursors, per-index audit and
  rebuild with unique-count healing.
- **Long values** — inline/packed/chained MEMO & OLE storage with
  Jackcess-exact packing (`findFreeRowSpace` single-candidate semantics),
  ownership auditing, and eager reclamation on delete/clear.
- **Compressed-Unicode text** — FF FE-header single-byte encoding when
  the column flag allows it (matching Access), plain UTF-16LE otherwise.
- **Validation** — layered checks (Header/Structure/Rows/Indexes/
  LongValues/Cross/Full/Strict) with machine-readable reports; the same
  Full validation gates every commit.
- **Compact & repair** — logical rebuild into a fresh file preserving
  catalog objects, properties, relationships, queries and ACLs
  byte-for-byte; damaged-source salvage with per-table quarantine.
- **Transactions** — snapshot isolation in memory, atomic file replace
  on commit (temp + fsync + rename + directory fsync), opt-in
  `<path>.lock` advisory locking (POSIX `flock` / Windows `LockFileEx`).
- **Autonumbers** — LONG counter and GUID generation with Jackcess
  semantics (explicit values honoured, failed inserts restore the
  counter, rolled-back transactions leave gaps via a high-water mark).
- **Constraints** — unique/PK/required indexes, column `Required` /
  `AllowZeroLength` properties enforced on write.
- **Import/export bridge** — `jet4_map` canonical/JSON/legacy-compat
  dumps, Jet→SQLite import, and mapping-file-driven SQLite↔Jet export
  and merge (see [CLI](#cli-jet4_map)).
- **Hardening** — seeded mutation fuzzing, ASan/UBSan-clean test
  builds, corrupt-file differential gates, 2 GiB format ceiling
  enforced, encrypted files rejected at open.

---

## Architecture

```
include/jet4/   Public API: Database, Table, Validator, IndexCursor,
                Schema/DDL specs, typed Values, Status/Result
src/
  page.*        4 KiB pages, slot arrays, header fields
  usage_map.*   per-table/index/LVAL ownership bitmaps (inline and
                0x05 reference-segment forms, both polarities)
  allocator.*   global free-pool allocation with reuse
  tdef.*        table-definition parse/serialize/patch
  row.*         row decode (incl. overflow chains, LVAL following)
  row_encode.*  row encode (compressed text, inline/packed/chained LVAL)
  index*.cpp    index trees: seek, cursor, maintain, audit, keys/collation
  collation_*   the three Jet4 sort orders, Jackcess-exact
  table.cpp     insert/update/erase/clear, stable-RowId placement
  database.cpp  open/create, catalog, transactions, commit path
  ddl.cpp       schema evolution inside the live transaction
  compact.cpp   rebuild into a fresh file
  repair.cpp    logical rebuild + raw salvage fallbacks
  validator.cpp layered structural/semantic validation
  file.cpp      atomic durable writes, locking, paged reads
tools/
  jet4_map/     the mapping CLI (only target linking SQLite)
  compact_db.cpp, fix_header.cpp, uncorrupt_bahi_khata.cpp utilities
tests/
  oracle/       Jackcess-based behavioral oracle (Java, offline-built)
  test_*.cpp    unit/feature tests; run_*.sh gates (parity, A/B, fuzz, perf)
```

**Write model in one paragraph.** New pages come from the global free
pool first (pages released by `clear()`, drop, index rebuild and LVAL
release) and only then from EOF appends, so rebuilds stay native-sized.
Row updates keep the header RowId stable: shrink/equal rewrites in
place (packed page rewrite for shrink), growth relocates the body to a
deleted-marked slot and points the header at it via the overflow flag —
the Access/Jackcess layout. `commit()` runs `Check::Full` validation
over the complete in-memory image and only then replaces the file
atomically; any failure leaves the previous file intact and rollback
still possible. Transactions are snapshot-based (≈2× file size in
memory while active) with no savepoints or nesting.

**DAO-strictness details** (found by testing against the real
Microsoft Jet engine, now permanent validator guards):
usage-map segment pages must be marked used in the global map; the
header field at offset 124 must be zero (it is *not* a page count —
nonzero makes DAO refuse to open the file); every table must carry
MSysACEs rows or DAO denies all access to it; atomic-commit temp files
must not be owner-only.

---

## CLI: `jet4_map`

The mapping-driven bridge between SQLite and Jet4 files. The engine
stays dependency-free; only this tool links SQLite.

```
jet4_map dump    --file Data.002 [--tables A,B] [--json|--compat-legacy] [--paged]
jet4_map scan    --file Data.002 [--tables A,B]
jet4_map schema  --file Data.002
jet4_map check   --file Data.002 [--level full|strict|rows|...] [--json]
jet4_map repair  --file damaged.mdb --out repaired.mdb --template empty.mdb [--json]

jet4_map export  --mapping schema_mapping.json --sqlite ERP.db \
                   --template Data.001 --out Data.010.002
jet4_map insert  --mapping schema_mapping.json --sqlite ERP.db \
                   --target Data.002 --out Data.002.export [--append] [--dry-run]
jet4_map verify  --mapping schema_mapping.json --sqlite ERP.db \
                   --template Data.001 --out Data.010.002 [--reference Data.002]
jet4_map import  --file Data.002 --sqlite out.db [--tables A,B]
```

`insert` always copies `--target` to `--out` first (paths must
differ), rebuilds mapped tables inside a transaction, and commits only
after Full validation passes; `--dry-run` rolls back and reports the
hash before/after. The target file is never opened for writing.

---

## Performance

Measured on the parity corpus (`Data.002`: 76 MB, 151 tables,
77,196 rows, 292,191 index entries):

| Operation | Result |
|---|---|
| Index seek (`find_first`, tree descent) | **56 ms / 1,000 probes** (was 11.6 s row-scan) |
| Bulk insert | **50,000 rows in ~13 s** (was >300 s) |
| Row updates | 10,000 updates in ~7 s |
| Paged read-only scan RSS | **~8 MB** (vs ~159 MB whole-file) |
| Canonical dump parity vs Jackcess | **0 diffs / 4,821,391 cells** |

The writer is whole-file by design (snapshot transactions); read-only
paged opens stream through a bounded LRU cache at any file size.
Benchmarks: `jet4_bench` + `tests/run_perf.sh` (the `jet4.perf` gate).

---

## Testing

```bash
ctest --test-dir build --output-on-failure   # 20 tests
```

- **Parity gate** (`run_parity.sh`) — canonical dump vs Jackcess on the
  full production corpus; order-independent multiset comparison.
- **A/B gate** (`run_ab.sh`) — legacy-dump compatibility proof.
- **Corrupt gate** (`run_corrupt.sh`) — mutated-file differential
  behavior vs the oracle.
- **DDL gate** (`run_ddl.sh`) — Jackcess-authored fixtures → engine DDL
  → Jackcess read-back, plus compact.
- **Fuzzing** — seeded standalone mutation harness (`jet4_test_fuzz`,
  deterministic repro by seed+iteration), ASan/UBSan build option
  (`-DJET4_SANITIZE=ON`), nightly long runs in CI.
- **Perf gate** (`run_perf.sh`) — seeks, scans, bulk writes, RSS bounds.
- **Release gate** (`run_release.sh`) — full CTest + parity + corrupt
  re-verification with a report artifact.

Gates skip cleanly (exit 77) when Java 17 or a reference corpus is
unavailable, so the suite stays green on engine-only machines.

---

## Support matrix

| Area | Supported | Notes |
|---|---|---|
| Read | Jet4 (Access 2000/2003), all types except COMPLEX_TYPE values (rejected) | Whole-file or paged; stale maps salvaged only when TDEF row_count > 0 |
| Write | Insert/update/delete/clear; DDL (columns, indexes, tables, relationships) | Single-writer snapshot transactions; no savepoints |
| Types | BOOLEAN, BYTE, INT, LONG, MONEY, FLOAT, DOUBLE, SHORT_DATE_TIME, BINARY, TEXT, OLE, MEMO, GUID, NUMERIC, BIG_BINARY, BIG_INT, EXT_DATE_TIME | Exact typed values; ~4060-byte non-LVAL row cap |
| Indexes | Unique/PK/required/ignore-nulls, descending, composite; seek/range/cursors | `unique_entry_count` maintained and healed on rebuild |
| Constraints | Unique/PK/required indexes, Required/AllowZeroLength, autonumber (LONG + GUID) | ValidationRule not evaluated; FK stored, not enforced |
| Encryption | Detected and rejected | No RC4 read/write |
| Forms/reports/macros/VBA/queries | Preserved byte-for-byte by compact/repair; incompatible structural DDL rejected | Not editable |
| Limits | File ≤ 2 GiB; writer memory ≈ 3× file size at commit | Paged opens for large-file reads |

---

## Version

**jet4 v0.4.5** — native-density exports (page reuse + compressed text),
permanent DAO-strictness validator guards, and the native-layout blank
seed workflow used by downstream applications.

History is recorded phase-by-phase in
[`JET4_PARITY_ROADMAP.md`](JET4_PARITY_ROADMAP.md).

---

## License

**Proprietary — all rights reserved.** jet4 is **not** open source.

Anyone who wants to use jet4 in their application must first obtain
permission from the Licensor at **dhotindustries@gmail.com**.
Use in any commercial project or product additionally requires a
one-time license fee of **USD $9.99 per commercial project/product**.

Use without permission — or commercial use without paying the fee —
is strictly prohibited and constitutes copyright infringement. A
person or entity found using jet4 in non-compliance with these terms
is strictly liable, for the infringing software as a whole, to pay
**USD $100,000** in addition to any other damages and legal costs
available under applicable law.

The full terms are in [`LICENSE`](LICENSE). Evaluation without
shipping the software is permitted without a fee.

# Jet4 Engine — Robustness & Full-Parity Roadmap

**Status:** living document · **Baseline:** commit `7197042` (mapping CLI + index/LVAL hardening)
**Scope:** `jet4/` engine, `jet4/tools/jet4_map`, and the legacy bridge in `src/engine/jet4_*`
**Rule:** Jackcess is the behavioural oracle. libmdb is a cross-check, never the authority.

---

## 1. How to use this document

This is the single decision record for making the Jet4 engine dependable enough to
replace the libmdb-based read path and to own all Jet4 reads, writes, repairs, and
imports.

Read it in this order:

1. §2 ground truth and non-negotiable invariants
2. §3 current baseline and known gaps
3. §4 parity matrix
4. §5 phases in execution order
5. §6 risk register and release gates
6. Appendices for the exact Jackcess/libmdb files to consult

A phase is complete only when its **Exit gate** is green in CI. “Works on
`Data.002`” is evidence, not a gate.

### Parity levels

| Level | Meaning |
|---|---|
| **P0 — Row parity** | Same live/deleted/overflow row membership as Jackcess |
| **P1 — Value parity** | Same typed values, nulls, dates, money, text, memo/OLE |
| **P2 — Schema parity** | Same table/column/index metadata and DDL behaviour |
| **P3 — Write parity** | Same insert/update/delete/index/LVAL/count semantics |
| **P4 — Recovery parity** | Same salvage, validation, and repair outcomes |
| **P5 — API parity** | Named access, cursor/seek, streaming, diagnostics, performance |

---

## 2. Ground truth and non-negotiable invariants

### 2.1 Reference hierarchy

1. **Jackcess** (`third_party/jackcess/`) — normative for Jet4 semantics.
2. **This engine's validator + Jackcess `Check`/`IndexCheck`** — proof harness.
3. **libmdb** (`third_party/libmdb/`) — behaviour comparison and historical bug source.
4. **`src/engine/jet4_reader.cpp` / `jet4_writer.cpp`** — the legacy path we are replacing;
   useful for compatibility tests, not for new semantics.

### 2.2 Invariants that must never regress

- **Row membership:** `0x8000` = deleted, `0x4000` = overflow, offset = `0x1FFF`.
  Deleted first, then follow overflow. Overflow targets are always deleted-marked.
- **NULL is not empty.** `std::monostate` and `""`/`0` are distinct values.
- **Global usage map polarity is inverted:** global bit set = *free*.
  Table/index/LVAL map bit set = *owned / has free space*.
- **LVAL pages are shared.** Never free a page that still hosts another long value.
- **Index entries are `(key, rowid)`.** Never compare the key alone.
- **Index separators are `max(key,rowid)` of the left page.**
- **Commit is all-or-nothing:** validate the whole image, write a temp file, fsync, rename.
- **No silent row loss.** Any decode or ownership failure must be reported, not skipped.
- **Every error carries context:** table, column, page, row, and detail.

### 2.3 Do not copy from libmdb

- `data.c` treats `0x4000` as “deleted” and `0x8000` as “lookup”; that is inverted
  for Jet4. `jet4_reader.cpp` exists because of this bug.
- libmdb formats dates with locale-dependent `strftime`; Jet4 dates are OLE doubles.
- libmdb renders booleans as text `"0"`/`"1"`; keep typed booleans internally.
- libmdb’s write path (`write.c`) predates our transactional writer; do not route
  new writes through it.
- libmdb’s catalog assumptions are not sufficient for relationships, properties,
  ACLs, or DDL parity.

---

## 3. Current baseline (what is already proven)

### 3.1 Green

- Fresh export: **66,233 rows, 0 failures**, validator `ok (3)` (3 pre-existing LVAL pages).
- Insert into a `Data.002` copy: **66,233 rows, 0 failures**, baseline `1,022` warnings,
  original SHA-256 unchanged.
- Jackcess on export: `Check OK tables=145 rows=66272`, `IndexCheck OK indexes=73`.
- Jackcess on insert: `Check OK tables=151 rows=76219`, `IndexCheck OK indexes=74`.
- Trial balance: Dr = Cr = `23,173,587,848.53`, diff `1E-10`; 0 unbalanced vouchers.
- Row-count parity with `mdb-count` on sampled tables (Transactions, StockTransactions,
  SaleTransportationDetail, TDSDeductions, Ledgers, Groups, CustomClosingStocks,
  MillingVouchers).
- `Transactions` / `MillingVouchers` / `TDSDeductions` builders, null text semantics,
  `JFormSaleStatus`, voucher-derived `PurchaseType`/`PlaceOfSupply`/`CreditStatus`.
- LVAL reclamation on `clear`/single-row `erase`/`update`; shared pages preserved.
- Index split/routing fixes, global usage-map polarity fix, multi-table compaction.
- `Table::clear`, `insert/update/erase`, unique-index rejection, atomic commit/rollback.

### 3.2 Known gaps

| Gap | Today | Target |
|---|---|---|
| Stale usage maps | `scan_rows()` trusts the owned map; no salvage | Linear fallback when map is empty/owner-mismatched |
| Scan diagnostics | Decode failures silently skipped | `ScanReport` with counts and first error |
| Overflow rows | One hop only | Hop-capped chain with cycle detection |
| Deleted rows | Not exposed | Optional `include_deleted` scan |
| Row access | Positional `Row.values` | Named `RowView` + streaming cursor |
| File I/O | Whole file loaded into memory | Paged reader + optional cache |
| MONEY | Scaled `int64` by contract | `Money` decimal wrapper |
| NUMERIC | Raw bytes | Decimal decode/encode |
| EXT_DATE_TIME | Raw bytes | Typed extended date |
| COMPLEX_TYPE | `int32` fallback | Explicit unsupported or attachment support |
| Collation | General Legacy v0 only | Registry + explicit rejection of unsupported sort orders |
| Index reads | Full scan only | Index cursor, equality/range seek |
| DDL | `create_table` only | Add/drop/rename column and index; relationships/properties |
| Compact/repair | User tables only | Preserve queries, relationships, properties, ACLs |
| Validation report | Console text | Machine-readable JSON + strict mode |
| Encryption | Detected/unsupported | Detect cleanly; optional RC4 later |
| Import | ERP → Jet only | Jet → SQLite/ERP `import`/`dump` command |
| Fuzz/CI | Ad-hoc 200-iteration loop | Corpus + libFuzzer + sanitizer CI |

---

## 4. Parity matrix

| Capability | Jackcess reference | libmdb reference | jet4 today | Target |
|---|---|---|---|---|
| Live row scan | `TableImpl`, `TableScanCursor` | `data.c` (flags inverted) | `Table::scan_rows` | P0 |
| Deleted rows | `TableImpl` row state | `data.c` | not exposed | P0 |
| Overflow chains | `TableImpl.positionAtRowData` | `data.c` | one hop | P0 |
| Stale usage maps | `UsageMap` | `map.c` | trust map | P0 |
| Scan stats | `ErrorHandler` | `stats.c` | none | P0 |
| Memo/OLE | `LongValueColumnImpl` | `data.c` | full LVAL chain | P1 |
| Text/Unicode | `TextColumnImpl` | `iconv.c` | UTF-16LE/compressed | P1 |
| Dates | `ColumnImpl` / `DateTimeType` | `data.c` | OLE `DateTime` | P1 |
| Money | `ColumnImpl.readCurrencyValue` | `money.c` | scaled `int64` | P1 |
| Numeric | `ColumnImpl.readNumericValue` | `data.c` | raw bytes | P1 |
| Extended date | `ColumnImpl.readExtendedDateValue` | `data.c` | raw bytes | P1 |
| Boolean | `ColumnImpl` null mask | `data.c` | typed bool | P1 |
| Collation | `GeneralIndexCodes` etc. | `index.c` | General Legacy v0 | P1 |
| TDEF/DDL | `TableDefinitionImpl`, `TableCreator` | `table.c` | parse + create table | P2 |
| Relationships | `Relationship`, `RelationshipImpl` | `catalog.c` | none | P2 |
| Properties/ACL | `PropertyMap`, `DatabaseImpl` | `props.c` | none | P2 |
| Index read | `IndexCursorImpl`, `IndexPageCache` | `index.c` | full scan | P3 |
| Index write | `IndexData`, `TableMutator` | `write.c` | insert/split/rebuild | P3 |
| Row insert/update | `TableMutator`, `TableUpdater` | `write.c` | insert/update/erase/clear | P3 |
| Autonumber | `TableMutator` | `write.c` | partial | P3 |
| Constraints | `util/ColumnValidator`, `impl/InternalColumnValidator` | — | unique only | P3 |
| Transactions | `PageChannel` | — | snapshot + commit | P3 |
| Validation | `DatabaseTest` checks | `stats.c` | structural + index + LVAL | P4 |
| Repair/salvage | `DatabaseImpl` | `dump.c` | rebuild + raw fallback | P4 |
| Encryption | `CodecHandler` | `rc4.c` | unsupported | P4 |
| Import bridge | — | — | none | P5 |

---

## 5. Phases

### Phase 0 — Freeze the oracle and make parity measurable

**Goal:** every later change is judged by a reproducible Jackcess-vs-engine diff.

**Reference:** `third_party/jackcess/src/test/java` and the existing `/tmp/scratchpad/jv`
tools (`Check`, `IndexCheck`, `SumTx`, `VoucherBalance`, `Dump2`).

**Work**

- [x] Record the baseline commit and exact commands in `jet4/tests/README`.
- [x] Add fixtures:
  - [x] `Data.001` (blank seed) and `Data.002` (real reference) as live references.
  - [x] Synthetic Jackcess-generated files: empty table, every Jet4 scalar type,
        null vs empty, multibyte/emoji text, long text (>1 page), OLE, multi-page
        LVAL, deleted rows, descending and composite indexes, unique index,
        autonumber.
  - [x] Corrupt-file corpus: truncated file, bad catalog TDEF, bad signature.
  - [ ] Overflow row, stale usage map, duplicate unique key fixtures
        (deferred to Phases 1, 4, and 7 where the engine can act on them).
  - [ ] Double-owned page, orphan page, LVAL cycle, overflow cycle, foreign data
        page (Phase 7 corrupt corpus).
- [x] Add a canonical oracle dump: Jackcess and the engine both write
      `table \t column \t TYPE \t value`, with null (`\N`) and empty (`""`)
      distinguished; comparison is an order-independent multiset diff.
- [x] Add `jet4/tests/run_parity.sh` + `run_parity.py` that diff the two dumps.
- [x] Add CTest targets for the six existing `jet4_test_*` binaries and the
      parity harness (`ctest` now reports 7 tests).
- [x] Add `jet4_map dump --file PATH [--tables A,B] [--out FILE]` for the engine
      side (mapping/SQLite independent).
- [ ] Add `--format json` (Phase 8, when the import bridge needs it).
- [ ] CI: macOS + Linux at minimum; Windows once the build is stable (Phase 10).

**Exit gate**

- [x] `ctest` runs all unit tests (6 + parity, all green).
- [x] `run_parity.sh` reports **0 row/value differences** on the synthetic clean
      corpus, `Data.001`, and `Data.002`.
- [x] Corrupt corpus produces a defined error, never a crash or silent truncation.

**Phase 0 proof (2026-10-31)**

| Check | Result |
|---|---|
| Synthetic `types.mdb` + `schema.mdb` | 0 differing cells |
| `Data.001` | 0 differing cells, 145 tables |
| `Data.002` | 0 differing cells, 151 tables, 4,821,391 cells |
| `ctest --test-dir jet4/build` | 7/7 passed |
| Corrupt fixtures | all rejected with a specific message; no signals |

Engine fixes required to reach the gate: sparse `column_number` row vectors,
UTF-16 surrogate-pair decoding, Jackcess-compatible fixed-text padding,
variable-marked fixed-width system columns, and strict `Database::open` checks
(signature + readable catalog).

---

### Phase 1 — Read parity: membership, diagnostics, streaming

**Goal:** P0 row parity and a read API that is safe to use for import.

**Reference**

- Jackcess `TableImpl.RowState`, `TableImpl.positionAtRowHeader`,
  `TableImpl.positionAtRowData`, `TableScanCursor`.
- libmdb `data.c` only to confirm the inverted flag behaviour we must avoid.
- Legacy `src/engine/jet4_reader.cpp` for its salvage fallback and `ReadStats`
  (keep the behaviour, move it into the engine).

**Work**

- [x] Introduce `ScanOptions` and `ScanReport` in `include/jet4/table.h`:

  ```cpp
  struct ScanOptions {
      bool include_deleted = false;
      bool salvage_stale_maps = true;
      bool follow_overflow_chains = true;
      std::size_t max_overflow_hops = 8;
      bool include_lval_refs = false;
  };
  struct ScanReport {
      std::size_t live_rows = 0, deleted_rows = 0;
      std::size_t overflow_followed = 0, overflow_broken = 0;
      std::size_t invalid_slots = 0, empty_slots = 0, decode_failed = 0;
      std::size_t owner_mismatch = 0, salvage_pages = 0;
      std::optional<Status> first_error;
  };
  ```

- [x] Add `Table::scan(const ScanOptions&, ScanReport*)` and keep
      `scan_rows()` as a wrapper with defaults.
- [x] Implement the stale-map fallback: if the owned map yields no pages, or a page’s
      TDEF pointer does not match, linear-scan the file once and keep pages whose
      TDEF pointer matches. Same logic as `jet4_reader.cpp` `mapStarved`.
      Guard: only when the TDEF row count is non-zero, so detached ghost pages of
      a legitimately empty table are not resurrected.
- [x] Replace the single overflow hop with a loop: cycle detection, hop cap, and
      propagate `lval_pages` through the recursive decode.
- [x] Add `scan_deleted_rows()` (or `include_deleted`) for diagnostics and legacy-name
      recovery. Never use deleted rows for counts/balances.
- [x] Stop silent drops: on `RowCodec::decode` failure, increment `decode_failed` and
      retain the first `Status` with page/row context.
- [x] Add `Table::column_index(name)` and a `RowView` that reads by name without
      building a `map<string, Value>` per row.
- [x] Add `TableCursor` (`next()`, `reset()`, `close()`) so import can stream instead
      of materialising the whole table.
- [x] Add `Database::open(path, OpenOptions{read_only, paged, cache_pages})` and an
      optional LRU page cache; keep whole-file mode for writers.
- [ ] Add an API compatibility shim matching `jet4_reader` output on demand:
      `read_table_strings(mdb, table, ReadStats*)`.
      Deferred to Phase 9: the exact string-formatting compatibility mode is
      already scheduled there and would otherwise be implemented twice.

**Exit gate**

- Synthetic corpus: live/deleted/overflow membership identical to Jackcess.
- Stale-map fixture recovers every row and reports `salvage_pages > 0`.
- Corrupt-row fixture reports `decode_failed` and the first error instead of dropping silently.
- Streaming scan peak memory stays below one table’s row set; benchmark recorded.

**Phase 1 proof (2026-11-01)**

| Check | Result |
|---|---|
| `ctest --test-dir jet4/build` | 8/8 passed (`jet4.scan` added) |
| Reference cursor vs `Table::scan` | identical page/slot/value vectors, 145 tables / 172 live rows |
| Deleted rows | erase → 2 live rows, 1 diagnostic deleted row recovered |
| Corrupt slot | `invalid_slots >= 1`, healthy rows preserved, contextual `first_error` |
| Stale owned map | `salvage_pages >= 1`, all live rows recovered; disabled salvage → 0 rows |
| Ghost-page guard | TDEF `row_count == 0` + stale map → 0 rows, `salvage_pages == 0` |
| Overflow fixture | `overflow_followed == 1`, reassembled text matches Jackcess |
| `Data.001` | 0 differing cells, 145 tables, 6,979 cells |
| `Data.002` | 0 differing cells, 151 tables, 4,821,391 cells |
| Streaming peak RSS | 6.5 MiB paged vs 158.0 MiB whole-file; identical scan reports |

The `Data.002` gate caught a real regression: blindly linear-salvaging a TDEF
with `row_count == 0` resurrected 31 ghost rows from a detached Temp table
(`TempEWayTableByIRN`) that Jackcess reports as empty.  Salvage now requires a
non-zero TDEF row count; `jet4.scan` covers both the salvage and ghost cases.

**Exit gate:** met (the `read_table_strings` shim moves to Phase 9, where the
exact legacy string-formatting compatibility mode is defined).

---

### Phase 2 — Value parity: types, dates, money, collation

**Goal:** P1 typed-value fidelity for every Jet4 type that can appear in real files.

**Reference**

- `ColumnImpl.readCurrencyValue`, `readNumericValue`, `readExtendedDateValue`,
  `writeExtendedDateValue`, `toBigDecimal`, `toUnscaledByteArray`.
- `TextColumnImpl` for compressed Unicode and trailing spaces.
- `GeneralIndexCodes`, `GeneralLegacyIndexCodes`, `General97IndexCodes`.
- libmdb `money.c`, `iconv.c` for legacy cross-checks.

**Work**

- [x] Add `Money { std::int64_t scaled; }` (scale 4) and a decimal accessor; stop
      exposing money as an indistinguishable `int64_t`.
- [x] Decode `NUMERIC` (0x10) per Jackcess: sign byte + 16-byte magnitude + column
      scale; add round-trip tests against Jackcess `BigDecimal`.
- [x] Decode `EXT_DATE_TIME` (0x14) into a dedicated `ExtDateTime { days, seconds,
      nanos }` and encode it back; cover the full 0001-01-01..9999-12-31 range and
      100 ns fractions.
- [x] Make `COMPLEX_TYPE` (0x12) return `UnsupportedComplexType` with table/column
      context instead of a meaningless `int32`. Decide separately whether attachments
      are in scope (see §7).
- [x] Verify GUID byte order and binary/BigBinary lengths against Jackcess.
- [x] Text:
  - [x] Confirm compressed-Unicode segment switching at `0x00` for every fixture.
  - [x] Preserve/trim trailing spaces exactly like Jackcess; document the rule.
        (Jet pads fixed text; variable text is stored verbatim; neither side trims.)
  - [x] Reject or transcode non-UTF-16 text deterministically
        (`TextNotRepresentable` from the collation encoder).
- [x] Date/time: centralise OLE base `1899-12-30`, day fraction rounding, and
      null handling; never format through the OS locale.
- [x] Collation:
  - [x] Replace the single General Legacy path with a registry keyed by header
        `sort_order` and version.
  - [x] Support `General Legacy`, `General`, `General 97`; return
        `UnsupportedSortOrder` for the rest.  **Decision:** Simple and Unicode are
        intentionally unsupported rather than guessed at, because Jackcess
        implements only the three General orders and an approximated weight table
        would emit keys whose ordering we cannot guarantee.  `sort_order == 0`
        resolves to the Jet4 default (General Legacy), matching Jackcess
        `readSortOrder`.
  - [x] Prove index order and equality for accents, case, width, trailing spaces
        and surrogate pairs.
- [x] Add a type matrix fixture with one row per type, null and non-null, min/max.
      `matrix.mdb` adds NUMERIC at scales 0/4/10, GUID zero/all-FF/random, binary
      lengths 0/1/9/17, trailing-space and surrogate text, and integer/float
      boundaries.

**Phase 2 result (verified)**

| Check | Result |
|---|---|
| `jet4.types` | 95 checks: money/numeric/EXT_DATE_TIME formatting, collation resolution, Access-authored text key vectors, per-type index bytes, truncation digest |
| `jet4.roundtrip` | 47 checks over 4 boundary rows; write→read→write→read is value-identical (bit-exact floats, byte-exact numerics) |
| `jet4.indexkeys` | 267,584 stored entries from `V2000/testIndexCodesV2000.mdb`; 0 mismatches, 0 indexes skipped |
| `matrix.mdb` parity | 68 cells, 0 differing |
| `Data.001` / `Data.002` | 0 differing cells (6,979 / 4,821,391) |
| Unsupported input | Simple/Unicode sort order and COMPLEX_TYPE fail with a specific `ErrorCode` |

NUMERIC file values keep the 16-byte magnitude in canonical big-endian order so
comparisons and round trips are precise; the writer converts to Jackcess's
4-byte little-endian groups per 32-bit word.  Jet4 marks NUMERIC columns
variable-length, so `RowCodec::encode` emits the 17-byte payload on the variable
path (the fixed path is kept for the occasional fixed numeric column).
Index keys use the Jet4 legacy NUMERIC descriptor (`LEGACY_NUMERIC_INDEXES`).


**Exit gate**

- Jackcess dump and engine dump match exactly for the type matrix.
- Money/numeric/ext-date round-trip through write→read→write is byte-stable.
- Unsupported collation/complex type fails with a specific `ErrorCode`, not garbage.

---

### Phase 3 — Schema and catalog parity

**Goal:** P2: the engine understands and can preserve the whole Jet4 schema, not just
table rows.

**Reference**

- `TableDefinitionImpl`, `TableCreator`, `ColumnBuilder`, `IndexBuilder`,
  `PropertyMap`, `RelationshipImpl`, `DatabaseImpl`.
- libmdb `table.c`, `catalog.c`, `props.c` as cross-checks.

**Work**

- [x] Expose a first-class schema API: `Database::tables()`, `Table::def()`,
      `Column` flags (fixed/variable, auto, calculated, hidden, security,
      compressed, hyperlink, append-only, complex), `IndexDef`.
- [x] Parse and preserve column defaults, validation rules, input masks, captions,
      descriptions, and format properties.
- [x] Parse and preserve relationships (`MSysRelationships`) including cascade flags.
- [x] Preserve properties/ACL streams on `compact` and `repair`; today only user
      tables are rebuilt, so queries/relationships/properties can be lost.
- [x] Add DDL:
  - [x] `add_column`, `drop_column`, `rename_column`
  - [x] `create_index`, `drop_index`, `rename_index`
  - [x] `rename_table`, `drop_table`
  - [x] `create_relationship`, `drop_relationship`
- [x] Decide and document what is explicitly out of scope: forms, reports, macros,
      modules, VBA, saved queries. If out of scope, preserve them byte-for-byte on
      compact/repair and reject DDL that would invalidate them.
- [x] Catalog cache: build once, invalidate on DDL/compact; never rescan `MSysObjects`
      per table.

**Out of scope and DDL rejection rules**

Forms, reports, macros, modules, VBA and saved queries are preserved byte-for-byte
by `compact`/`repair` but are never edited. Non-table catalog objects keep their
original `Id` and property/ACL streams. Access system tables (`flags 0x80000002`)
are not recreated by compact/repair, and schema DDL targeting them is rejected.

Structural DDL is rejected rather than allowed to silently invalidate one of those
objects. Conservative guards:

- `drop_table`, `rename_table`, `drop_column`, `rename_column` are blocked when the
  database contains any form, report, macro or module.
- The same operations are blocked when the object/column name appears in any text
  value of `MSysQueries` (substring match, so a false positive blocks DDL).
- `drop_index` is blocked while a relationship of the same name exists, or while
  the index backs a referential-integrity relationship;
  `drop_column`/`drop_table` are blocked while an index or relationship still uses
  the column/table.
- `create_relationship` with referential integrity requires an existing matching
  unique index on the primary columns; non-RI relationships create no indexes.
  New relationship objects inherit an existing sibling/container ACE.
- Cascade flags are rejected unless referential integrity is enabled.

All DDL methods require an active `Database::begin()` transaction. Changes are
applied in place to the existing TDEF (the catalog `Id`), so relationships, ACLs
and saved queries keep resolving the same object; `commit` remains the single
atomic durability point. Adding a column does not rewrite existing rows (they carry
their own column count), matching Jackcess `TableUpdater.addColumn`.

**Phase 3 proof (2026-12-13)**

| Check | Result |
|---|---|
| Phase 3A canonical schema (`jet4_map schema`) | byte-identical, 6,036 records |
| Phase 3A schema suite (`jet4.schema`) | 629 checks, Jackcess `Check`/`IndexCheck` clean |
| Phase 3B DDL suite (`jet4_test_ddl`) | 102 checks, 0 failures |
| Jackcess `DdlCheck` on engine output | renamed/dropped table, index, column and engine-created non-RI/RI relationships all match |
| Jackcess `Check`/`IndexCheck` after DDL and compact | 2 tables / 6 rows / 3 indexes / 9 entries, no issues |
| `compact`/`repair` on `Data.002` | non-table objects, properties/ACL streams and `last_autonumber` preserved |
| `Data.002` parity | 151 tables, 4,821,391 cells, 6,036 schema records, 0 differences |
| Full CTest | 13/13 passed (`jet4.ddl` added) |
| DDL transaction semantics | require `begin()`; commit is the only durability point |

**Exit gate**

- Round-trip a Jackcess-created schema (tables, indexes, relationships, properties)
  through `open → compact → open` with no metadata loss.
- DDL tests pass against Jackcess-created fixtures.
- `compact` and `repair` preserve all non-table objects in `Data.002`.

---

### Phase 4 — Index parity: read cursors and write correctness

**Goal:** P3 index semantics and P5 index-assisted reads.

**Reference**

- `IndexData`, `IndexImpl`, `IndexPageCache`, `IndexCursorImpl`,
  `TableMutator.IndexDataState`, `IndexCodes` family.
- libmdb `index.c` for comparison only.

**Work**

- [x] Add read API: `Table::find_first(index, key)`, `find_range`, `IndexCursor`
      with `next/prev`, descending support, partial-key prefix matching, and
      multi-column keys.
- [x] Mirror Jackcess key rules exactly:
  - [x] `(key, rowid)` total order, never key-only.
  - [x] Descending byte inversion and first-bit handling per type.
  - [x] Null key encoding, empty text, variable-length binary segments.
  - [x] Access key-length limits and truncation behaviour.
- [x] Verify split/divider propagation with adversarial equal-key runs, long keys, and
      descending indexes; keep the multi-way split but prove it against Jackcess.
- [x] Verify unique-index behaviour with multiple nulls and with trailing spaces.
- [x] Maintain index page owned-maps, free-space maps, row counts, and unique counts.
- [x] Add an index rebuild path usable by `repair` and by explicit `reindex`.
- [x] Add an index audit: walked entries == live rows, strictly sorted, no duplicates
      for unique indexes, every entry points at a live row.

**Exit gate**

- `IndexCheck` parity on every fixture, including the adversarial index corpus.
- Index seek returns the same first row and range as Jackcess for 100% of probes.
- Rebuilding every index of `Data.002` is idempotent and validator-clean.

**Step 0 hardening (landed with Phase 4, prerequisite for trusting the audit)**

A robustness/security pass over the writer and parsers preceded the cursor
work: throwing `std::get` replaced by checked access in index-key encoding;
unsigned shifts for MONEY/BIG_INT decode; slot-index and TDEF
count-before-allocation validation; depth-capped, cycle-checked index walks;
loud (non-silent-null) corrupt LVAL/variable-offset row decode; propagated
usage-map/TDEF patch failures; pre-validated index keys and PK/required null
rejection in `Table::insert` (no silently unindexed rows); neighbour-aware
unique checks honouring `ignore_nulls` and all-null entries; owned-map bits
cleared when rebuilt index pages are released; `unique_entry_count`
maintained on insert and recomputed on rebuild; one unified commit path
(validate → `O_EXCL` temp file → fsync → rename → directory fsync) that only
clears transaction state after a successful write; honest rollback; encrypted
databases rejected at open; whole-file size capped at the Jet4 2 GiB ceiling;
opt-in advisory locking via `OpenOptions::lock_file` (`<path>.lock`, taken
automatically by `Database::create`).

Known Jackcess-matcher semantics mirrored by `find_first`: the search lands
on the first encoded-prefix entry and applies Jackcess's default matcher to
that one row (exact equality, except case-insensitive text on unique
indexes).  Encoded keys fold case/trailing spaces, so e.g. searching `"a "`
on a non-unique index misses the `"a"` row — identical to
`IndexCursorImpl.findFirstRowByEntry`.  One deliberate deviation: for
≥510-byte truncated keys the engine keeps scanning entries sharing the kept
508-byte prefix for a semantic match, where Jackcess checks only its single
landing row (a digest collision can make it miss a row whose stored key is
byte-identical).  Access's stored `unique_entry_count` is itself stale after
updates/deletes (20 of 74 Data.002 indexes drift in both directions while
every entry is structurally perfect), so drift is a validator *Warning* and
excluded from `IndexAuditReport::ok()`; `rebuild_index` recomputes the exact
value and heals it.

| Check | Result |
|---|---|
| Phase 4 seek suite (`jet4.indexseek`) | 8 walks + 5 reverse walks, 21 finds, 5 ranges — byte-identical to Jackcess `IndexSeekCheck` |
| Adversarial fixture audits | 8/8 indexes clean (entries==expected, sorted, keys recomputed byte-exact, unique counts match) |
| Write rules on fixture copy | multiple NULLs in unique index OK; duplicate `alpha`/`ALPHA` rejected; committed file passes Jackcess `Check`/`IndexCheck` |
| Reindex idempotence (fixture) | seek output byte-identical before/after rebuilding all 8 indexes |
| `Data.002` audit (all 74 physical indexes) | 0 missing/dangling/order/key/duplicate errors; 20 advisory unique-count drifts |
| `Data.002` rebuildall (74 indexes) | drifts healed 20 → 0, validator 0 errors, Jackcess `Check` + `IndexCheck` clean (151 tables, 292,191 entries) |
| `Data.002` parity | 151 tables, 4,821,391 cells, 6,036 schema records, 0 differences |
| Full CTest | 14/14 passed (`jet4.indexseek` added) |

---

### Phase 5 — Long-value (memo/OLE) parity

**Goal:** P1/P3 long-value correctness under insert, update, delete, clear, compact.

**Reference**

- `LongValueColumnImpl`, `MemoColumnImpl`, `UsageMap`, `TempPageHolder`.
- libmdb `data.c` only for legacy comparison.

**Work**

- [x] Confirm the LVAL header: flags `0x80` inline, `0x40` single page, chained pages,
      length field, write stamp; add comments with Jackcess line references.
- [x] Support multiple long values packed on one page and never free a shared page.
- [x] Reclaim single-row pages eagerly on `erase`/`update`; leave shared pages for
      compaction (current behaviour — keep it).
- [x] Handle zero-length long values as present-but-empty, not null.
- [x] Decode compressed memo segments; preserve OLE bytes exactly.
- [x] Enforce limits (`LongValueTooLarge`, `LongValueTooLong`, `TruncatedLongValue`,
      `LongValueCycle`, `LongValueLengthMismatch`) with context.
- [x] Add an LVAL audit: every referenced page owned, every owned page referenced or
      free, no cycles, lengths match concatenated chunks.
- [x] Test: 1-byte memo, page-boundary memo, multi-page memo, 4 KB+ memo, OLE,
      shared-page delete, update grow/shrink, clear table, compact.

**Exit gate**

- LVAL audit clean on `Data.002` and on all synthetic LVAL fixtures.
- Delete/update/clear leave no leaked pages beyond the documented shared-page policy.
- Jackcess reads back every long value byte-for-byte.

**Proof**

Constants are Jackcess-exact for Jet4 (`JetFormat` V2000 subclass):
inline ≤ 64 bytes, single-page ≤ 4076, chained chunks of 4072 after the
4-byte next pointer, maximum encoded payload `0x3FFFFFFF`
(`DataType.MEMO/OLE.getMaxSize()`), enforced in `write_long_value` with
`LongValueTooLarge`.  Decode is stricter than Jackcess on truncation
(hard `TruncatedLongValue`/`LongValueCycle` errors instead of partial
values), so a corrupt chain can never masquerade as a short valid value.

Write path changes: single-page values pack onto the last owned page in
the column free-space map that fits (mirroring
`LongValueBufferHolder`/`findFreeRowSpace`), with check-then-append
trials and free-bit refresh; chained fragments keep fresh pages.
`mark_lval_pages` now marks only true LVAL pages (global-map bitmap
pages appended during allocation were previously mis-marked owned).
Failed inserts release everything their encode allocated — fresh LVAL
pages are zeroed and unmarked, packed appends are removed slot-exactly
(`EncodeOptions::PackedLval`) — so a duplicate-key rejection carrying a
50 KB memo leaks nothing.  `TableCursor` discards LVAL refs/values
collected from deleted or failed rows, and `ScanReport` gained a
live-only decode-failure counter so deleted-row debris cannot fail an
audit of the live set.

`audit_long_values()` classifies every live value (inline/single/chained
via the new `LvalValueInfo` decode reporting) and cross-checks the
per-column owned/free-space maps.  The validator runs it under
`Check::LongValues|Full`: referenced-but-not-owned is an Error,
owned-but-unreferenced a Warning (Access defers some reclamation to
compaction in general, although Data.002 itself is exact).

| Check | Result |
|---|---|
| Phase 5 suite (`jet4.lval`) | fixture hashes byte-identical engine↔Jackcess (empty/null/1-byte/inline-boundary/unicode/single/chained/100 KB-deep-chains/OLE/embedded-NUL); audits clean |
| Packing probe | second 100-char memo reuses first's page (referenced-page count unchanged); deleting the packed row leaves the sibling intact under Jackcess read-back |
| Write scenario | erase + grow/shrink updates + deep-chain insert + duplicate-key insert (LVAL rollback) + clear commit; unreferenced-owned back to baseline (0); Jackcess `Check`/`IndexCheck`/hashes clean on engine-written file |
| `Data.002` LVAL audit | 15 tables, 8,559 referenced = 8,559 owned pages, 0 missing, 0 unreferenced, 0 decode errors |
| `Data.002` parity + compact (`jet4.schema`) | unchanged: 151 tables, 4,821,391 cells, 6,036 schema records, 0 differences |
| Full CTest | 15/15 passed (`jet4.lval` added) |

---

### Phase 6 — Write and transaction parity

**Goal:** P3 write semantics and crash-safe transactions.

**Reference**

- `TableMutator`, `TableUpdater`, `TableCreator`, `PageChannel`, `TempPageHolder`.
- libmdb `write.c` only as a historical cross-check.

**Work**

- [x] Row insert: max row size, variable/fixed layout, null mask, long-value promotion,
      overflow-row creation (if a row can exceed one page), and `RowTooLarge` handling.
- [x] Row update: in-place vs grow/shrink, slot movement, index delete+insert, LVAL
      reclamation, and rollback on any failure.
- [x] Row delete and `clear`: index rebuild, LVAL policy, row counts, page free maps.
- [x] Autonumber: allocate from TDEF `last_autonumber`, never reuse, survive rollback.
- [x] Constraints: required, allow-zero-length, validation rule, unique index; return
      the same class of error Jackcess does.
- [x] Transaction model:
  - [x] Document snapshot semantics and memory cost.
  - [x] Add savepoints or explicitly document no nesting.
  - [x] Crash injection: kill between write and rename, between fsync and rename,
        during index split.
  - [x] File locking / busy retry (`DatabaseBusy`, `FileInUse`).
- [x] Compaction:
  - [x] Preserve non-table objects and properties.
  - [x] Rebuild indexes and LVAL maps deterministically.
  - [x] Verify output with Jackcess + validator before rename.
- [x] Add a write-model document: page allocation, map polarity, append-only pages,
      why pages are not recycled in-session, and the exact commit sequence.

**Exit gate**

- Crash-injection suite leaves either the old file or the new file, never a mixed file.
- Insert/update/delete/clear fuzz loop followed by `Check::Full` + Jackcess `Check`
      for N iterations.
- Autonumber and unique/required/zero-length tests match Jackcess outcomes.

**Proof**

Update now follows the Jackcess layout model with a stable header `RowId`:
equal-size replaces in place, shrink rewrites the final page packed
(slot flags preserved, header untouched for overflow-headed rows), and
growth relocates the body to a new deleted-marked slot and points the
header at it with the overflow flag (the only way Access/Jackcess ever
create overflow rows — inserts reject >4060-byte bodies with
`RowTooLarge`, as does ours).  Every failure path restores saved page
images, releases freshly allocated LVAL pages (including packed-append
removal) and rebuilds indexes, so a duplicate-key update leaves the old
row byte-identical.  Two bugs were caught by the new tests during
development: the page rewrite initially zeroed the data-page header, and
the relocation slot index was taken from `append_row_to_page`'s boolean
return — both now covered by shrink/grow probes with Jackcess read-back.

Autonumber semantics mirror Jackcess `LongAutoNumberGenerator`
(pre-increment from the TDEF last-handed-out counter, explicit values
honoured and raising the counter, failed adds restoring it) with one
deliberate difference: a rolled-back *transaction* keeps its allocations
consumed via an in-memory high-water mark (gaps, never reuse in-session),
whereas Jackcess only restores on single-add failure.  `Required` /
`AllowZeroLength` column properties are enforced on insert/update when
the handle carries property maps; `ValidationRule` expressions are not
evaluated, matching Jackcess with expression evaluation disabled (its
default).  Savepoints are explicitly not supported (documented in the
README write model, with snapshot memory cost ≈2× file size + commit
buffer); `lock_file` returns `DatabaseBusy` immediately with no retry.

| Check | Result |
|---|---|
| Phase 6 suite (`jet4.write`) | autonumber 4→101→102, failed-add reuse (103), rollback gap (105); Required/AllowZeroLength rejections; update shrink/grow/shrink-overflowed/regrow/equal all `same_rowid=1`, duplicate update rejected with row intact — all read back identically by Jackcess |
| Fuzz (seeded, 300 ops + 500-op second seed) | model-checked insert/update/erase/clear with per-batch index+LVAL audits, periodic commit+reopen+`Check::Full`; Jackcess `Check`/`IndexCheck` clean on the result |
| Atomic failure | commit into a read-only directory fails, transaction stays rollback-able, file byte-identical |
| Crash injection | 5× SIGKILL during commit loops on Data.002 copies at varied delays: file always opens and passes `Check::Full` (old or new image, never mixed) |
| Full CTest | 16/16 passed (`jet4.write` added) |
| `Data.002` parity | 151 tables, 4,821,391 cells, 6,036 schema records, 0 differences |

---

### Phase 7 — Corruption tolerance, validation, and repair

**Goal:** P4: never crash, never silently lose data, always explain what was salvaged.

**Reference**

- Jackcess `UsageMap`, `DatabaseImpl`, `ErrorHandler`, `PageChannel`.
- libmdb `map.c`, `stats.c`, `dump.c`.
- Legacy `jet4_reader.cpp` `ReadStats`, `repair.cpp` rebuild/raw fallback.

**Work**

- [x] Add `Check::Strict` and a machine-readable `ValidationReport` (JSON):
      code, severity, table, column, page, row, detail.
- [x] Add checks for: header, page types, TDEF cycles, usage-map polarity, double-owned
      pages, leaked pages, foreign data pages, index count/order, LVAL ownership/cycles,
      row count vs actual, column count vs max, text/binary bounds.
- [x] Repair policy:
  - [x] Rebuild-by-table first (current).
  - [x] Raw-page salvage second.
  - [x] Quarantine unreadable rows/tables and report them; never abort the whole repair
        because one table is bad.
- [x] Preserve relationships/properties/ACLs where possible; document what cannot be
      preserved.
- [x] Add `jet4_map check` and `jet4_map repair` commands with `--json` and `--strict`.
- [x] Fuzz:
  - [x] libFuzzer/AFL harness over `Database::open`, `scan`, `Validator`.
  - [x] Mutation corpus from `Data.001`/`Data.002` header, TDEF, map, row, LVAL, index pages.
  - [x] ASAN/UBSAN builds in CI.
- [x] Differential test: for every corrupt fixture, compare “engine result” vs
      “Jackcess result”; differences must be documented, not accidental.

**Exit gate**

- 24-hour fuzz run: no crash, no hang, no unbounded allocation.
- Every corrupt fixture returns a defined `ErrorCode` and a report.
- Repair of a deliberately damaged `Data.002` copy preserves all readable rows and
      the original file is never modified.

**Proof**

`Check::Strict` runs every `Full` section, promotes advisory warnings
(row-count drift, leaked/unowned pages, index unique-count drift,
unreferenced LVAL pages, header page-count mismatch, used-page-marked-free,
unsupported sort order) to errors, and scans rows without stale-map salvage.
`ValidationReport::to_json()` emits level/ok/issues with severity, code,
table, column, page, row and detail (row/column populated for row decode
failures).  `jet4_map check` exits 0/1 by report-ok with `--level`,
`--strict`, `--json`; `jet4_map repair` reports recovered/quarantined
tables, dropped rows and raw-fallback use, then validates its output.
`Database::repair(..., RepairReport&)` exposes the same accounting to API
callers, refuses `dst == src`, and the raw fallback now rewrites whole TDEF
chains via `write_tdef` (it previously wrote only the first TDEF page,
corrupting multi-page definitions).

Fuzzing is a seeded standalone mutation harness (`jet4_test_fuzz`, in-memory
validator/scan/audit paths over write/lval/index fixtures, the blank
template and Data.001, seed-capped at 8 MiB) — chosen over libFuzzer because
Apple clang ships no libFuzzer runtime and the harness needs no filesystem
round-trips; raise `JET4_FUZZ_ITERS`/`JET4_FUZZ_ASAN_ITERS` for long runs.
The first ASan run found a real latent bug: a dangling temporary in
collation table parsing (`hex.substr(i,2).c_str()` dereferenced after the
temporary died) — fixed and now covered by every sanitizer run.
`.github/workflows/jet4.yml` runs the full suite, the schema proof on push,
and an ASan+UBSan fuzz smoke job.

Differential corrupt results (`jet4.corrupt`, 9 targeted variants of
Data.001): engine and Jackcess agree (both reject) on truncation, index
mask garbage, index cycle, and row-slot garbage.  Documented divergences,
all in the strict direction except one: zeroed signature, absurd TDEF
length, and invalid global-map type are rejected by the engine but pass
Jackcess `Check` (its structural check is shallower); a zeroed live data
page is salvaged by the engine (rows on other pages still read) where
Jackcess `Check` fails.  Header page-count corruption is a warning in
both.  No variant crashes or hangs either side within the test timeouts.

| Check | Result |
|---|---|
| Phase 7 suites (`jet4.corrupt` + `run_fuzz.sh`) | 9 corrupt variants: defined engine rc + parseable JSON on all; differential table recorded. Normal fuzz 800 iters + extended 4,000-iter run clean; ASan+UBSan fuzz 300 iters + unit smoke clean (1 real bug found & fixed) |
| Repair of damaged Data.002 (live page zeroed, 14 rows lost in `SaleTransportationDetail`) | source byte-identical after repair; repaired file passes engine `Full` + Jackcess `Check`/`IndexCheck`; all 77,182 readable rows preserved, per-table counts identical to the damaged-readable set |
| Strict on Data.002 | exit 1 with promoted errors (header count zero, used-page-marked-free, unowned pages) — Access-authored drift made visible, Full still passes |
| Full CTest | 17/17 passed (`jet4.corrupt` added) |

---

### Phase 8 — Import/export bridge and legacy replacement

**Goal:** P5: make the engine usable as the ERP’s reader/importer, not just the exporter.

**Reference**

- `src/engine/jet4_reader.{h,cpp}`, `jet4_writer.{h,cpp}`, `jet4_btree.cpp`,
  `jet4_usage_map.cpp`, `jet4_table.cpp`.
- `jet4/tools/jet4_map/main.cpp` for mapping/style conventions.
- `schema_mapping.json` for column transforms.

**Work**

- [x] Add `jet4_map dump` (Jet → TSV/JSON) and `jet4_map import` (Jet → SQLite)
      with the same transaction/validation discipline as `insert`.
- [x] Use named `RowView` + streaming cursor; do not materialise whole tables.
- [x] Preserve null vs empty and all types; document SQLite affinity mapping.
- [x] Add a compatibility mode that reproduces `jet4_reader` string output exactly
      (for A/B migration), then deprecate it.
- [x] Write an A/B harness: migrate `Data.002` with legacy reader and with the engine,
      compare table counts, row hashes, trial balance, and voucher balance.
- [x] Replace `src/engine/jet4_reader.cpp` usage only after the A/B harness is green;
      keep it as a fallback for one release.
- [x] Add a `jet4_map verify --reference` mode that compares canonical values, not raw
      bytes, and distinguishes data drift from engine bugs.
- [x] Document the supported/unsupported matrix for the ERP: tables, types, DDL,
      encryption, relationships.

**Exit gate**

- A/B migration of `Data.002` is identical on all compared tables (counts, values,
  balances), with zero engine-caused differences.
- Fresh export + insert still pass Jackcess `Check`/`IndexCheck`.
- The legacy reader can be removed (or demoted) without changing ERP results.

**Proof**

`jet4_map dump` now streams via `TableCursor`+`RowView` (byte-identical
canonical TSV, verified by the parity gate) with two extra modes:
`--json` (NDJSON typed values; non-finite doubles as strings, blobs as
`{"$blob_hex":...}`) and `--compat-legacy` (libmdb `mdb_col_to_string`
formatting plus the legacy reader's boolean/date/OLE rules and 16383-byte
bind truncation).  `jet4_map import` validates the source at `Check::Full`
first, then streams into one SQLite transaction (`--replace` drops target
tables first); affinity: ints→INTEGER, float/double→REAL,
money/numeric→exact decimal TEXT, dates/guid→canonical TEXT,
binary/ole→BLOB, text/memo→TEXT with NULL vs empty preserved.

A/B harness (`jet4.ab`, links the production legacy reader against libmdb
from source): multiset-identical cell lines on all 143 non-ghost tables
(4,872,417 legacy lines), identical per-table row counts, and imported
SQLite balances matching canonical-dump balances (820 accounts, worst
per-account diff 9e-6 from float summation order; total Dr = Cr =
23,173,587,848.53).  The only divergences are 8 TDEF-empty `Temp*` tables
where the legacy brute-force salvage resurrects rows from detached pages
(3,971 ghost rows) that Access/Jackcess/the engine correctly report as
empty — a legacy defect, documented in the harness output as `GHOST`
lines, with zero engine-caused differences.  Building the dumper also
surfaced why: `mdb_read_catalog` frees/rebuilds the catalog array on every
call, so catalog pointers cannot be held across `readTable` calls (the
dumper snapshots names; production ERP calls follow the safe pattern).
The legacy reader is demoted (header deprecation note, retained as
fallback for one release; ERP callsites unchanged this phase).

| Check | Result |
|---|---|
| Phase 8 suite (`jet4.ab`) | legacy ≡ engine-compat multiset-identical on 143 tables; 8 documented ghost tables; import counts match canonical dump (151 tables); Dr/Cr balances match (worst 9e-6) |
| Fresh export+insert (`jet4.parity`/`jet4.schema`/`run_ddl`) | unchanged, Jackcess `Check`/`IndexCheck` clean |
| Full CTest | 18/18 passed (`jet4.ab` added) |

---

### Phase 9 — Performance, memory, and API hardening

**Goal:** P5: predictable behaviour on small and large files.

**Work**

- [x] Paged I/O: `pread`-based page source, optional LRU cache, no whole-file copy
      for read-only opens.
- [x] Streaming `TableCursor` with column projection (decode only requested columns).
- [x] Avoid per-row `std::map`; keep positional `vector<Value>` + one column index map.
- [x] Reduce copies: `std::string_view` for text where lifetime permits, small-buffer
      optimisation for short text.
- [x] Measure:
  - [x] Open time, scan time, memory for `Data.002` (37 MB).
  - [x] 1 GB synthetic file / 10M rows: bounded memory, no O(n²).
  - [x] Index seek vs full scan on large tables.
- [x] API hardening:
  - [x] All fallible calls return `Result`/`Status`.
  - [x] No exceptions across the ABI.
  - [x] Stable C ABI remains for `jet4_writer` compatibility.
  - [x] Document thread-safety: one writer, independent readers, no shared mutable cache.

**Exit gate**

- `Data.002` full scan within the agreed budget; memory bounded by cache + one row batch.
- 1 GB file test opens/scans without loading the file into RAM.
- API review checklist complete; no silent `void` failure paths.

**Proof**

Benchmarks first (`jet4_bench`, gated by `jet4.perf`), then the fixes they
exposed.  Baseline → after (Data.002, this machine): whole-file scan
243 ms / 159 MB RSS, paged scan 238 ms / 7.9 MB RSS (already bounded;
the `pread` rewrite keeps that and removes shared-position seeks);
1000 `find_first` probes on the 47,401-entry Transactions index
11,615 ms → **56 ms** (tree descent instead of collecting the whole
index per call; `IndexCursor` snapshot walks remain for iteration);
50,000-row bulk insert with two indexes + packed memos **>300 s
(timeout) → 12.9 s**, 10,000 updates **effectively unbounded → 6.7 s** —
the causes were quadratic packing-candidate set construction per row
(now Jackcess-style single last-free-page candidate via descending
bitmap scan), full-leaf parses for tail maxima on every descent level
(now last-entry-only), unconditional ancestor re-encoding on every
insert (now tail/unchanged-separator skipping), and index deletion via
full rebuild per row (now real leaf removal with collapse/relink and
rebuild fallback).  Column projection (`ScanOptions::projection`) is
used by index audit and delete-rebuilds so unrelated memo payloads are
never decoded there.  Remaining known costs, documented not hidden:
`Page` is returned by value from `read_page` (4 KiB copy per access,
inherent to the current API shape), index insert re-encodes the target
leaf per row, and commit validation rescans memo tables — all linear.

API hardening: priority entry points (`Database::open/create/begin`,
`Table` mutators, `parse_tdef`, validators, audits, compact/repair
cores) now convert `std::exception` (in practice `bad_alloc` on huge
crafted inputs) to `Status(InternalError)` at the boundary; remaining
`(void)` discards are enumerated best-effort cleanups (failure-path
rollback, temp-file removal, owned-map marking backstopped by
commit-time validation).  Thread-safety is documented in the README:
one writer; independent `Database` instances are independent readers;
shared handles are not internally synchronized.

| Check | Result |
|---|---|
| Phase 9 suite (`jet4.perf`) | Data.002 paged scan RSS 7.8 MB (< 512 MB budget), 1,000 seeks 56 ms (< 5,000 ms budget), 50k insert + 10k update cycle completes (~20 s) |
| Baseline vs after | probes 11,615 ms → 56 ms; bulk insert >300 s (timeout) → 12.9 s; updates unbounded → 6.7 s/10k |
| Full CTest | 19/19 passed (`jet4.perf` added); Data.002 parity unchanged |

---

### Phase 10 — CI, differential testing, and release gate

**Goal:** make “full parity” a continuously enforced property.

**Work**

- [x] CI matrix: macOS, Linux, Windows; Debug + Release; ASAN/UBSAN.
- [x] CTest: unit + integration + parity + corrupt corpus + crash injection.
- [x] Nightly fuzz with corpus retention.
- [x] Jackcess oracle job: Java 17 + Jackcess 3.0.1 jar, run `Check`, `IndexCheck`,
      `Dump2`, and the canonical dump diff.
- [x] Release checklist:
  - [x] `Data.001` export/insert/verify.
  - [x] `Data.002` export/insert/verify.
  - [x] A/B migration parity.
  - [x] No new validator warnings.
  - [x] Documented known limitations.
- [x] Version the parity level in `README` (e.g. “P1 read, P2 schema, P3 write”).

**Exit gate**

- All jobs green on the release commit.
- Parity report committed as an artefact.
- Known-limitations section is current.

**Proof**

`.github/workflows/jet4.yml` runs a 3-OS × Debug/Release matrix (Windows
engine-only via `JET4_BUILD_MAP=OFF` until a SQLite dev package is wired
there; its LockFileEx path is in place), a push-only Data.002 schema job,
an ASan+UBSan job, a nightly long fuzz campaign with corpus-seed artifact
retention (30 days), and a `release` job (manual/`jet4-v*` tags) executing
`tests/run_release.sh`: Release build → full CTest → explicit Data.002
parity → legacy A/B → validator-warning baseline comparison → fuzz smoke,
writing `jet4/build/release-report.txt` (uploaded as a 90-day artifact).

The release-gate fuzz step immediately earned its keep: seed 12345 at
2,000 iterations segfaulted in the normal build and pinpointed three
real out-of-bounds reads on corrupt slot offsets (13-bit masks reaching
8191 on a 4096-byte page) — in `RowCodec::decode`'s overflow walk,
`usage_map`'s `row_body`, and validator loops over corrupt `num_rows`
(`slot_raw` is now bounds-safe and the loops are capacity-bounded).
All three are fixed, regression-covered by the same deterministic seed
under ASan+UBSan, and the allocator's global-map sites were hardened
the same way.  Parity level is now stated in the README: **P5** (with
documented exceptions: COMPLEX_TYPE values, encrypted-file reading,
ValidationRule evaluation, FK enforcement).

| Check | Result |
|---|---|
| Release gate (`run_release.sh`, Release build) | PASS — full CTest 19/19, explicit Data.002 parity, legacy A/B, warning baseline unchanged (4 known codes), fuzz smoke normal+ASan |
| Fuzz-found OOB fixes | decode overflow bounds, usage-map row bounds, slot_raw guard + validator loop bounds; seed 12345/2000 clean under ASan+UBSan |
| CI matrix | ubuntu/macos/windows × Debug/Release + ASan/UBSan + nightly fuzz (100k/30k iters) + release job defined in `jet4.yml` (Windows run pending first CI execution) |

---

## 6. Risk register

| Risk | Impact | Mitigation |
|---|---|---|
| Silent row loss on stale maps | Wrong import totals | Phase 1 salvage + `ScanReport` |
| Whole-file load | OOM on large MDB | Phase 9 paged I/O |
| Type shortcuts (money/numeric) | Financial drift | Phase 2 typed values + Jackcess fixtures |
| Compact drops non-table objects | Lost queries/relationships | Phase 3 preservation tests |
| Index key drift | Wrong lookups / duplicates | Phase 4 adversarial index corpus |
| LVAL over-reclaim | Corrupt shared values | Keep shared-page policy; LVAL audit |
| Repair destroys source | Data loss | Always copy first; never write `--src` |
| Legacy reader divergence | ERP result changes | Phase 8 A/B harness before replacement |
| Overfitting to `Data.002` | Hidden bugs in other files | Synthetic corpus + fuzz + Jackcess diff |
| Scope creep into forms/VBA | Endless project | Explicit non-goals in §7 |

---

## 7. Explicit non-goals (unless promoted by an ADR)

- Forms, reports, macros, modules, VBA, and saved query execution.
- Full Access expression engine / SQL engine.
- Multi-user Jet locking semantics beyond safe single-writer + read-only readers.
- Encryption *writing* (detect and reject first; optional RC4 later).
- Replication, workgroup security, and Access 2007+ ACE formats.
- Bit-for-bit file reproduction; semantic equivalence is the goal.
- MDB password cracking.

Anything moved out of this list needs an ADR in `engine-plan/20-open-questions-adr.md`.

---

## 8. File ownership map

| Area | Primary files |
|---|---|
| Row decode / types | `jet4/src/row.cpp`, `jet4/src/row_encode.cpp`, `jet4/include/jet4/types.h` |
| Table scan/write | `jet4/src/table.cpp`, `jet4/include/jet4/table.h` |
| TDEF / schema | `jet4/src/tdef.cpp`, `jet4/include/jet4/tdef.h` |
| Indexes | `jet4/src/index.cpp`, `jet4/src/index_key.cpp`, `jet4/src/index_maintain.cpp` |
| Usage maps / allocation | `jet4/src/usage_map.cpp`, `jet4/src/allocator.cpp` |
| Database lifecycle | `jet4/src/database.cpp`, `jet4/src/header.cpp`, `jet4/src/file.cpp` |
| Compact / repair | `jet4/src/compact.cpp`, `jet4/src/repair.cpp` |
| Validation | `jet4/src/validator.cpp`, `jet4/include/jet4/validator.h` |
| Collation | `jet4/src/collation_data.cpp`, `jet4/src/index_key.cpp` |
| CLI / bridge | `jet4/tools/jet4_map/main.cpp`, `jet4/src/cli.cpp` |
| Legacy compatibility | `src/engine/jet4_reader.cpp`, `src/engine/jet4_writer.cpp`, `src/engine/jet4_btree.cpp`, `src/engine/jet4_usage_map.cpp` |
| Tests | `jet4/tests/*.cpp` + new `jet4/tests/parity/*` |
| Oracle tools | `/tmp/scratchpad/jv/*` (promote into the repo before CI) |

---

## 9. Appendices

### Appendix A — Jackcess reading list (normative)

| Topic | File |
|---|---|
| Row states, scan, overflow | `impl/TableImpl.java`, `impl/TableScanCursor.java` |
| Page I/O, transactions | `impl/PageChannel.java`, `impl/TempPageHolder.java` |
| Usage maps | `impl/UsageMap.java` |
| Column decode/encode | `impl/ColumnImpl.java`, `impl/TextColumnImpl.java` |
| Memo/OLE | `impl/LongValueColumnImpl.java`, `impl/MemoColumnImpl.java` |
| Numeric | `impl/NumericColumnImpl.java` |
| Index read | `impl/IndexData.java`, `impl/IndexImpl.java`, `impl/IndexPageCache.java`, `impl/IndexCursorImpl.java` |
| Index write | `impl/TableMutator.java`, `impl/TableUpdater.java` |
| DDL / schema | `impl/TableDefinitionImpl.java`, `impl/TableCreator.java`, `ColumnBuilder.java` |
| Relationships/properties | `impl/RelationshipImpl.java`, `PropertyMap.java`, `impl/PropertyMaps.java` |
| Database/catalog | `impl/DatabaseImpl.java`, `Database.java` |
| Data types/constants | `DataType.java`, `impl/PageTypes.java` |
| Collation | `impl/GeneralIndexCodes.java`, `impl/GeneralLegacyIndexCodes.java`, `impl/General97IndexCodes.java` |
| Error handling | `util/ErrorHandler.java`, `util/DebugErrorHandler.java` |

### Appendix B — libmdb reading list (cross-check only)

| Topic | File | Use |
|---|---|---|
| Row flags / cracking | `data.c` | Confirm the inverted 0x4000/0x8000 bug; do not copy |
| TDEF / columns | `table.c` | Cross-check our TDEF parser |
| Index decode | `index.c` | Cross-check key decoding |
| Usage maps | `map.c` | Cross-check polarity and references |
| Money scale | `money.c` | Confirm scale-4 currency |
| Text code pages | `iconv.c` | Legacy Jet3 cross-check |
| Page I/O / cache | `backend.c`, `file.c` | Compare paged-read design |
| Catalog | `catalog.c` | Cross-check table discovery |
| Properties | `props.c` | Cross-check property streams |
| Stats | `stats.c` | Compare diagnostic counters |
| Write path | `write.c` | Historical only; ours supersedes |
| Encryption | `rc4.c` | Future detection/decryption reference |

### Appendix C — Legacy bridge reading list

| Topic | File | Use |
|---|---|---|
| Live/deleted scan, stats, salvage | `src/engine/jet4_reader.cpp` | Behaviour to port into Phase 1 |
| Row packing / index insert | `src/engine/jet4_writer.cpp`, `jet4_btree.cpp` | Compatibility surface |
| Usage-map helpers | `src/engine/jet4_usage_map.cpp` | Compare with `jet4/src/usage_map.cpp` |
| Snapshot/table helpers | `src/engine/jet4_table.cpp` | Compare page ownership |
| Type packing | `src/engine/jet4_codes.cpp`, `jet4_types.h` | Compare wire formats |

### Appendix D — Acceptance commands

```sh
# Engine unit/integration
cd jet4 && cmake --build build -j 8 && ctest --test-dir build --output-on-failure

# Mapping CLI
./build/jet4_map export  --mapping ../schema_mapping.json --sqlite /tmp/scratchpad/erp_q.db \
    --template ../Bahi-Khata-Data/Data.001 --out /tmp/scratchpad/export.002
./build/jet4_map insert  --mapping ../schema_mapping.json --sqlite /tmp/scratchpad/erp_q.db \
    --target ../Bahi-Khata-Data/Data.002 --out /tmp/scratchpad/insert.002
./build/jet4_map verify  --mapping ../schema_mapping.json --sqlite /tmp/scratchpad/erp_q.db \
    --out /tmp/scratchpad/insert.002
./build/jet4_map insert  ... --dry-run      # hash must be unchanged

# Jackcess oracle
export PATH=/opt/homebrew/opt/openjdk@17/bin:$PATH
java -Xmx2g -cp "<jackcess-classpath>" Check       /tmp/scratchpad/insert.002
java -Xmx2g -cp "<jackcess-classpath>" IndexCheck  /tmp/scratchpad/insert.002
java -Xmx2g -cp "<jackcess-classpath>" SumTx       /tmp/scratchpad/insert.002
java -Xmx2g -cp "<jackcess-classpath>" VoucherBalance /tmp/scratchpad/insert.002

# Parity
jet4/tests/run_parity.sh --oracle jackcess --corpus jet4/tests/fixtures
```

### Appendix E — Open decisions (ADRs to write)

1. Do we support `COMPLEX_TYPE` / attachments, or reject them permanently?
2. Do we support writing encrypted databases, or detection only?
3. Do queries/forms/reports need preservation on compact, or only pass-through?
4. Is the public API positional (`Row.values`) or named (`RowView`), or both?
5. Do we keep the legacy string-compatibility layer indefinitely?
6. What is the maximum supported file size and memory budget?
7. Is Windows a first-class CI target for this engine?

---

**Next action:** start Phase 0. Do not begin Phase 1 API changes until the parity
harness can compare Jackcess and the engine on the synthetic corpus.

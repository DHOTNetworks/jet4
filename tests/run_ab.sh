#!/usr/bin/env bash
# Phase 8 A/B gate: the production legacy reader (libmdb-based
# Jet4Reader, linked from src/engine) vs the standalone engine with
# --compat-legacy formatting, on Data.002:
#   1. per-table row counts identical (in the sorted diff),
#   2. sorted cell lines identical (multiset equality of every value),
#   3. engine Jet->SQLite import: per-table counts match the canonical
#      dump, and Transactions Dr/Cr account balances computed from the
#      SQLite import match balances computed from the canonical dump
#      (and overall Dr == Cr).
#
# Exit codes: 0 success, 77 Data.002 or a UTF-8 locale unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
map_bin="$build_dir/jet4_map"
out="$build_dir/parity/ab"
data002="$repo_root/Bahi-Khata-Data/Data.002"

if [[ ! -x "$map_bin" ]]; then
    echo "run_ab: missing $map_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi
if [[ ! -f "$data002" ]]; then
    echo "SKIP: Data.002 not present" >&2
    exit 77
fi

# A UTF-8 locale for the legacy wcstombs-based text conversion; the
# engine compat formatter emits UTF-8, so both sides must agree on it.
locale_name=""
all_locales=$(locale -a 2>/dev/null || true)
if [[ "$all_locales" == *"en_US.UTF-8"* || "$all_locales" == *"en_US.utf8"* ]]; then
    locale_name="en_US.UTF-8"
elif [[ "$all_locales" == *"C.UTF-8"* || "$all_locales" == *"C.utf8"* ]]; then
    locale_name="C.UTF-8"
else
    echo "SKIP: no UTF-8 locale available for legacy text conversion comparison" >&2
    exit 77
fi
echo "run_ab: locale=$locale_name"

rm -rf "$out"
mkdir -p "$out/obj"

echo "run_ab: building libmdb + legacy reader dumper"
for src in "$repo_root"/third_party/libmdb/*.c; do
    obj="$out/obj/$(basename "${src%.c}").o"
    cc -O1 -I"$repo_root/third_party/libmdb" -c "$src" -o "$obj"
done
ar rcs "$out/libmdb.a" "$out"/obj/*.o
c++ -std=c++17 -O1 \
    -I"$repo_root/third_party/libmdb" -I"$repo_root/src/engine" \
    "$repo_root/jet4/tests/test_legacy_dump.cpp" \
    "$repo_root/src/engine/jet4_reader.cpp" \
    "$repo_root/src/engine/jet4_usage_map.cpp" \
    "$out/libmdb.a" -o "$out/test_legacy_dump"

echo "run_ab: legacy dump"
LC_ALL="$locale_name" LANG="$locale_name" "$out/test_legacy_dump" "$data002" "$out/legacy.tsv" 2> "$out/legacy.stats.txt"
tail -3 "$out/legacy.stats.txt" >&2 || true

echo "run_ab: engine compat-legacy dump"
LC_ALL="$locale_name" LANG="$locale_name" "$map_bin" dump --file "$data002" --compat-legacy --out "$out/engine-compat.tsv"

echo "run_ab: sorted multiset comparison (legacy vs engine compat)"
LC_ALL=C sort "$out/legacy.tsv" > "$out/legacy.sorted"
LC_ALL=C sort "$out/engine-compat.tsv" > "$out/engine-compat.sorted"
python3 - "$out/legacy.sorted" "$out/engine-compat.sorted" <<'PYEOF'
import sys
from collections import Counter, defaultdict

def by_table(path):
    tables = defaultdict(Counter)
    counts = {}
    for line in open(path, encoding="utf-8", errors="surrogateescape"):
        line = line.rstrip("\n")
        table = line.split("\t", 1)[0]
        tables[table][line] += 1
        parts = line.split("\t")
        if len(parts) >= 4 and parts[1] == "__rows__":
            counts[table] = int(parts[3])
    return tables, counts

legacy, legacy_counts = by_table(sys.argv[1])
engine, engine_counts = by_table(sys.argv[2])
assert set(legacy) == set(engine), sorted(set(legacy) ^ set(engine))[:5]
ghosts = []
for table in sorted(legacy):
    if legacy[table] == engine[table]:
        continue
    # Documented legacy defect class: tables whose TDEF row_count is 0
    # (cleared/dropped content left on detached pages).  The legacy
    # brute-force salvage resurrects those ghost rows; the engine (like
    # Jackcess) correctly reports the table empty.  Anything else is a
    # real divergence and fails below.
    if engine_counts.get(table) == 0 and legacy_counts.get(table, 0) > 0:
        ghosts.append((table, legacy_counts[table]))
        continue
    la = (legacy[table] - engine[table]).elements()
    ea = (engine[table] - legacy[table]).elements()
    print(f"DIVERGENCE table={table}")
    for line in list(la)[:5]:
        print(f"  legacy-only: {line[:200]!r}")
    for line in list(ea)[:5]:
        print(f"  engine-only: {line[:200]!r}")
    sys.exit(1)
for table, n in ghosts:
    print(f"GHOST {table} legacy_rows={n} engine_rows=0 (TDEF-empty detached pages)")
total = sum(engine_counts.values())
print(f"legacy == engine-compat on all non-ghost tables ({len(engine)} tables, {total} engine rows); {len(ghosts)} ghost tables")
PYEOF
legacy_lines=$(wc -l < "$out/legacy.sorted" | tr -d ' ')
echo "run_ab: legacy lines=$legacy_lines (incl. ghost rows)"

echo "run_ab: canonical dump + Jet->SQLite import"
"$map_bin" dump --file "$data002" --out "$out/canonical.tsv"
rm -f "$out/engine.db"
"$map_bin" import --file "$data002" --sqlite "$out/engine.db" > "$out/import.txt"
tail -1 "$out/import.txt"

python3 - "$out/canonical.tsv" "$out/engine.db" <<'PY'
import sqlite3, struct, sys
canonical_path, db_path = sys.argv[1], sys.argv[2]

counts = {}
balances = {}  # account -> [dr, cr]
def parse_amount(raw):
    raw = raw.strip()
    if raw == r"\N":
        return 0.0
    if raw.startswith("0x"):
        return struct.unpack(">d", struct.pack(">Q", int(raw, 16)))[0]
    return float(raw)

for line in open(canonical_path, encoding="utf-8", errors="surrogateescape"):
    parts = line.rstrip("\n").split("\t")
    if len(parts) < 4:
        continue
    table, col, typ, val = parts[0], parts[1], parts[2], parts[3]
    if col == "__rows__":
        counts[table] = int(val)
    elif table == "Transactions" and col in ("AccountCode", "DrCr", "Amount"):
        balances.setdefault("_pending", {})[col] = val
        p = balances["_pending"]
        if len(p) == 3:
            acct = int(p["AccountCode"]) if p["AccountCode"] != r"\N" else 0
            amt = parse_amount(p["Amount"])
            dr = p["DrCr"]
            balances.setdefault(acct, [0.0, 0.0])
            # columns arrive in row order (AccountCode before DrCr before
            # Amount in the TDEF), so a full triple means one row is done;
            # rows are emitted column-by-column per row.
            if dr == "Dr":
                balances[acct][0] += amt
            elif dr == "Cr":
                balances[acct][1] += amt
            balances["_pending"] = {}
balances.pop("_pending", None)

con = sqlite3.connect(db_path)
tables = [r[0] for r in con.execute(
    "SELECT name FROM sqlite_master WHERE type='table' ORDER BY name")]
assert sorted(counts) == sorted(tables), (sorted(set(counts) ^ set(tables))[:5])
for t in tables:
    n = con.execute(f'SELECT COUNT(*) FROM "{t}"').fetchone()[0]
    assert n == counts[t], (t, n, counts[t])
print(f"import counts match canonical dump for {len(tables)} tables")

sql_bal = {}
for acct, dr, cr in con.execute(
        "SELECT AccountCode, "
        "SUM(CASE WHEN DrCr='Dr' THEN Amount ELSE 0 END), "
        "SUM(CASE WHEN DrCr='Cr' THEN Amount ELSE 0 END) "
        "FROM Transactions GROUP BY AccountCode"):
    sql_bal[acct or 0] = (dr or 0.0, cr or 0.0)
assert set(sql_bal) == set(balances), (sorted(set(sql_bal) ^ set(balances))[:5])
worst = 0.0
for acct, (dr, cr) in balances.items():
    sdr, scr = sql_bal[acct]
    worst = max(worst, abs(dr - sdr), abs(cr - scr))
assert worst < 0.01, worst
total_dr = sum(dr for dr, _ in balances.values())
total_cr = sum(cr for _, cr in balances.values())
print(f"balances: accounts={len(balances)} worst_diff={worst:.6f} "
      f"total_dr={total_dr:.2f} total_cr={total_cr:.2f}")
assert abs(total_dr - total_cr) < 0.01, (total_dr, total_cr)
con.close()
PY
echo "run_ab: OK"

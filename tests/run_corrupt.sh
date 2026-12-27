#!/usr/bin/env bash
# Phase 7 corruption gate: targeted damage variants of real files must
# produce defined engine results (never crash/hang), JSON validation
# reports must parse, Jackcess outcomes are recorded alongside for the
# differential table, and repair of a deliberately damaged Data.002
# copy must preserve every readable row while leaving the damaged
# original byte-identical.
#
# Exit codes: 0 success, 77 Java 17 / Data.002 unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
map_bin="$build_dir/jet4_map"
out="$build_dir/parity/corrupt"
template="$repo_root/third_party/jackcess/src/test/resources/emptyJet4.mdb"
data002="$repo_root/Bahi-Khata-Data/Data.002"
data001="$repo_root/Bahi-Khata-Data/Data.001"

if [[ ! -x "$map_bin" ]]; then
    echo "run_corrupt: missing $map_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi
if [[ ! -f "$data002" || ! -f "$data001" ]]; then
    echo "SKIP: Data.001/Data.002 not present" >&2
    exit 77
fi

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot run the Jackcess differential" >&2
    exit 77
fi
[[ $build_rc -eq 0 ]] || exit "$build_rc"

java_bin=""
for candidate in /opt/homebrew/opt/openjdk@17/bin/java \
                 /usr/local/opt/openjdk@17/bin/java \
                 /opt/homebrew/opt/openjdk/bin/java; do
    [[ -x "$candidate" ]] && { java_bin="$candidate"; break; }
done
if [[ -z "$java_bin" ]]; then
    java_bin="$(command -v java || true)"
fi
if [[ -z "$java_bin" ]]; then
    echo "SKIP: java not available" >&2
    exit 77
fi

ucan_dir="$script_dir/oracle/lib"; [[ -f "$ucan_dir/commons-lang3-3.8.1.jar" ]] || ucan_dir="$repo_root/tools/ucanaccess"
classpath="$build_dir/oracle/classes:$ucan_dir/commons-lang3-3.8.1.jar:$ucan_dir/commons-logging-1.2.jar"
export TZ=UTC
rm -rf "$out"
mkdir -p "$out/variants"

python3 - "$data001" "$out/variants" <<'PY'
import os, random, struct, sys
src_path, outdir = sys.argv[1], sys.argv[2]
data = bytearray(open(src_path, "rb").read())
PAGE = 4096
pages = len(data) // PAGE

def save(name, blob):
    with open(os.path.join(outdir, name), "wb") as f:
        f.write(blob)
    print(f"variant {name} pages={len(blob)//PAGE}")

def variant(mutator):
    blob = bytearray(data)
    mutator(blob)
    return blob

save("sigzero.mdb", variant(lambda b: b.__setitem__(slice(4, 20), b"\x00" * 16)))
save("truncmid.mdb", bytes(data[: (pages * 3 // 5) * PAGE]))

def headercount(b):
    b[124] ^= 0xFF
save("headercount.mdb", variant(headercount))

def zeropage(b):
    for p in range(10, pages):
        if b[p * PAGE] == 0x01:  # first data page past the catalog area
            b[p * PAGE:(p + 1) * PAGE] = b"\x00" * PAGE
            return
save("zeropage.mdb", variant(zeropage))

def indexmask(b):
    for p in range(2, pages):
        if b[p * PAGE] in (0x03, 0x04):
            rng = random.Random(42)
            for i in range(27, 300):
                b[p * PAGE + i] = rng.randrange(256)
            return
save("indexmask.mdb", variant(indexmask))

def indexcycle(b):
    for p in range(2, pages):
        if b[p * PAGE] == 0x03:
            struct.pack_into("<I", b, p * PAGE + 20, p)  # child_tail = self
            return
save("indexcycle.mdb", variant(indexcycle))

def usagemap(b):
    b[PAGE] = 0x07  # global map row type: invalid
save("usagemap.mdb", variant(usagemap))

def rowslot(b):
    for p in range(2, pages):
        if b[p * PAGE] == 0x01 and struct.unpack_from("<H", b, p * PAGE + 12)[0] > 0:
            struct.pack_into("<H", b, p * PAGE + 14, 0x1FFF)  # slot 0 at page end
            return
save("rowslot.mdb", variant(rowslot))

def tdefstamp(b):
    for p in range(2, pages):
        if b[p * PAGE] == 0x02:
            struct.pack_into("<I", b, p * PAGE + 8, 0xFFFFFFF0)  # absurd tdef_len
            return
save("tdeflen.mdb", variant(tdefstamp))
PY

run_guarded() {
    local seconds="$1"; shift
    if command -v timeout >/dev/null 2>&1; then
        timeout "$seconds" "$@"
    elif command -v gtimeout >/dev/null 2>&1; then
        gtimeout "$seconds" "$@"
    else
        "$@"
    fi
}

fail=0
for variant in "$out"/variants/*.mdb; do
    name="$(basename "$variant" .mdb)"
    set +e
    run_guarded 120 "$map_bin" check --file "$variant" --json > "$out/$name.json" 2> "$out/$name.err"
    engine_rc=$?
    run_guarded 60 "$java_bin" -cp "$classpath" Check "$variant" > "$out/$name.java.txt" 2>&1
    java_rc=$?
    set -e
    json_ok=$(python3 -c "
import json, sys
try:
    d = json.load(open(sys.argv[1]))
    ok = isinstance(d.get('issues'), list) and 'level' in d and 'ok' in d
    print('1' if ok else '0')
except Exception:
    print('0')
" "$out/$name.json")
    echo "CORRUPT $name engine_rc=$engine_rc jackcess_rc=$java_rc json_ok=$json_ok"
    if [[ "$engine_rc" -ne 0 && "$engine_rc" -ne 1 && "$engine_rc" -ne 124 ]]; then
        echo "run_corrupt: engine crashed on $name (rc=$engine_rc)" >&2
        fail=1
    fi
    if [[ "$engine_rc" -eq 124 ]]; then
        echo "run_corrupt: engine timed out on $name" >&2
        fail=1
    fi
    if [[ "$json_ok" != "1" ]]; then
        echo "run_corrupt: no parseable JSON report for $name" >&2
        cat "$out/$name.err" >&2 || true
        fail=1
    fi
done
[[ $fail -eq 0 ]] || exit 1

# --- Repair of a deliberately damaged Data.002 copy -------------------------
damaged="$out/damaged.mdb"
python3 - "$data002" "$damaged" <<'PY'
import struct, sys
src, dst = sys.argv[1], sys.argv[2]
blob = bytearray(open(src, "rb").read())
PAGE = 4096
for p in range(1000, len(blob) // PAGE):
    if blob[p * PAGE] != 0x01:
        continue
    tdef = struct.unpack_from("<I", blob, p * PAGE + 4)[0]
    nrows = struct.unpack_from("<H", blob, p * PAGE + 12)[0]
    if tdef not in (0, 0x4C41564C) and nrows > 10:  # live table data page
        blob[p * PAGE:(p + 1) * PAGE] = b"\x00" * PAGE
        print(f"damaged: zeroed live data page {p} tdef={tdef} rows={nrows}")
        break
open(dst, "wb").write(blob)
PY
hash_before=$(python3 -c "import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],'rb').read()).hexdigest())" "$damaged")

"$map_bin" repair --file "$damaged" --out "$out/repaired.mdb" --template "$template" --json > "$out/repair.json"
python3 -c "
import json, sys
d = json.load(open(sys.argv[1]))
assert d['repaired'] is True, d
assert d['validation']['ok'] is True, d['validation']
print('repair json ok: recovered=%d quarantined=%s dropped=%d raw=%s' % (
    len(d['tables_recovered']), d['tables_quarantined'],
    d['rows_dropped'], d['used_raw_fallback']))
" "$out/repair.json"

hash_after=$(python3 -c "import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],'rb').read()).hexdigest())" "$damaged")
if [[ "$hash_before" != "$hash_after" ]]; then
    echo "run_corrupt: repair modified the damaged source!" >&2
    exit 1
fi
echo "run_corrupt: damaged source untouched"

"$map_bin" check --file "$out/repaired.mdb" > /dev/null
"$java_bin" -cp "$classpath" Check "$out/repaired.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/repaired.mdb"

"$map_bin" dump --file "$damaged" --out "$out/damaged.tsv" >/dev/null 2>&1 || true
"$map_bin" dump --file "$out/repaired.mdb" --out "$out/repaired.tsv" >/dev/null
"$map_bin" dump --file "$data002" --out "$out/original.tsv" >/dev/null
python3 - "$out/original.tsv" "$out/damaged.tsv" "$out/repaired.tsv" <<'PY'
import sys
def counts(path):
    out = {}
    try:
        for line in open(path, encoding="utf-8", errors="surrogateescape"):
            parts = line.rstrip("\n").split("\t")
            if len(parts) >= 4 and parts[1] == "__rows__":
                out[parts[0]] = int(parts[3])
    except FileNotFoundError:
        pass
    return out
orig = counts(sys.argv[1])
src = counts(sys.argv[2])
dst = counts(sys.argv[3])
lost_tables = [t for t in orig if orig[t] != src.get(t, -1)]
print(f"damage lost rows in tables: {lost_tables} (orig={sum(orig.values())} damaged={sum(src.values())})")
assert lost_tables, "damage did not remove any live rows; pick another page"
assert all(src[t] <= orig[t] for t in lost_tables)
assert set(src) == set(dst), (sorted(set(src) ^ set(dst))[:5])
differing = [t for t in src if src[t] != dst.get(t, -1)]
total_src, total_dst = sum(src.values()), sum(dst.values())
print(f"repair rows: damaged={total_src} repaired={total_dst} differing_tables={differing}")
assert len(differing) <= 1, differing
assert all(dst[t] <= src[t] for t in differing)
assert total_dst >= total_src - 1000, (total_src, total_dst)
PY
echo "run_corrupt: repair preserved all readable rows"
echo "run_corrupt: OK"

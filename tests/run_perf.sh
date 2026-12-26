#!/usr/bin/env bash
# Phase 9 performance gate: Data.002 scan (whole-file vs paged), index seek
# vs scan on the largest index, and a 50k-row bulk write/update cycle.
# Asserts bounded paged RSS and seek-probe latency ceilings (generous,
# for shared CI machines); prints the numbers for the record.
#
# Exit codes: 0 success, 77 Data.002/template unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
bench="$build_dir/jet4_bench"
out="$build_dir/parity/perf"
template="$repo_root/third_party/jackcess/src/test/resources/emptyJet4.mdb"
data002="$repo_root/Bahi-Khata-Data/Data.002"

if [[ ! -x "$bench" ]]; then
    echo "run_perf: missing $bench (build with cmake --build $build_dir -j)" >&2
    exit 1
fi
if [[ ! -f "$data002" || ! -f "$template" ]]; then
    echo "SKIP: Data.002 or template not present" >&2
    exit 77
fi

mkdir -p "$out"
"$bench" scan "$data002" whole | tee "$out/scan-whole.txt"
paged_line=$("$bench" scan "$data002" paged | tee "$out/scan-paged.txt")
"$bench" seek "$data002" | tee "$out/seek.txt"
"$bench" write "$template" "$out/write.mdb" | tee "$out/write.txt"

python3 - "$paged_line" "$out/seek.txt" <<'PY'
import re, sys

def field(line, key):
    m = re.search(rf"{key}=([0-9.]+)", line)
    return float(m.group(1)) if m else None

paged = sys.argv[1]
seek = open(sys.argv[2]).read()
rss = field(paged, "peak_rss_mb")
probe_ms = field(seek, "probe_ms")
print(f"perf assertions: paged_rss_mb={rss} probe_ms={probe_ms}")
assert rss is not None and rss < 512, f"paged RSS {rss}MB exceeds 512MB budget"
assert probe_ms is not None and probe_ms < 5000, f"1000 seeks took {probe_ms}ms (budget 5000ms)"
PY
echo "run_perf: OK"

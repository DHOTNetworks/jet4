#!/usr/bin/env bash
# Phase 10 release gate: Release build + full CTest + explicit Data.002
# parity + legacy A/B + validator-warning baseline + fuzz smoke (normal
# and ASan+UBSan).  Writes a human/machine-readable report to
# jet4/build/release-report.txt.  Used by the `release` CI job and for
# manual release qualification.  Exits non-zero on the first failure.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
report="$build_dir/release-report.txt"
data002="$repo_root/Bahi-Khata-Data/Data.002"

mkdir -p "$build_dir"
{
    echo "jet4 release gate"
    echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "git: $(git -C "$repo_root" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "host: $(uname -srm)"
} | tee "$report"

step() {
    echo "STEP $1" | tee -a "$report"
}

step "configure Release"
cmake -S "$repo_root/jet4" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release | tee -a "$report"

step "build"
cmake --build "$build_dir" -j 2>&1 | tail -3 | tee -a "$report"

step "ctest (full)"
ctest --test-dir "$build_dir" --output-on-failure 2>&1 | tail -5 | tee -a "$report"

if [[ -f "$data002" ]]; then
    step "Data.002 explicit parity"
    bash "$script_dir/run_parity.sh" --reference "$data002" 2>&1 | tail -3 | tee -a "$report"

    step "legacy A/B (Data.002)"
    bash "$script_dir/run_ab.sh" 2>&1 | grep -E "GHOST|legacy ==|balances|run_ab: OK" | tee -a "$report"

    step "validator warning baseline (Data.002 Full)"
    "$build_dir/jet4_map" check --file "$data002" > "$build_dir/release-check.txt" || true
    python3 - "$build_dir/release-check.txt" <<'PY' | tee -a "$report"
import sys
baseline = {"IndexUniqueCountDrift", "LeakedPage", "UnownedUsedPage", "UsedPageMarkedFree"}
codes = set()
for line in open(sys.argv[1]):
    parts = line.split()
    if len(parts) >= 2 and parts[0] == "Warning":
        codes.add(parts[1])
extra = codes - baseline
print(f"warning codes: {sorted(codes)}")
assert not extra, f"new validator warning codes vs baseline: {sorted(extra)}"
print("warning baseline: OK (no new codes)")
PY
else
    echo "STEP Data.002 checks SKIPPED (file not present)" | tee -a "$report"
fi

step "fuzz smoke (normal + ASan/UBSan)"
JET4_FUZZ_ITERS=2000 JET4_FUZZ_ASAN_ITERS=500 bash "$script_dir/run_fuzz.sh" 2>&1 | grep -E "run_fuzz|fuzz done" | tee -a "$report"

echo "RELEASE GATE PASS" | tee -a "$report"

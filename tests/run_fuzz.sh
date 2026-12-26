#!/usr/bin/env bash
# Phase 7 fuzz gate: seeded mutation fuzzing of the read paths (validator,
# catalog/table scans, index + LVAL audits) in a normal build and in an
# ASan+UBSan build.  Any crash/hang/sanitizer report fails the run.
# Iteration counts are smoke-scale here; nightly/CI-long runs raise them
# via JET4_FUZZ_ITERS / JET4_FUZZ_ASAN_ITERS.
#
# Exit codes: 0 success, 77 Java 17 unavailable (fixture generation).

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
fuzz_bin="$build_dir/jet4_test_fuzz"
out="$build_dir/parity/fuzz"
template="$repo_root/third_party/jackcess/src/test/resources/emptyJet4.mdb"
data001="$repo_root/Bahi-Khata-Data/Data.001"
iters="${JET4_FUZZ_ITERS:-800}"
asan_iters="${JET4_FUZZ_ASAN_ITERS:-300}"

if [[ ! -x "$fuzz_bin" ]]; then
    echo "run_fuzz: missing $fuzz_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi

# Run with a wall-clock guard when `timeout`/`gtimeout` is available.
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

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot generate fuzz seeds" >&2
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
mkdir -p "$out"
"$java_bin" -cp "$classpath" MakeWriteFixtures "$out/write-seed.mdb" >/dev/null
"$java_bin" -cp "$classpath" MakeLvalFixtures "$out/lval-seed.mdb" >/dev/null
"$java_bin" -cp "$classpath" MakeIndexFixtures "$out/index-seed.mdb" >/dev/null

seeds=("$out/write-seed.mdb" "$out/lval-seed.mdb" "$out/index-seed.mdb" "$template")
[[ -f "$data001" ]] && seeds+=("$data001")

echo "run_fuzz: normal build, $iters iterations"
run_guarded 600 "$fuzz_bin" 12345 "$iters" "${seeds[@]}"

asan_dir="$build_dir-asan"
echo "run_fuzz: configuring ASan+UBSan build in $asan_dir"
cmake -S "$repo_root/jet4" -B "$asan_dir" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DJET4_SANITIZE=address,undefined \
    >/dev/null
cmake --build "$asan_dir" -j8 --target jet4_test_fuzz jet4_test_types jet4_test_roundtrip
echo "run_fuzz: ASan+UBSan build, $asan_iters iterations"
leak_opt=detect_leaks=1
if [[ "$(uname -s)" == "Darwin" ]]; then
    leak_opt=detect_leaks=0 # unsupported on macOS; would abort the run
fi
ASAN_OPTIONS=$leak_opt UBSAN_OPTIONS=halt_on_error=1 \
    run_guarded 600 "$asan_dir/jet4_test_fuzz" 777 "$asan_iters" "${seeds[@]}"
echo "run_fuzz: ASan unit smoke"
"$asan_dir/jet4_test_types"
if [[ -f "$data001" ]]; then
    "$asan_dir/jet4_test_roundtrip" "$data001" "$out/asan-roundtrip"
fi
echo "run_fuzz: OK"

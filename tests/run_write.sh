#!/usr/bin/env bash
# Phase 6 write/transaction gate: Jackcess fixture -> engine autonumber /
# constraint / update-layout writes read back by Jackcess; seeded
# insert/update/delete/clear fuzz with audits + validator commits +
# Jackcess Check; read-only-directory commit failure; SIGKILL crash
# injection during commit writes on a copy of Data.002.
#
# Exit codes: 0 success, 77 Java 17 or the fixture toolchain unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
test_bin="$build_dir/jet4_test_write"
out="$build_dir/parity/write"
template="$repo_root/third_party/jackcess/src/test/resources/emptyJet4.mdb"
data002="$repo_root/Bahi-Khata-Data/Data.002"

if [[ ! -x "$test_bin" ]]; then
    echo "run_write: missing $test_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi
if [[ ! -f "$template" ]]; then
    echo "run_write: missing blank template $template" >&2
    exit 77
fi

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot run the Jackcess write oracle" >&2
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
mkdir -p "$out"
fixture="$out/write-fixture.mdb"
"$java_bin" -cp "$classpath" MakeWriteFixtures "$fixture"
"$java_bin" -cp "$classpath" Check "$fixture"

"$test_bin" probes "$fixture" > "$out/engine.txt"
"$java_bin" -cp "$classpath" WriteCheck "$fixture" > "$out/jackcess.txt"
if ! diff -u "$out/jackcess.txt" "$out/engine.txt"; then
    echo "run_write: fixture probe divergence (above)" >&2
    exit 1
fi

"$test_bin" writes "$fixture" "$out/write-work.mdb" > "$out/writes.txt"
cat "$out/writes.txt"
expect_line() {
    if ! grep -Fxq "$1" "$out/writes.txt"; then
        echo "run_write: missing write line: $1" >&2
        exit 1
    fi
}
expect_line "WRITE auto_d_id 4"
expect_line "WRITE auto_f_id 101"
expect_line "WRITE auto_h_id 102"
expect_line "WRITE auto_dup_label DuplicateKey"
expect_line "WRITE auto_i_id 103"
expect_line "WRITE auto_j_id 105"
expect_line "WRITE cons_req_null InvalidArgument"
expect_line "WRITE cons_req_empty InvalidArgument"
expect_line "WRITE cons_memo_empty InvalidArgument"
expect_line "WRITE cons_ok OK"
expect_line "WRITE upd1_shrink same_rowid=1"
expect_line "WRITE upd2_grow same_rowid=1"
expect_line "WRITE upd3_shrink_overflowed same_rowid=1"
expect_line "WRITE upd4_regrow same_rowid=1"
expect_line "WRITE upd5_memo_shrink same_rowid=1"
expect_line "WRITE upd6_equal same_rowid=1"
expect_line "WRITE upd7_dup DuplicateKey"
expect_line "WRITE audits_ok 1"

grep -E '^(AUTO|CONS|UPD) ' "$out/writes.txt" > "$out/engine-work.txt"
"$java_bin" -cp "$classpath" WriteCheck "$out/write-work.mdb" > "$out/jackcess-work.txt"
if ! diff -u "$out/jackcess-work.txt" "$out/engine-work.txt"; then
    echo "run_write: post-write divergence (above)" >&2
    exit 1
fi
"$java_bin" -cp "$classpath" Check "$out/write-work.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/write-work.mdb"
echo "run_write: autonumber/constraints/updates OK under Jackcess"

"$test_bin" fuzz "$template" "$out/fuzz.mdb" 12345 300
"$java_bin" -cp "$classpath" Check "$out/fuzz.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/fuzz.mdb"
echo "run_write: fuzz loop OK under Jackcess"

case "$(uname -s)" in
    Darwin|Linux)
        "$test_bin" atomicfail "$template" "$out/atomic" || {
            rc=$?
            if [[ $rc -ne 77 ]]; then exit "$rc"; fi
            echo "run_write: atomicfail skipped (rc=77)"
        }
        echo "run_write: atomic failure preservation OK"
        if [[ -f "$data002" ]]; then
            "$test_bin" crashparent "$data002" "$out/crash.mdb" 5
            echo "run_write: crash injection OK"
        else
            echo "run_write: Data.002 not present; crash injection skipped"
        fi
        ;;
    *)
        echo "run_write: crash/atomicfail are POSIX-only; skipped"
        ;;
esac
echo "run_write: OK"

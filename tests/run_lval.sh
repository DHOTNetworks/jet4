#!/usr/bin/env bash
# Phase 5 long-value gate: Jackcess-authored MEMO/OLE fixture -> engine
# decode hashes vs Jackcess LvalHashCheck; engine delete/update-grow/
# update-shrink/insert/clear/duplicate-insert rollback on a copy, then
# Jackcess Check/IndexCheck/hash read-back of the engine-written file;
# finally the LVAL audit over the fixture.
#
# Exit codes: 0 success, 77 Java 17 or the fixture toolchain unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
test_bin="$build_dir/jet4_test_lval"
out="$build_dir/parity/lval"

if [[ ! -x "$test_bin" ]]; then
    echo "run_lval: missing $test_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot run the Jackcess LVAL oracle" >&2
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
fixture="$out/lval-fixture.mdb"
"$java_bin" -cp "$classpath" MakeLvalFixtures "$fixture"
"$java_bin" -cp "$classpath" Check "$fixture"

"$test_bin" probes "$fixture" > "$out/engine.txt"
"$java_bin" -cp "$classpath" LvalHashCheck "$fixture" > "$out/jackcess.txt"
grep -v '^AUDIT ' "$out/engine.txt" > "$out/engine-probes.txt"
if ! diff -u "$out/jackcess.txt" "$out/engine-probes.txt"; then
    echo "run_lval: LVAL hash divergence (above)" >&2
    exit 1
fi
grep '^AUDIT ' "$out/engine.txt"
audits=$(grep -c ' ok=1$' "$out/engine.txt" || true)
if [[ "$audits" != "2" ]]; then
    echo "run_lval: expected 2 clean audits, got $audits" >&2
    exit 1
fi
echo "run_lval: fixture decode byte-identical, audits clean"

"$test_bin" auditall "$fixture"

"$test_bin" writes "$fixture" "$out/lval-work.mdb" > "$out/writes.txt"
cat "$out/writes.txt"
expect_line() {
    if ! grep -Fxq "$1" "$out/writes.txt"; then
        echo "run_lval: missing write line: $1" >&2
        exit 1
    fi
}
expect_line "WRITE insert101 OK"
expect_line "WRITE insert102 OK"
expect_line "WRITE pack102_reused_page 1"
expect_line "WRITE erase102 OK"
expect_line "WRITE erase25 OK"
expect_line "WRITE update5 OK"
expect_line "WRITE update7 OK"
expect_line "WRITE insert100 OK"
expect_line "WRITE insert_dup DuplicateKey"
expect_line "WRITE clear_small OK"
expect_line "WRITE unref_after_eq_baseline 1"
expect_line "WRITE audit_ok 1"

grep -E '^(COUNT|LVAL) ' "$out/writes.txt" > "$out/engine-work.txt"
"$java_bin" -cp "$classpath" LvalHashCheck "$out/lval-work.mdb" > "$out/jackcess-work.txt"
if ! diff -u "$out/jackcess-work.txt" "$out/engine-work.txt"; then
    echo "run_lval: post-write hash divergence (above)" >&2
    exit 1
fi
"$java_bin" -cp "$classpath" Check "$out/lval-work.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/lval-work.mdb"
"$test_bin" auditall "$out/lval-work.mdb"
echo "run_lval: write/delete/update/clear byte-identical under Jackcess"
echo "run_lval: OK"

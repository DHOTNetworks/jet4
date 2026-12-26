#!/usr/bin/env bash
# Phase 4 index parity gate: Jackcess-authored adversarial fixture ->
# engine IndexCursor seek/walk/range probes vs Jackcess IndexSeekCheck,
# engine write-rule checks, then engine reindex of every index followed by
# Jackcess IndexCheck + identical seek output on the rebuilt file.
#
# Exit codes: 0 success, 77 Java 17 or the fixture toolchain unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
test_bin="$build_dir/jet4_test_indexseek"
out="$build_dir/parity/index"

if [[ ! -x "$test_bin" ]]; then
    echo "run_index: missing $test_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot run the Jackcess index oracle" >&2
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
fixture="$out/index-fixture.mdb"
"$java_bin" -cp "$classpath" MakeIndexFixtures "$fixture"
"$java_bin" -cp "$classpath" IndexCheck "$fixture"

"$test_bin" probes "$fixture" > "$out/engine.txt"
"$java_bin" -cp "$classpath" IndexSeekCheck "$fixture" > "$out/jackcess.txt"
grep -v '^AUDIT ' "$out/engine.txt" > "$out/engine-probes.txt"
if ! diff -u "$out/jackcess.txt" "$out/engine-probes.txt"; then
    echo "run_index: seek probe divergence (above)" >&2
    exit 1
fi
audits=$(grep -c ' ok=1$' "$out/engine.txt" || true)
if [[ "$audits" != "8" ]]; then
    echo "run_index: expected 8 clean audits, got $audits" >&2
    grep '^AUDIT ' "$out/engine.txt" >&2 || true
    exit 1
fi
echo "run_index: 8/8 index audits clean"

"$test_bin" writes "$fixture" "$out/index-work.mdb" > "$out/writes.txt"
expect_line() {
    if ! grep -Fxq "$1" "$out/writes.txt"; then
        echo "run_index: missing write line: $1" >&2
        cat "$out/writes.txt" >&2
        exit 1
    fi
}
expect_line "WRITE uniq_null_insert OK"
expect_line "WRITE uniq_dup_alpha DuplicateKey"
expect_line "WRITE uniq_dup_case DuplicateKey"
expect_line "WRITE eq_dup_val DuplicateKey"
expect_line "WRITE eq_null_name_insert OK"
expect_line "WRITE uniq_count 6"
expect_line "WRITE find_alpha_id 4"
expect_line "WRITE audits_ok 1"
"$java_bin" -cp "$classpath" Check "$out/index-work.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/index-work.mdb"
echo "run_index: write rules OK"

cp "$fixture" "$out/index-rebuilt.mdb"
"$test_bin" rebuild "$out/index-rebuilt.mdb"
"$java_bin" -cp "$classpath" Check "$out/index-rebuilt.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/index-rebuilt.mdb"
"$java_bin" -cp "$classpath" IndexSeekCheck "$out/index-rebuilt.mdb" > "$out/jackcess-rebuilt.txt"
if ! diff -u "$out/jackcess.txt" "$out/jackcess-rebuilt.txt"; then
    echo "run_index: reindex changed seek results" >&2
    exit 1
fi
echo "run_index: reindex idempotent, seek output unchanged"
echo "run_index: OK"

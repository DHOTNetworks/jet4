#!/usr/bin/env bash
# Phase 3B DDL gate: Jackcess-authored fixture -> engine DDL -> Jackcess read-back.
#
# Exit codes: 0 success, 77 Java 17 or the fixture toolchain unavailable.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
test_bin="$build_dir/jet4_test_ddl"
out="$build_dir/parity/ddl"
template="$repo_root/third_party/jackcess/src/test/resources/emptyJet4.mdb"

if [[ ! -x "$test_bin" ]]; then
    echo "run_ddl: missing $test_bin (build with cmake --build $build_dir -j)" >&2
    exit 1
fi
if [[ ! -f "$template" ]]; then
    echo "run_ddl: missing blank template $template" >&2
    exit 77
fi

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot run the Jackcess DDL oracle" >&2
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
rm -rf "$out"
mkdir -p "$out/fixtures"
"$java_bin" -cp "$classpath" MakeDdlFixtures "$out/fixtures"
"$test_bin" "$out/fixtures/ddl-source.mdb" "$out" "$template"

dump="$("$java_bin" -cp "$classpath" DdlCheck "$out/ddl-work.mdb")"
printf '%s\n' "$dump"

fail=0
expect() {
    local line="$1"
    if ! grep -Fqx "$line" <<<"$dump"; then
        echo "run_ddl: missing Jackcess line: $line" >&2
        fail=1
    fi
}
reject() {
    local needle="$1"
    if grep -Fq "$needle" <<<"$dump"; then
        echo "run_ddl: unexpected Jackcess line containing: $needle" >&2
        fail=1
    fi
}

expect "TABLE Purchases rows=3"
expect "TABLE Auto rows=3"
reject "TABLE People"
reject "IX_Person"
reject "Stamp"
expect "IDX Purchases IX_Total unique=1 primary=0 cols=Total:A"
reject "REL OrdersPeople"
expect "REL PurchasesSelf Purchases->Purchases ri=0 cols=PersonId<-Id"
expect "REL PurchasesRI Purchases->Purchases ri=1 cols=PersonId<-Id"

"$java_bin" -cp "$classpath" Check "$out/ddl-work.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/ddl-work.mdb"
"$java_bin" -cp "$classpath" Check "$out/ddl-compacted.mdb"
"$java_bin" -cp "$classpath" IndexCheck "$out/ddl-compacted.mdb"

if [[ $fail -ne 0 ]]; then
    echo "run_ddl: DDL oracle checks failed" >&2
    exit 1
fi
echo "run_ddl: OK"

#!/usr/bin/env bash
# Phase 0/3 parity gate: value dump, schema dump and Jackcess read-back.
#
#   jet4/tests/run_parity.sh [--engine PATH] [--fixtures DIR] [--out DIR]
#                            [--reference file.mdb ...]
#
# Unlike build.sh, this script fails (not skips) when Java is unavailable,
# because parity is the Phase 0 exit gate.  It exits 77 only when the whole
# oracle toolchain is intentionally unavailable in a source-only checkout;
# CTest maps 77 to SKIP.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../.." && pwd)"
build_dir="${JET4_BUILD_DIR:-$script_dir/../build}"
if [[ ! -d "$build_dir" && -d "$repo_root/jet4/build" ]]; then build_dir="$repo_root/jet4/build"; fi
engine="$build_dir/jet4_map"
fixtures="$build_dir/parity/fixtures"
out="$build_dir/parity/out"
refs=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --engine) engine="$2"; shift 2 ;;
        --fixtures) fixtures="$2"; shift 2 ;;
        --out) out="$2"; shift 2 ;;
        --reference) refs+=("$2"); shift 2 ;;
        *) echo "run_parity: unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [[ ! -x "$engine" ]]; then
    echo "run_parity: engine binary not found: $engine" >&2
    echo "run: cmake --build $build_dir -j" >&2
    exit 1
fi

set +e
"$script_dir/oracle/build.sh" "$build_dir/oracle"
build_rc=$?
set -e
if [[ $build_rc -eq 77 ]]; then
    echo "SKIP: Java 17+ not available; cannot run the Jackcess oracle" >&2
    exit 77
elif [[ $build_rc -ne 0 ]]; then
    exit "$build_rc"
fi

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

mkdir -p "$fixtures"
ucan_dir="$script_dir/oracle/lib"; [[ -f "$ucan_dir/commons-lang3-3.8.1.jar" ]] || ucan_dir="$repo_root/tools/ucanaccess"
classpath="$build_dir/oracle/classes:$ucan_dir/commons-lang3-3.8.1.jar:$ucan_dir/commons-logging-1.2.jar"
"$java_bin" -cp "$classpath" MakeFixtures "$fixtures"

args=(python3 "$script_dir/run_parity.py"
      --engine "$engine"
      --fixtures "$fixtures"
      --classes "$build_dir/oracle/classes"
      --java "$java_bin"
      --out "$out")
for r in ${refs[@]+"${refs[@]}"}; do args+=(--reference "$r"); done

exec "${args[@]}"

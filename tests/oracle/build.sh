#!/usr/bin/env bash
# Build the Phase 0 Jackcess oracle from third_party/jackcess sources.
#
# Self-contained: uses the commons-lang3 / commons-logging jars already in
# tools/ucanaccess and a tiny compile-time POI stub for the optional
# compound-OLE path.  No network access required.
#
# Usage: build.sh [output-dir]
#   output-dir defaults to <repo>/jet4/build/oracle
#
# Exit codes: 0 success, 77 Java 17 not available.

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/../../.." && pwd)"
out_dir="${1:-$script_dir/../../build/oracle}"
# Dependency jars: bundled test-oracle lib first, then the monorepo tools dir.
lib_dir=""
for cand in "${JET4_ORACLE_LIB_DIR:-}" "$script_dir/lib" "$repo_root/tools/ucanaccess" "$script_dir/../../tools/ucanaccess"; do
    if [[ -n "$cand" && -f "$cand/jackcess-3.0.1.jar" ]]; then lib_dir="$cand"; break; fi
done
[[ -n "$lib_dir" ]] || lib_dir="$script_dir/lib"
jackcess_src="$script_dir/../../third_party/jackcess/src/main"
[[ -d "$jackcess_src/java" ]] || jackcess_src="$repo_root/third_party/jackcess/src/main"

find_java_home() {
    local candidate
    for candidate in /opt/homebrew/opt/openjdk@17 /usr/local/opt/openjdk@17 \
                     /opt/homebrew/opt/openjdk /usr/lib/jvm/java-17-openjdk-amd64; do
        if [[ -x "$candidate/bin/javac" ]]; then echo "$candidate"; return; fi
    done
    if [[ -n "${JAVA_HOME:-}" && -x "$JAVA_HOME/bin/javac" ]]; then
        echo "$JAVA_HOME"; return
    fi
    if command -v javac >/dev/null 2>&1; then
        local bin
        bin="$(dirname "$(command -v javac)")"
        echo "$(cd "$bin/.." && pwd)"; return
    fi
    echo ""
}

java_home="$(find_java_home)"
if [[ -z "$java_home" ]]; then
    echo "build_oracle: Java 17+ (javac) not found; skipping oracle build" >&2
    exit 77
fi

javac="$java_home/bin/javac"
version="$("$javac" -version 2>&1 | grep -oE '[0-9]+' | head -1 || true)"
if [[ -z "$version" || "$version" -lt 17 ]]; then
    echo "build_oracle: Java 17+ required, found '${version:-unknown}'" >&2
    exit 77
fi

classpath="$lib_dir/commons-lang3-3.8.1.jar:$lib_dir/commons-logging-1.2.jar"
for jar in "$lib_dir/jackcess-3.0.1.jar" "$lib_dir/commons-lang3-3.8.1.jar" "$lib_dir/commons-logging-1.2.jar"; do
    [[ -f "$jar" ]] || { echo "build_oracle: missing $jar (skipping oracle gates)" >&2; exit 77; }
done
have_jackcess_src=0
[[ -d "$jackcess_src/java" ]] && have_jackcess_src=1

classes="$out_dir/classes"
stamp="$classes/.stamp"
mkdir -p "$classes"

newer=""
if [[ -f "$stamp" ]]; then
    newer="$(find "$jackcess_src/java" "$script_dir/poi-stub" "$script_dir" \
                 \( -name '*.java' -o -name '*.txt' \) -newer "$stamp" -print -quit)"
fi
if [[ ! -f "$stamp" || -n "$newer" ]]; then
    sources="$out_dir/sources.txt"
    rm -rf "$classes"
    mkdir -p "$classes"
    if [[ "$have_jackcess_src" == 1 ]]; then
        {
            find "$jackcess_src/java" -name '*.java'
            find "$script_dir/poi-stub" -name '*.java'
        } > "$sources"
        echo "build_oracle: compiling $(wc -l < "$sources" | tr -d ' ') Jackcess sources..."
        "$javac" -nowarn -encoding UTF-8 -cp "$classpath" -d "$classes" @"$sources"
        if [[ -d "$jackcess_src/resources" ]]; then
            cp -R "$jackcess_src/resources/." "$classes/"
        fi
    fi
    echo "build_oracle: compiling CanonicalDump / SchemaDump / Check / IndexCheck / MakeFixtures..."
    if [[ "$have_jackcess_src" == 1 ]]; then oracle_cp="$classes:$classpath"; else oracle_cp="$classes:$lib_dir/jackcess-3.0.1.jar:$classpath"; fi
    "$javac" -nowarn -encoding UTF-8 -cp "$oracle_cp" -d "$classes" \
        "$script_dir/CanonicalDump.java" "$script_dir/SchemaDump.java" \
        "$script_dir/Check.java" "$script_dir/IndexCheck.java" "$script_dir/MakeFixtures.java" \
        "$script_dir/MakeDdlFixtures.java" "$script_dir/DdlCheck.java" \
        "$script_dir/MakeIndexFixtures.java" "$script_dir/IndexSeekCheck.java" \
        "$script_dir/MakeLvalFixtures.java" "$script_dir/LvalHashCheck.java" \
        "$script_dir/MakeWriteFixtures.java" "$script_dir/WriteCheck.java"
    touch "$stamp"
else
    echo "build_oracle: up to date"
fi

echo "build_oracle: classes at $classes"

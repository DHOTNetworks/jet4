#!/usr/bin/env python3
"""Phase 0 parity harness: Jackcess oracle vs the standalone jet4 engine.

Both sides emit the canonical TSV format documented in jet4/tests/README.
Comparison is order-independent: files are sorted with LC_ALL=C, then diffed
line-for-line.  Duplicate lines are preserved, so this is a multiset compare.

Two dumps are compared per reference: the Phase 0 value dump (table/column
cells) and the Phase 3 schema dump (tables, columns, indexes, relationships
and property maps).

Corrupt fixtures are expected to fail with a defined non-zero exit and no
signal (crash).  An exit of 0 on a corrupt fixture is a silent-truncation bug
and fails the run.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

SIGNAL_EXIT_BASE = 128
MAX_DIFF_PRINT = 40


def run(cmd: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, env=env)


def sort_file(src: Path, dst: Path) -> None:
    env = dict(os.environ)
    env["LC_ALL"] = "C"
    with open(src, "rb") as fin, open(dst, "wb") as fout:
        subprocess.run(["sort"], stdin=fin, stdout=fout, check=True, env=env)


def read_lines(path: Path):
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        for line in f:
            yield line.rstrip("\n")


def diff_counts(a: Path, b: Path) -> tuple[int, list[str]]:
    # Both sides are sorted; stream a merge diff so large references do not
    # need to fit in memory.
    ia = read_lines(a)
    ib = read_lines(b)
    la = next(ia, None)
    lb = next(ib, None)
    diffs: list[str] = []
    n = 0
    while la is not None or lb is not None:
        if la is not None and lb is not None and la == lb:
            la = next(ia, None)
            lb = next(ib, None)
            continue
        if lb is None or (la is not None and la < lb):
            diffs.append(f"< {la}")
            la = next(ia, None)
        else:
            diffs.append(f"> {lb}")
            lb = next(ib, None)
        n += 1
        if len(diffs) >= MAX_DIFF_PRINT:
            diffs.append("... (truncated)")
            break
    return n, diffs


def find_java() -> str | None:
    for candidate in (
        "/opt/homebrew/opt/openjdk@17/bin/java",
        "/usr/local/opt/openjdk@17/bin/java",
        "/opt/homebrew/opt/openjdk/bin/java",
        shutil.which("java"),
    ):
        if candidate and Path(candidate).is_file():
            return candidate
    return None


def engine_dump(engine: Path, src: Path, out: Path, env: dict[str, str],
                tables: str = "", report: Path | None = None) -> subprocess.CompletedProcess:
    cmd = [str(engine), "dump", "--file", str(src), "--out", str(out)]
    if report is not None:
        cmd += ["--report", str(report)]
    if tables:
        cmd += ["--tables", tables]
    return run(cmd, env=env)


def engine_schema(engine: Path, src: Path, out: Path,
                  env: dict[str, str]) -> subprocess.CompletedProcess:
    return run([str(engine), "schema", "--file", str(src), "--out", str(out)], env=env)


def load_report(path: Path) -> dict[tuple[str, str], str]:
    rep: dict[tuple[str, str], str] = {}
    if not path.exists():
        return rep
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) >= 3:
                rep[(parts[0], parts[1])] = parts[2]
    return rep


def dump_row_counts(path: Path) -> dict[str, int]:
    counts: dict[str, int] = {}
    for line in read_lines(path):
        parts = line.split("\t")
        if len(parts) >= 4 and parts[1] == "__rows__":
            try:
                counts[parts[0]] = int(parts[3])
            except ValueError:
                pass
    return counts


def report_problems(name: str, report: dict[tuple[str, str], str],
                    counts: dict[str, int]) -> list[str]:
    problems: list[str] = []

    # Invariant: the streaming scan and the dump agree on every row count.
    for (table, metric), value in report.items():
        if metric != "live_rows":
            continue
        if table not in counts:
            continue
        try:
            if int(value) != counts[table]:
                problems.append(
                    f"{table}: report live_rows={value} but dump rows={counts[table]}")
        except ValueError:
            problems.append(f"{table}: non-numeric live_rows={value!r}")

    synthetic = name in ("schema", "types", "matrix", "overflow")
    if synthetic:
        for (table, metric), value in report.items():
            if metric in ("decode_failed", "invalid_slots", "owner_mismatch",
                          "salvage_pages", "overflow_broken"):
                try:
                    if int(value) != 0:
                        problems.append(f"{table}: {metric}={value}")
                except ValueError:
                    problems.append(f"{table}: non-numeric {metric}={value!r}")
            if metric == "first_error" and value:
                problems.append(f"{table}: first_error={value}")

    if name == "overflow":
        followed = report.get(("Overflow", "overflow_followed"))
        if followed is None or int(followed) < 1:
            problems.append("Overflow: no overflow chain was followed")
        if counts.get("Overflow") != 1:
            problems.append(f"Overflow: expected 1 live row, got {counts.get('Overflow')}")

    if name == "schema":
        deleted = report.get(("Deleted", "deleted_rows"))
        if deleted is None or int(deleted) < 1:
            problems.append("Deleted: no deleted slots reported")

    return problems


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--engine", required=True, help="path to jet4_map")
    ap.add_argument("--fixtures", required=True, help="directory of .mdb fixtures")
    ap.add_argument("--classes", required=True, help="compiled Jackcess oracle classes")
    ap.add_argument("--java", default=None, help="java executable (Java 17+)")
    ap.add_argument("--out", required=True, help="scratch/output directory")
    ap.add_argument("--reference", action="append", default=[],
                    help="extra .mdb reference file to compare (repeatable)")
    ap.add_argument("--tables", default="", help="comma-separated table filter")
    args = ap.parse_args()

    engine = Path(args.engine).resolve()
    fixtures = Path(args.fixtures).resolve()
    classes = Path(args.classes).resolve()
    out = Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)

    java = args.java or find_java()
    if not java:
        print("SKIP: Java 17+ not found", file=sys.stderr)
        return 77

    repo = Path(__file__).resolve().parents[2]
    lib = repo / "tools" / "ucanaccess"
    classpath = os.pathsep.join([
        str(classes),
        str(lib / "commons-lang3-3.8.1.jar"),
        str(lib / "commons-logging-1.2.jar"),
    ])
    env = dict(os.environ)
    env["TZ"] = "UTC"
    env["LC_ALL"] = "C"

    references: list[Path] = []
    for f in sorted(fixtures.glob("*.mdb")):
        if not f.name.startswith("corrupt-"):
            references.append(f)
    references.extend(Path(p).resolve() for p in args.reference)

    failures = 0
    checked = 0

    for src in references:
        name = src.stem
        e_raw = out / f"engine-{name}.tsv"
        o_raw = out / f"oracle-{name}.tsv"
        e_report = out / f"engine-{name}.report.tsv"
        e_sorted = out / f"engine-{name}.sorted"
        o_sorted = out / f"oracle-{name}.sorted"

        r = engine_dump(engine, src, e_raw, env, args.tables, e_report)
        if r.returncode != 0:
            print(f"FAIL {name}: engine dump rc={r.returncode}: {r.stderr.strip()}")
            failures += 1
            continue

        report = load_report(e_report)
        counts = dump_row_counts(e_raw)
        problems = report_problems(name, report, counts)
        if problems:
            failures += 1
            print(f"FAIL {name}: scan-report problems")
            for p in problems:
                print("    " + p)
            continue

        cmd = [java, "-Xmx2g", "-cp", classpath, "CanonicalDump", str(src), str(o_raw)]
        if args.tables:
            cmd.append(args.tables)
        r = run(cmd, env=env)
        if r.returncode != 0:
            print(f"FAIL {name}: oracle dump rc={r.returncode}: {r.stderr.strip()}")
            failures += 1
            continue

        sort_file(e_raw, e_sorted)
        sort_file(o_raw, o_sorted)
        n, sample = diff_counts(e_sorted, o_sorted)
        checked += 1
        if n:
            failures += 1
            print(f"FAIL {name}: {n} differing cells")
            for line in sample:
                print("    " + line)
        else:
            rows = sum(1 for line in read_lines(e_raw) if "\t__rows__\t" in line)
            print(f"OK   {name}: {rows} tables, {sum(1 for _ in open(e_raw, 'rb')) - rows} cells")

        # Phase 3: schema parity (tables, columns, indexes, relationships,
        # property maps).  Kept separate so a value regression does not hide a
        # schema regression.
        e_schema = out / f"engine-{name}.schema.tsv"
        o_schema = out / f"oracle-{name}.schema.tsv"
        r = engine_schema(engine, src, e_schema, env)
        if r.returncode != 0:
            print(f"FAIL {name}: engine schema rc={r.returncode}: {r.stderr.strip()}")
            failures += 1
            continue
        r = run([java, "-Xmx2g", "-cp", classpath, "SchemaDump", str(src), str(o_schema)], env=env)
        if r.returncode != 0:
            print(f"FAIL {name}: oracle schema rc={r.returncode}: {r.stderr.strip()}")
            failures += 1
            continue
        e_schema_sorted = out / f"engine-{name}.schema.sorted"
        o_schema_sorted = out / f"oracle-{name}.schema.sorted"
        sort_file(e_schema, e_schema_sorted)
        sort_file(o_schema, o_schema_sorted)
        sn, ssample = diff_counts(e_schema_sorted, o_schema_sorted)
        if sn:
            failures += 1
            print(f"FAIL {name}: {sn} differing schema records")
            for line in ssample:
                print("    " + line)
        else:
            print(f"OK   {name}: schema parity ({sum(1 for _ in open(e_schema, 'rb'))} records)")

        # Jackcess read-back gates: every row through the table cursor, every
        # index entry through its index cursor.
        for tool in ("Check", "IndexCheck"):
            r = run([java, "-Xmx2g", "-cp", classpath, tool, str(src)], env=env)
            if r.returncode != 0:
                failures += 1
                print(f"FAIL {name}: {tool} rc={r.returncode}: {r.stdout.strip()} {r.stderr.strip()}")
            else:
                print(f"OK   {name}: {r.stdout.strip()}")

    for src in sorted(fixtures.glob("corrupt-*.mdb")):
        name = src.stem
        e_raw = out / f"engine-{name}.tsv"
        r = engine_dump(engine, src, e_raw, env, args.tables)
        if r.returncode < 0 or r.returncode >= SIGNAL_EXIT_BASE:
            print(f"FAIL {name}: engine crashed (rc={r.returncode})")
            failures += 1
        elif r.returncode == 0:
            print(f"FAIL {name}: engine accepted corrupt file (rc=0)")
            failures += 1
        else:
            print(f"OK   {name}: rejected (rc={r.returncode}: {r.stderr.strip()})")

    print()
    if failures:
        print(f"PARITY FAILED: {failures} problem(s)")
        return 1
    print(f"PARITY OK: {checked} clean fixture(s), {len(list(fixtures.glob('corrupt-*.mdb')))} corrupt fixture(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

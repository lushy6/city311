"""Benchmark `scan` (C++) against the pandas baseline on the same files.

Fairness rules:
  * Every implementation runs as its own process and is timed from outside with the same clock,
    so interpreter/process start-up and writing the report are charged to everyone.
  * Each configuration runs one untimed warm-up, then N timed repeats; min and median are
    reported (min = best case with a warm cache, median = typical).
  * A timing is only accepted if the report is byte-identical to the pandas report. A fast wrong
    answer is a failure, not a result.
  * Results are warm-cache: the CSVs are read from the OS file cache, not cold from disk.

usage: python bench/run_bench.py --files data/raw/*.csv --repeats 5 --out bench/results.md
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = ROOT / "bench" / "out"


def exe_path() -> Path:
    for candidate in (ROOT / "build" / "scan.exe", ROOT / "build" / "scan"):
        if candidate.exists():
            return candidate
    raise SystemExit("build the project first: cmake -S . -B build && cmake --build build")


def timed(cmd: list[str]) -> float:
    start = time.perf_counter()
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return time.perf_counter() - start


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--files", nargs="+", required=True)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--threads", type=int, nargs="+", default=[1, 2, 4, 8, 16])
    parser.add_argument("--out", default=str(ROOT / "bench" / "results.md"))
    args = parser.parse_args()

    files = sorted(args.files)
    size_mib = sum(os.path.getsize(f) for f in files) / (1024 * 1024)
    scan = exe_path()
    OUT_DIR.mkdir(parents=True, exist_ok=True)

    # Reference report from the independent implementation.
    ref = OUT_DIR / "reference_pandas.tsv"
    baseline = [sys.executable, str(ROOT / "bench" / "baseline_pandas.py")]
    ref_c = OUT_DIR / "reference_pandas_c.tsv"
    configs: list[tuple[str, list[str], Path]] = [
        ("pandas + pyarrow CSV reader", [*baseline, "--engine", "pyarrow", "--out", str(ref), *files], ref),
        ("pandas (C engine)", [*baseline, "--engine", "c", "--out", str(ref_c), *files], ref_c),
        ("DuckDB", [sys.executable, str(ROOT / "bench" / "baseline_duckdb.py"),
                    "--out", str(OUT_DIR / "reference_duckdb.tsv"), *files], OUT_DIR / "reference_duckdb.tsv"),
    ]
    for t in args.threads:
        out = OUT_DIR / f"scan_t{t}.tsv"
        configs.append((f"scan, {t} thread{'s' if t != 1 else ''}",
                        [str(scan), "--threads", str(t), "--out", str(out), *files], out))

    results = []
    for name, cmd, out in configs:
        print(f"running {name} ...", flush=True)
        timed(cmd)  # warm-up
        times = [timed(cmd) for _ in range(args.repeats)]
        identical = out == ref or out.read_bytes() == ref.read_bytes()
        if not identical:
            print(f"FAIL: {name} output differs from the pandas report; refusing to report timings", file=sys.stderr)
            return 1
        results.append((name, min(times), statistics.median(times)))

    base_min, base_med = results[0][1], results[0][2]  # pandas + pyarrow reader
    duck = next(r for r in results if r[0] == "DuckDB")
    try:
        compiler = subprocess.run(["g++", "--version"], capture_output=True, text=True).stdout.splitlines()[0]
    except (OSError, IndexError):
        compiler = "unknown"
    versions = {m: __import__(m).__version__ for m in ("pandas", "pyarrow", "duckdb")}
    lines = [
        "# Benchmark results",
        "",
        f"- Files: {len(files)} monthly NYC 311 CSVs, {size_mib:,.0f} MiB total",
        f"- Machine: {platform.processor() or platform.machine()}, {os.cpu_count()} logical CPUs, {platform.platform()}",
        f"- Repeats: {args.repeats} timed runs after 1 warm-up; warm OS file cache",
        f"- Python {platform.python_version()}, pandas {versions['pandas']}, pyarrow {versions['pyarrow']}, "
        f"DuckDB {versions['duckdb']}",
        f"- C++: {compiler}, CMake Release (-O3)",
        "- Every row below produced a report byte-identical to the pandas + pyarrow report.",
        "- `scan` computes only these fixed aggregations; pandas and DuckDB are general-purpose engines.",
        "",
        "| Implementation | Min (s) | Median (s) | vs pandas+pyarrow (min) | vs pandas+pyarrow (median) | vs DuckDB (min) |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for name, lo, med in results:
        lines.append(f"| {name} | {lo:.3f} | {med:.3f} | {base_min / lo:.1f}x | {base_med / med:.1f}x | {duck[1] / lo:.1f}x |")
    text = "\n".join(lines) + "\n"
    raw = {name: {"min": lo, "median": med} for name, lo, med in results}
    Path(args.out).with_suffix(".json").write_text(json.dumps(raw, indent=2), encoding="utf-8")
    Path(args.out).write_text(text, encoding="utf-8")
    print(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

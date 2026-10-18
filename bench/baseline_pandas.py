"""pandas baseline for `scan`: the same report, produced independently.

Written to be a fair baseline, not a straw man: only the needed columns are read, as strings,
with the fastest reader available (pyarrow's multithreaded CSV parser; --engine c selects
pandas' classic C parser), and every aggregation is vectorised in pandas. The row-handling rules mirror
include/city311/analysis.hpp so the two reports can be diffed exactly.

usage: python bench/baseline_pandas.py [--out report.tsv] file.csv [file.csv ...]
"""

from __future__ import annotations

import argparse
import sys
import time

import pandas as pd

COLUMNS = ["created_date", "closed_date", "agency", "complaint_type", "borough"]
TIMESTAMP_FORMAT = "%Y-%m-%dT%H:%M:%S"


def label(series: pd.Series) -> pd.Series:
    return series.where(series != "", "(blank)")


def parse(series: pd.Series) -> pd.Series:
    """First 19 characters as a timestamp; NaT when malformed (like parse_timestamp)."""
    return pd.to_datetime(series.str.slice(0, 19), format=TIMESTAMP_FORMAT, errors="coerce")


def read(path: str, engine: str) -> tuple[pd.DataFrame, int]:
    """Returns (well-formed rows, count of wrong-width rows).

    engine="pyarrow" (default) uses the pyarrow.csv reader directly, multithreaded, with every
    needed column forced to a raw string. (pandas' own pyarrow engine is not used: it lets pyarrow
    infer timestamps and then re-prints them as '2025-10-31 09:28:03', losing the original text.)
    Wrong-width rows go to a callback, which is how they are counted exactly like the C++ rule.
    engine="c" is pandas' classic parser; it silently pads short rows with blanks, so it cannot
    count them and is only comparable on files without wrong-width rows (all real 311 months).
    """
    if engine == "c":
        return pd.read_csv(path, usecols=COLUMNS, dtype=str, keep_default_na=False, engine="c"), 0

    import pyarrow as pa
    import pyarrow.csv as pacsv

    bad = 0

    def reject(_row) -> str:
        nonlocal bad
        bad += 1
        return "skip"

    table = pacsv.read_csv(
        path,
        read_options=pacsv.ReadOptions(use_threads=True),
        # newlines_in_values: quoted fields may contain line breaks; the C++ reader handles them too.
        parse_options=pacsv.ParseOptions(newlines_in_values=True, invalid_row_handler=reject),
        convert_options=pacsv.ConvertOptions(
            include_columns=COLUMNS,
            column_types={c: pa.string() for c in COLUMNS},
            strings_can_be_null=False,  # an empty field stays "", never null
        ),
    )
    return table.to_pandas(), bad


def report(frame: pd.DataFrame, bad_rows: int) -> str:
    lines = [f"rows\t{len(frame)}", f"bad_rows\t{bad_rows}"]

    created = parse(frame["created_date"])
    closed = parse(frame["closed_date"])
    seconds = (closed - created).dt.total_seconds()
    valid_close = created.notna() & closed.notna() & (seconds >= 0)
    borough = label(frame["borough"])

    stats = (
        pd.DataFrame({"borough": borough, "seconds": seconds.where(valid_close)})
        .groupby("borough")["seconds"]
        .agg(rows="size", closed="count", median="median")
        .reset_index()
        .sort_values(["rows", "borough"], ascending=[False, True], kind="stable")
    )
    for row in stats.itertuples(index=False):
        median = "NA" if row.closed == 0 else f"{row.median / 3600.0:.3f}"
        lines.append(f"borough\t{row.borough}\t{row.rows}\t{row.closed}\t{median}")

    for name, column in (("agency", "agency"), ("complaint_type", "complaint_type")):
        counts = label(frame[column]).value_counts().rename_axis("key").reset_index(name="n")
        counts = counts.sort_values(["n", "key"], ascending=[False, True], kind="stable")
        lines.extend(f"{name}\t{r.key}\t{r.n}" for r in counts.itertuples(index=False))

    months = created.dropna().dt.strftime("%Y-%m").value_counts().sort_index()
    lines.extend(f"month\t{k}\t{v}" for k, v in months.items())
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out")
    parser.add_argument("--engine", choices=["pyarrow", "c"], default="pyarrow")
    parser.add_argument("files", nargs="+")
    args = parser.parse_args()

    start = time.perf_counter()
    frames, bad = [], 0
    for path in args.files:
        frame, b = read(path, args.engine)
        frames.append(frame)
        bad += b
    frame = pd.concat(frames, ignore_index=True)
    text = report(frame, bad)
    elapsed = time.perf_counter() - start

    if args.out:
        with open(args.out, "w", newline="\n", encoding="utf-8") as f:
            f.write(text)
    else:
        sys.stdout.write(text)
    print(f"baseline_pandas: {len(frame)} rows, {elapsed:.3f} s total", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

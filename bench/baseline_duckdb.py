"""DuckDB baseline for `scan`: the same report, from a vectorised analytical database.

DuckDB is purpose-built for scan-and-aggregate over CSV, so it is the hardest honest comparison.
The report rules mirror include/city311/analysis.hpp. DuckDB's CSV reader skips wrong-width lines
without a simple count, so this baseline does not report bad rows (always 0): it is only
comparable on files without them, which holds for all real 311 months (tests use the pandas baseline).

usage: python bench/baseline_duckdb.py [--out report.tsv] file.csv [file.csv ...]
"""

from __future__ import annotations

import argparse
import sys
import time

import duckdb

TS = "%Y-%m-%dT%H:%M:%S"


def build_report(files: list[str]) -> str:
    con = duckdb.connect()
    paths = ", ".join("'" + f.replace("'", "''") + "'" for f in files)
    con.execute(f"""
        CREATE TEMP VIEW raw AS
        SELECT created_date, closed_date, agency, complaint_type, borough
        FROM read_csv([{paths}], header = true, all_varchar = true, ignore_errors = true)
    """)
    con.execute(f"""
        CREATE TEMP VIEW t AS
        SELECT
            try_strptime(substr(created_date, 1, 19), '{TS}') AS created,
            try_strptime(substr(closed_date, 1, 19), '{TS}') AS closed,
            CASE WHEN agency = '' THEN '(blank)' ELSE agency END AS agency,
            CASE WHEN complaint_type = '' THEN '(blank)' ELSE complaint_type END AS complaint_type,
            CASE WHEN borough = '' THEN '(blank)' ELSE borough END AS borough
        FROM raw
    """)

    rows = con.execute("SELECT count(*) FROM t").fetchone()[0]
    lines = [f"rows\t{rows}", "bad_rows\t0"]

    boroughs = con.execute("""
        SELECT borough, count(*) AS n,
               count(*) FILTER (WHERE created IS NOT NULL AND closed IS NOT NULL AND closed >= created) AS closed_n,
               median(date_diff('second', created, closed))
                   FILTER (WHERE created IS NOT NULL AND closed IS NOT NULL AND closed >= created) AS med_s
        FROM t GROUP BY borough
    """).fetchall()
    for name, n, closed_n, med in sorted(boroughs, key=lambda r: (-r[1], r[0])):
        median = "NA" if closed_n == 0 else f"{med / 3600.0:.3f}"
        lines.append(f"borough\t{name}\t{n}\t{closed_n}\t{median}")

    for kind in ("agency", "complaint_type"):
        counts = con.execute(f"SELECT {kind}, count(*) FROM t GROUP BY {kind}").fetchall()
        lines.extend(f"{kind}\t{k}\t{n}" for k, n in sorted(counts, key=lambda r: (-r[1], r[0])))

    months = con.execute("SELECT strftime(created, '%Y-%m') AS m, count(*) FROM t "
                         "WHERE created IS NOT NULL GROUP BY m").fetchall()
    lines.extend(f"month\t{m}\t{n}" for m, n in sorted(months))
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out")
    parser.add_argument("files", nargs="+")
    args = parser.parse_args()

    start = time.perf_counter()
    text = build_report(args.files)
    elapsed = time.perf_counter() - start
    if args.out:
        with open(args.out, "w", newline="\n", encoding="utf-8") as f:
            f.write(text)
    else:
        sys.stdout.write(text)
    print(f"baseline_duckdb: {elapsed:.3f} s total", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

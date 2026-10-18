"""Load a `scan` report (TSV) into the database.

usage: python -m app.loader report.tsv

The load replaces all aggregate tables inside one transaction, so re-running it with the same
report is idempotent and a failed load leaves the previous data untouched.
"""

from __future__ import annotations

import sys
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path

from sqlalchemy import delete, insert
from sqlalchemy.engine import Engine

from app import db


class ReportError(ValueError):
    """The report is malformed; the message names the offending line."""


@dataclass
class Report:
    rows: int
    bad_rows: int
    boroughs: list[dict] = field(default_factory=list)
    agencies: list[dict] = field(default_factory=list)
    complaints: list[dict] = field(default_factory=list)
    months: list[dict] = field(default_factory=list)


def _int(text: str, line_no: int) -> int:
    try:
        return int(text)
    except ValueError:
        raise ReportError(f"line {line_no}: expected an integer, got {text!r}") from None


def parse_report(text: str) -> Report:
    """Parse the TSV written by `scan`/baseline_pandas. Names may contain tabs, so the numeric
    fields are split from the right."""
    rows = bad_rows = None
    report = Report(rows=0, bad_rows=0)
    for line_no, line in enumerate(text.splitlines(), 1):
        if not line:
            continue
        kind, _, rest = line.partition("\t")
        if kind == "rows":
            rows = _int(rest, line_no)
        elif kind == "bad_rows":
            bad_rows = _int(rest, line_no)
        elif kind == "borough":
            parts = rest.rsplit("\t", 3)
            if len(parts) != 4:
                raise ReportError(f"line {line_no}: borough needs name, rows, closed, median")
            name, n, closed, median = parts
            report.boroughs.append({
                "borough": name, "requests": _int(n, line_no), "closed": _int(closed, line_no),
                "median_close_hours": None if median == "NA" else float(median)})
        elif kind in ("agency", "complaint_type", "month"):
            parts = rest.rsplit("\t", 1)
            if len(parts) != 2:
                raise ReportError(f"line {line_no}: {kind} needs a name and a count")
            name, n = parts
            target = {"agency": report.agencies, "complaint_type": report.complaints, "month": report.months}[kind]
            key = {"agency": "agency", "complaint_type": "complaint_type", "month": "month"}[kind]
            target.append({key: name, "requests": _int(n, line_no)})
        else:
            raise ReportError(f"line {line_no}: unknown record type {kind!r}")
    if rows is None or bad_rows is None:
        raise ReportError("report is missing the 'rows' or 'bad_rows' line")
    report.rows, report.bad_rows = rows, bad_rows
    return report


def load_report(engine: Engine, report: Report, source: str) -> None:
    db.metadata.create_all(engine)
    with engine.begin() as conn:  # one transaction: all or nothing
        for table in (db.borough_stats, db.agency_counts, db.complaint_counts, db.month_counts):
            conn.execute(delete(table))
        if report.boroughs:
            conn.execute(insert(db.borough_stats), report.boroughs)
        if report.agencies:
            conn.execute(insert(db.agency_counts), report.agencies)
        if report.complaints:
            conn.execute(insert(db.complaint_counts), report.complaints)
        if report.months:
            conn.execute(insert(db.month_counts), report.months)
        conn.execute(insert(db.run_meta).values(
            loaded_at=datetime.now(timezone.utc), rows=report.rows, bad_rows=report.bad_rows, source=source))


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    path = Path(argv[1])
    report = parse_report(path.read_text(encoding="utf-8"))
    load_report(db.make_engine(), report, source=path.name)
    print(f"loaded {report.rows} rows ({report.bad_rows} bad): {len(report.complaints)} complaint types, "
          f"{len(report.agencies)} agencies, {len(report.boroughs)} boroughs, {len(report.months)} months")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))

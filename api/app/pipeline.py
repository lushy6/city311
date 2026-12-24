"""Scheduled 311 ingestion: fetch -> validate -> load, with a run log.

usage:
  python -m app.pipeline nightly [--lag 2] [--window 28] [--report run.json]
  python -m app.pipeline backfill FIRST_DAY LAST_DAY [--report run.json]
  python -m app.pipeline file DAY PATH [--report run.json]       (load one local CSV; used by tests and CI)

Why a re-pull window: a request's closed_date is filled in after it is created, so the last few weeks keep
changing. Each nightly run re-fetches the whole window and replaces those days, which makes reruns idempotent.

Checks with severity "error" stop the load (nothing in the window is written); "warning" checks are recorded and
loaded anyway. Exit code: 0 ok, 1 a check failed, 2 the run itself crashed (network, database).
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import statistics
import sys
import time
import urllib.parse
import urllib.request
from collections import Counter
from dataclasses import asdict, dataclass
from datetime import date, datetime, timedelta, timezone
from typing import Callable, Iterable

from sqlalchemy import delete, func, insert, select, update
from sqlalchemy.engine import Engine

from app import db

URL = "https://data.cityofnewyork.us/resource/erm2-nwe9.csv"
# Only the columns the aggregates need, so a 28-day window stays small.
COLUMNS = ["unique_key", "created_date", "closed_date", "agency", "complaint_type", "borough"]
# The full dataset header as of 2026-10. A removed column is an error; a new column is a warning (schema drift).
EXPECTED_SCHEMA = [
    "unique_key", "created_date", "closed_date", "agency", "agency_name", "complaint_type", "descriptor",
    "descriptor_2", "location_type", "incident_zip", "incident_address", "street_name", "cross_street_1",
    "cross_street_2", "intersection_street_1", "intersection_street_2", "address_type", "city", "landmark",
    "facility_type", "status", "due_date", "resolution_description", "resolution_action_updated_date",
    "community_board", "council_district", "police_precinct", "bbl", "borough", "x_coordinate_state_plane",
    "y_coordinate_state_plane", "open_data_channel_type", "park_facility_name", "park_borough", "vehicle_type",
    "taxi_company_borough", "taxi_pick_up_location", "bridge_highway_name", "bridge_highway_direction", "road_ramp",
    "bridge_highway_segment", "latitude", "longitude", "location",
]
BOROUGHS = {"BRONX", "BROOKLYN", "MANHATTAN", "QUEENS", "STATEN ISLAND", "UNSPECIFIED"}
PAGE = 50_000
TS = "%Y-%m-%dT%H:%M:%S"

Fetcher = Callable[[str], list[dict]]


@dataclass
class Check:
    name: str
    day: str
    ok: bool
    severity: str  # "error" | "warning"
    detail: str


# ---------- fetch ----------

def _get(params: dict, retries: int = 3) -> str:
    url = URL + "?" + urllib.parse.urlencode(params)
    for attempt in range(1, retries + 1):
        try:
            with urllib.request.urlopen(url, timeout=120) as r:
                return r.read().decode("utf-8")
        except OSError:
            if attempt == retries:
                raise
            time.sleep(5 * attempt)
    raise AssertionError("unreachable")


def fetch_day(day: str) -> list[dict]:
    """All requests created on `day` (NYC local time, as published), paged by unique_key."""
    nxt = (date.fromisoformat(day) + timedelta(days=1)).isoformat()
    rows: list[dict] = []
    while True:
        text = _get({"$select": ",".join(COLUMNS), "$order": "unique_key", "$limit": PAGE, "$offset": len(rows),
                     "$where": f"created_date >= '{day}T00:00:00' AND created_date < '{nxt}T00:00:00'"})
        page = list(csv.DictReader(io.StringIO(text)))
        rows.extend(page)
        if len(page) < PAGE:
            return rows


def fetch_schema() -> list[str]:
    return next(csv.reader(io.StringIO(_get({"$limit": 1}))))


def read_file(path: str) -> list[dict]:
    with open(path, newline="", encoding="utf-8") as f:
        return list(csv.DictReader(f))


# ---------- validate ----------

def _ts(text: str | None) -> datetime | None:
    try:
        return datetime.strptime((text or "")[:19], TS)
    except ValueError:
        return None


def _date_only_same_day(created: datetime, closed: datetime) -> bool:
    """Some closures (mostly HPD) carry only a date, read as midnight. On the created day that is a
    same-day close, not a close before creation."""
    return closed.time() == datetime.min.time() and closed.date() == created.date()


def check_schema(header: list[str]) -> list[Check]:
    missing = [c for c in EXPECTED_SCHEMA if c not in header]
    added = [c for c in header if c not in EXPECTED_SCHEMA]
    return [
        Check("schema_columns_present", "*", not missing, "error", f"missing: {missing}" if missing else "all present"),
        Check("schema_no_new_columns", "*", not added, "warning", f"new: {added}" if added else "none"),
    ]


def check_day(day: str, rows: list[dict], history: list[int]) -> list[Check]:
    """Row-level and volume checks for one day. `history` = request counts of earlier days (oldest first)."""
    n = len(rows)
    keys = [r.get("unique_key", "") for r in rows]
    created = [_ts(r.get("created_date")) for r in rows]
    closed = [_ts(r.get("closed_date")) for r in rows]
    outside = sum(1 for c in created if c is None or c.date().isoformat() != day)
    backwards = sum(1 for a, b in zip(created, closed) if a and b and b < a and not _date_only_same_day(a, b))
    unknown_borough = sum(1 for r in rows if (r.get("borough") or "").upper() not in BOROUGHS)
    dupes = n - len(set(keys))
    checks = [
        Check("not_empty", day, n > 0, "error", f"{n} rows"),
        Check("unique_key_present_and_unique", day, dupes == 0 and all(keys), "error", f"{dupes} duplicates"),
        Check("created_date_in_day", day, outside == 0, "error", f"{outside} rows outside {day} or unparsable"),
        Check("closed_not_before_created", day, backwards <= 0.01 * max(n, 1), "error",
              f"{backwards} rows ({backwards / max(n, 1):.2%}); limit 1%"),
        Check("borough_known", day, unknown_borough <= 0.02 * max(n, 1), "warning",
              f"{unknown_borough} rows ({unknown_borough / max(n, 1):.2%}); limit 2%"),
    ]
    if len(history) >= 7:
        median = statistics.median(history[-28:])
        ok = 0.5 * median <= n <= 2.0 * median
        checks.append(Check("volume_vs_trailing_median", day, ok, "warning",
                            f"{n} vs median {median:.0f} of last {min(len(history), 28)} days; allowed 0.5x-2x"))
    return checks


# ---------- aggregate + load ----------

def aggregate(day: str, rows: Iterable[dict]) -> list[dict]:
    counts: Counter = Counter()
    fast: Counter = Counter()
    for r in rows:
        key = (r.get("agency") or "", r.get("complaint_type") or "", (r.get("borough") or "").upper())
        counts[key] += 1
        a, b = _ts(r.get("created_date")), _ts(r.get("closed_date"))
        if a and b and (timedelta(0) <= b - a <= timedelta(hours=24) or _date_only_same_day(a, b)):
            fast[key] += 1
    return [{"day": day, "agency": k[0], "complaint_type": k[1], "borough": k[2], "requests": v,
             "closed_24h": fast[k]} for k, v in sorted(counts.items())]


def days_between(first: str, last: str) -> list[str]:
    a, b = date.fromisoformat(first), date.fromisoformat(last)
    if b < a:
        raise ValueError(f"last day {last} is before first day {first}")
    return [(a + timedelta(days=i)).isoformat() for i in range((b - a).days + 1)]


def prior_totals(engine: Engine, before: str) -> list[int]:
    """Daily request totals for the 28 calendar days before `before` (a gap stays a gap, not older data)."""
    since = (date.fromisoformat(before) - timedelta(days=28)).isoformat()
    c = db.daily_counts.c
    q = (select(c.day, func.sum(c.requests)).where(c.day < before, c.day >= since)
         .group_by(c.day).order_by(c.day))
    with engine.connect() as conn:
        return [int(r[1]) for r in conn.execute(q)]


def run(engine: Engine, days: list[str], fetch: Fetcher, schema: Callable[[], list[str]] | None = None) -> dict:
    """Fetch, check and load `days`. All-or-nothing: an error check means no day in the window is written.

    Once the run row exists, any failure (network, database, interrupt) marks it failed before re-raising,
    and a successful load commits the data and the "ok" status in the same transaction."""
    db.metadata.create_all(engine)
    with engine.begin() as conn:
        run_id = conn.execute(insert(db.pipeline_runs).values(
            started_at=datetime.now(timezone.utc), first_day=days[0], last_day=days[-1],
            status="running")).inserted_primary_key[0]

    checks: list[Check] = []
    try:
        if schema is not None:
            checks += check_schema(schema())
        history = prior_totals(engine, days[0])
        batches = []
        for day in days:
            rows = fetch(day)
            checks += check_day(day, rows, history)
            history.append(len(rows))
            batches.append((day, aggregate(day, rows), len(rows)))

        errors = [c for c in checks if not c.ok and c.severity == "error"]
        total = sum(n for _, _, n in batches)
        if errors:
            msg = f"{len(errors)} error check(s) failed; nothing loaded"
            with engine.begin() as conn:
                _finish(conn, run_id, "failed", total, checks, msg)
            return {"run_id": run_id, "status": "failed", "rows": total, "message": msg,
                    "checks": [asdict(c) for c in checks]}

        warnings = [c for c in checks if not c.ok]
        msg = f"loaded {len(days)} day(s), {total} rows" + (f", {len(warnings)} warning(s)" if warnings else "")
        with engine.begin() as conn:  # replace the window's days and mark the run ok, atomically
            conn.execute(delete(db.daily_counts).where(db.daily_counts.c.day.in_(days)))
            for _, agg, _ in batches:
                if agg:
                    conn.execute(insert(db.daily_counts), agg)
            _finish(conn, run_id, "ok", total, checks, msg)
        return {"run_id": run_id, "status": "ok", "rows": total, "message": msg,
                "checks": [asdict(c) for c in checks]}
    except BaseException as exc:
        # The public run log gets only the error class; the full error goes to the job log via main().
        try:
            with engine.begin() as conn:
                _finish(conn, run_id, "failed", None, checks, f"crashed: {type(exc).__name__}")
        except Exception:
            pass  # the database itself may be what failed; never mask the original error
        raise


def _finish(conn, run_id: int, status: str, rows: int | None, checks: list[Check], message: str) -> None:
    conn.execute(update(db.pipeline_runs).where(db.pipeline_runs.c.id == run_id).values(
        finished_at=datetime.now(timezone.utc), status=status, rows=rows, message=message,
        checks=json.dumps([asdict(c) for c in checks])))


# ---------- CLI ----------

def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser(prog="python -m app.pipeline", description=__doc__.split("\n")[0])
    p.add_argument("--report", help="write the run result as JSON to this path")
    sub = p.add_subparsers(dest="cmd", required=True)
    n = sub.add_parser("nightly", help="re-pull the trailing window ending `lag` days ago")
    n.add_argument("--lag", type=int, default=2)
    n.add_argument("--window", type=int, default=28)
    b = sub.add_parser("backfill", help="pull an explicit inclusive day range")
    b.add_argument("first")
    b.add_argument("last")
    f = sub.add_parser("file", help="load one local CSV as one day")
    f.add_argument("day")
    f.add_argument("path")
    args = p.parse_args(argv)

    engine = db.make_engine()
    try:
        if args.cmd == "file":
            rows = read_file(args.path)
            result = run(engine, [args.day], lambda _d: rows)
        else:
            if args.cmd == "nightly":
                last = date.today() - timedelta(days=args.lag)
                days = days_between((last - timedelta(days=args.window - 1)).isoformat(), last.isoformat())
            else:
                days = days_between(args.first, args.last)
            result = run(engine, days, fetch_day, schema=fetch_schema)
    except Exception as exc:
        print(f"pipeline crashed: {exc!r}", file=sys.stderr)
        return 2

    if args.report:
        with open(args.report, "w", encoding="utf-8") as fh:
            json.dump(result, fh, indent=2)
    for c in result["checks"]:
        if not c["ok"]:
            print(f"[{c['severity']}] {c['day']} {c['name']}: {c['detail']}")
    print(f"{result['status']}: {result['message']}")
    return 0 if result["status"] == "ok" else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

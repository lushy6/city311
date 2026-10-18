from __future__ import annotations

import pytest

from app.loader import ReportError, load_report, parse_report
from conftest import SAMPLE_REPORT, count


def test_parse_sample_report():
    r = parse_report(SAMPLE_REPORT)
    assert (r.rows, r.bad_rows) == (1000, 3)
    assert [b["borough"] for b in r.boroughs] == ["BROOKLYN", "BRONX", "Unspecified"]
    assert r.boroughs[0]["median_close_hours"] == pytest.approx(6.809)
    assert r.boroughs[2]["median_close_hours"] is None  # "NA" -> NULL
    assert len(r.agencies) == 2 and len(r.complaints) == 4 and len(r.months) == 2


def test_names_containing_tabs_are_split_from_the_right():
    r = parse_report("rows\t1\nbad_rows\t0\ncomplaint_type\tweird\tname\t42\n")
    assert r.complaints == [{"complaint_type": "weird\tname", "requests": 42}]


@pytest.mark.parametrize("text, message", [
    ("rows\t1\n", "missing"),                                    # no bad_rows
    ("rows\tx\nbad_rows\t0\n", "expected an integer"),
    ("rows\t1\nbad_rows\t0\nmystery\t1\n", "unknown record type"),
    ("rows\t1\nbad_rows\t0\nborough\tA\t1\n", "borough needs"),
    ("rows\t1\nbad_rows\t0\nagency\tonlyname\n", "needs a name and a count"),
])
def test_malformed_reports_are_rejected_with_a_reason(text, message):
    with pytest.raises(ReportError, match=message):
        parse_report(text)


def test_load_is_idempotent(engine):
    report = parse_report(SAMPLE_REPORT)
    load_report(engine, report, source="a.tsv")
    load_report(engine, report, source="a.tsv")
    assert count(engine, "complaint_counts") == 4  # replaced, not duplicated
    assert count(engine, "month_counts") == 2
    assert count(engine, "run_meta") == 2           # one history row per load


def test_failed_load_leaves_previous_data_untouched(engine):
    load_report(engine, parse_report(SAMPLE_REPORT), source="good.tsv")
    bad = parse_report(SAMPLE_REPORT)
    bad.agencies.append({"agency": "NYPD", "requests": 1})  # duplicate primary key -> insert fails
    with pytest.raises(Exception):
        load_report(engine, bad, source="bad.tsv")
    assert count(engine, "agency_counts") == 2  # the earlier load is still intact
    assert count(engine, "run_meta") == 1

import json

import pytest

from fastapi.testclient import TestClient
from sqlalchemy import select

from app import db, pipeline
from app.main import create_app
from conftest import count


def row(key, created, closed="", agency="NYPD", ctype="Illegal Parking", borough="BROOKLYN"):
    return {"unique_key": str(key), "created_date": created, "closed_date": closed, "agency": agency,
            "complaint_type": ctype, "borough": borough}


def good_day(day, n=3):
    return [row(f"{day}-{i}", f"{day}T08:0{i}:00.000", f"{day}T09:00:00.000") for i in range(n)]


def test_aggregate_counts_closed_within_24h():
    rows = [row(1, "2026-10-01T08:00:00.000", "2026-10-01T10:00:00.000"),
            row(2, "2026-10-01T08:00:00.000", "2026-10-03T10:00:00.000"),
            row(3, "2026-10-01T08:00:00.000", ""),
            row(4, "2026-10-01T09:00:00.000", "2026-10-01T09:30:00.000", agency="HPD", ctype="HEAT/HOT WATER")]
    agg = {(a["agency"], a["complaint_type"]): (a["requests"], a["closed_24h"])
           for a in pipeline.aggregate("2026-10-01", rows)}
    assert agg == {("NYPD", "Illegal Parking"): (3, 1), ("HPD", "HEAT/HOT WATER"): (1, 1)}


def test_schema_drift_missing_is_error_new_is_warning():
    header = [c for c in pipeline.EXPECTED_SCHEMA if c != "borough"] + ["brand_new_field"]
    checks = {c.name: c for c in pipeline.check_schema(header)}
    assert not checks["schema_columns_present"].ok and checks["schema_columns_present"].severity == "error"
    assert not checks["schema_no_new_columns"].ok and checks["schema_no_new_columns"].severity == "warning"
    assert all(c.ok for c in pipeline.check_schema(list(pipeline.EXPECTED_SCHEMA)))


def test_day_checks_catch_duplicates_wrong_day_and_backwards_closes():
    rows = good_day("2026-10-01") + [row("2026-10-01-0", "2026-10-02T01:00:00.000"),
                                     row("x", "2026-10-01T10:00:00.000", "2026-10-01T09:00:00.000")]
    failed = {c.name for c in pipeline.check_day("2026-10-01", rows, history=[]) if not c.ok}
    assert failed == {"unique_key_present_and_unique", "created_date_in_day", "closed_not_before_created"}


def test_date_only_close_on_the_same_day_is_not_backwards():
    """The feed stamps some closures with the date only (midnight), mostly HPD."""
    same_day = [row(str(i), "2026-11-30T21:16:11", "2026-11-30T00:00:00") for i in range(3)]
    checks = {c.name: c for c in pipeline.check_day("2026-11-30", same_day, [])}
    assert checks["closed_not_before_created"].ok
    assert pipeline.aggregate("2026-11-30", same_day)[0]["closed_24h"] == 3

    day_before = [row("1", "2026-11-30T21:16:11", "2026-11-29T00:00:00")]
    checks = {c.name: c for c in pipeline.check_day("2026-11-30", day_before, [])}
    assert not checks["closed_not_before_created"].ok
    assert pipeline.aggregate("2026-11-30", day_before)[0]["closed_24h"] == 0


def test_volume_check_needs_history_and_flags_spikes():
    rows = good_day("2026-10-08", n=30)
    names = lambda h: {c.name: c.ok for c in pipeline.check_day("2026-10-08", rows, h)}
    assert "volume_vs_trailing_median" not in names([10] * 6)      # too little history: skipped
    assert names([30] * 7)["volume_vs_trailing_median"] is True
    assert names([10] * 7)["volume_vs_trailing_median"] is False    # 3x the median


def test_run_loads_window_and_rerun_is_idempotent(engine):
    data = {d: good_day(d) for d in ("2026-10-01", "2026-10-02")}
    days = list(data)
    first = pipeline.run(engine, days, data.__getitem__)
    assert first["status"] == "ok" and first["rows"] == 6
    second = pipeline.run(engine, days, data.__getitem__)
    assert second["status"] == "ok"
    with engine.connect() as conn:
        total = sum(r.requests for r in conn.execute(select(db.daily_counts)))
    assert total == 6  # replaced, not doubled
    assert count(engine, "pipeline_runs") == 2


def test_error_check_blocks_the_whole_window(engine):
    pipeline.run(engine, ["2026-10-01"], lambda d: good_day(d))
    bad = {"2026-10-01": good_day("2026-10-01", n=5), "2026-10-02": []}  # empty day -> error
    result = pipeline.run(engine, list(bad), bad.__getitem__)
    assert result["status"] == "failed"
    with engine.connect() as conn:
        total = sum(r.requests for r in conn.execute(select(db.daily_counts)))
    assert total == 3  # earlier load untouched; the good day in the failed window was not written


def test_crash_is_recorded_then_raised(engine):
    def boom(_day):
        raise OSError("network down")
    try:
        pipeline.run(engine, ["2026-10-01"], boom)
    except OSError:
        pass
    else:
        raise AssertionError("expected the crash to propagate")
    with engine.connect() as conn:
        r = conn.execute(select(db.pipeline_runs)).mappings().one()
    assert r["status"] == "failed" and r["message"] == "crashed: OSError"
    assert "network down" not in r["message"]  # details go to the job log, not the public run log


@pytest.mark.parametrize("where", ["schema", "history", "load"])
def test_failures_outside_the_fetch_loop_mark_the_run_failed(engine, monkeypatch, where):
    def broken(*_args, **_kwargs):
        raise RuntimeError("boom")
    schema = broken if where == "schema" else (lambda: list(pipeline.EXPECTED_SCHEMA))
    if where == "history":
        monkeypatch.setattr(pipeline, "prior_totals", broken)
    if where == "load":
        monkeypatch.setattr(pipeline, "aggregate", lambda day, rows: [{"day": day}])  # violates NOT NULL on insert
    with pytest.raises(Exception):
        pipeline.run(engine, ["2026-10-01"], lambda d: good_day(d), schema=schema)
    with engine.connect() as conn:
        r = conn.execute(select(db.pipeline_runs)).mappings().one()
        loaded = conn.execute(select(db.daily_counts)).fetchall()
    assert r["status"] == "failed" and r["message"].startswith("crashed:")
    assert loaded == []


def test_volume_history_ignores_days_older_than_28(engine):
    old = {f"2026-08-{d:02d}": good_day(f"2026-08-{d:02d}", n=5) for d in range(1, 11)}
    pipeline.run(engine, list(old), old.__getitem__)
    assert pipeline.prior_totals(engine, "2026-10-20") == []           # all older than 28 days
    assert pipeline.prior_totals(engine, "2026-08-11") == [5] * 10


def test_api_exposes_daily_and_runs(engine):
    pipeline.run(engine, ["2026-10-01"], lambda d: good_day(d) + [row("late", f"{d}T10:00:00.000")])
    client = TestClient(create_app(engine))
    daily = client.get("/api/daily").json()
    assert daily == [{"day": "2026-10-01", "requests": 4, "closed_24h": 3, "share_closed_24h": 0.75}]
    runs = client.get("/api/pipeline/runs").json()
    assert runs[0]["status"] == "ok" and runs[0]["failed_checks"] == []


def test_api_is_empty_before_pipeline_ever_ran(engine):
    db.daily_counts.drop(engine)
    db.pipeline_runs.drop(engine)
    client = TestClient(create_app(engine))
    assert client.get("/api/daily").json() == []
    assert client.get("/api/pipeline/runs").json() == []


def test_cli_file_mode_writes_report(tmp_path, monkeypatch, engine):
    csv_path = tmp_path / "day.csv"
    csv_path.write_text("unique_key,created_date,closed_date,agency,complaint_type,borough\n"
                        "1,2026-10-01T08:00:00.000,2026-10-01T09:00:00.000,NYPD,Noise,QUEENS\n", encoding="utf-8")
    monkeypatch.setattr(db, "make_engine", lambda url=None: engine)
    report = tmp_path / "run.json"
    assert pipeline.main(["--report", str(report), "file", "2026-10-01", str(csv_path)]) == 0
    assert json.loads(report.read_text())["status"] == "ok"


def test_dashboard_page_and_assets_are_served(empty_client):
    page = empty_client.get("/")
    assert page.status_code == 200 and "<title>city311 dashboard</title>" in page.text
    for asset in ("/static/dashboard.js", "/static/dashboard.css"):
        assert empty_client.get(asset).status_code == 200

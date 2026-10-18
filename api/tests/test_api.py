from __future__ import annotations


def test_health(client):
    r = client.get("/api/health")
    assert r.status_code == 200 and r.json() == {"status": "ok"}


def test_summary(client):
    body = client.get("/api/summary").json()
    assert body["rows"] == 1000 and body["bad_rows"] == 3 and body["source"] == "sample.tsv"
    assert body["complaint_types"] == 4 and body["agencies"] == 2
    assert "T" in body["loaded_at"]  # ISO timestamp


def test_summary_before_any_load_is_a_clear_404(empty_client):
    r = empty_client.get("/api/summary")
    assert r.status_code == 404 and "loader" in r.json()["detail"]


def test_boroughs_sorted_by_requests_with_null_median(client):
    body = client.get("/api/boroughs").json()
    assert [b["borough"] for b in body] == ["BROOKLYN", "BRONX", "Unspecified"]
    assert body[0]["median_close_hours"] == 6.809
    assert body[2]["median_close_hours"] is None


def test_agencies_and_months(client):
    assert [a["agency"] for a in client.get("/api/agencies").json()] == ["NYPD", "HPD"]
    assert [m["month"] for m in client.get("/api/months").json()] == ["2025-10", "2025-11"]


def test_complaint_types_limit_and_order(client):
    body = client.get("/api/complaint-types", params={"limit": 2}).json()
    assert [c["complaint_type"] for c in body] == ["Illegal Parking", "Noise - Residential"]


def test_complaint_type_filter_is_case_insensitive_substring(client):
    body = client.get("/api/complaint-types", params={"q": "NOISE"}).json()
    assert [c["complaint_type"] for c in body] == ["Noise - Residential"]


def test_filter_treats_like_wildcards_literally(client):
    # "%" and "_" must not act as wildcards: only the one name that really contains them matches.
    assert [c["complaint_type"] for c in client.get("/api/complaint-types", params={"q": "%"}).json()] == ["100% Heat_Wave"]
    assert [c["complaint_type"] for c in client.get("/api/complaint-types", params={"q": "heat_wave"}).json()] == ["100% Heat_Wave"]
    assert client.get("/api/complaint-types", params={"q": "heat%wave"}).json() == []


def test_limit_is_validated(client):
    assert client.get("/api/complaint-types", params={"limit": 0}).status_code == 422
    assert client.get("/api/complaint-types", params={"limit": 501}).status_code == 422
    assert client.get("/api/complaint-types", params={"q": "x" * 101}).status_code == 422

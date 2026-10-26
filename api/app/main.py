"""Read-only JSON API over the loaded 311 aggregates."""

from __future__ import annotations

import json
from typing import Annotated, TypeAlias

from pathlib import Path

from fastapi import Depends, FastAPI, HTTPException, Query, Request
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles
from sqlalchemy import func, inspect, select
from sqlalchemy.engine import Engine

from app import db

STATIC_DIR = Path(__file__).resolve().parent / "static"


def get_engine(request: Request) -> Engine:
    if request.app.state.engine is None:  # created lazily so importing the module never connects
        request.app.state.engine = db.make_engine()
    return request.app.state.engine


# Module level on purpose: with `from __future__ import annotations` FastAPI resolves annotation
# strings against module globals, so this alias cannot live inside create_app.
Eng: TypeAlias = Annotated[Engine, Depends(get_engine)]


def create_app(engine: Engine | None = None) -> FastAPI:
    app = FastAPI(title="city311 API", version="0.1.0",
                  description="Aggregates of NYC 311 service requests computed by the C++ scan tool.")
    app.state.engine = engine
    app.mount("/static", StaticFiles(directory=STATIC_DIR), name="static")

    @app.get("/", include_in_schema=False)
    def dashboard() -> FileResponse:
        return FileResponse(STATIC_DIR / "index.html")

    @app.get("/api/health")
    def health(engine: Eng) -> dict:
        with engine.connect() as conn:
            conn.execute(select(1))
        return {"status": "ok"}

    @app.get("/api/summary")
    def summary(engine: Eng) -> dict:
        with engine.connect() as conn:
            latest = conn.execute(select(db.run_meta).order_by(db.run_meta.c.id.desc()).limit(1)).mappings().first()
            if latest is None:
                raise HTTPException(status_code=404, detail="no data loaded yet; run the loader")
            return {
                "rows": latest["rows"], "bad_rows": latest["bad_rows"], "source": latest["source"],
                "loaded_at": latest["loaded_at"].isoformat(),
                "complaint_types": conn.execute(select(func.count()).select_from(db.complaint_counts)).scalar_one(),
                "agencies": conn.execute(select(func.count()).select_from(db.agency_counts)).scalar_one(),
            }

    @app.get("/api/boroughs")
    def boroughs(engine: Eng) -> list[dict]:
        q = select(db.borough_stats).order_by(db.borough_stats.c.requests.desc(), db.borough_stats.c.borough)
        with engine.connect() as conn:
            return [dict(r) for r in conn.execute(q).mappings()]

    @app.get("/api/agencies")
    def agencies(engine: Eng) -> list[dict]:
        q = select(db.agency_counts).order_by(db.agency_counts.c.requests.desc(), db.agency_counts.c.agency)
        with engine.connect() as conn:
            return [dict(r) for r in conn.execute(q).mappings()]

    @app.get("/api/complaint-types")
    def complaint_types(
        engine: Eng,
        limit: Annotated[int, Query(ge=1, le=500)] = 20,
        q: Annotated[str | None, Query(max_length=100, description="case-insensitive substring filter")] = None,
    ) -> list[dict]:
        stmt = select(db.complaint_counts)
        if q:
            # Escape LIKE wildcards so user input is matched literally.
            escaped = q.lower().replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_")
            stmt = stmt.where(func.lower(db.complaint_counts.c.complaint_type).like(f"%{escaped}%", escape="\\"))
        stmt = stmt.order_by(db.complaint_counts.c.requests.desc(), db.complaint_counts.c.complaint_type).limit(limit)
        with engine.connect() as conn:
            return [dict(r) for r in conn.execute(stmt).mappings()]

    @app.get("/api/months")
    def months(engine: Eng) -> list[dict]:
        q = select(db.month_counts).order_by(db.month_counts.c.month)
        with engine.connect() as conn:
            return [dict(r) for r in conn.execute(q).mappings()]

    @app.get("/api/daily")
    def daily(
        engine: Eng,
        days: Annotated[int, Query(ge=1, le=366, description="most recent N loaded days")] = 28,
    ) -> list[dict]:
        """Requests per day and share closed within 24 h, from the nightly pipeline."""
        c = db.daily_counts.c
        recent = select(c.day).distinct().order_by(c.day.desc()).limit(days).subquery()
        q = (select(c.day, func.sum(c.requests).label("requests"), func.sum(c.closed_24h).label("closed_24h"))
             .where(c.day.in_(select(recent.c.day))).group_by(c.day).order_by(c.day))
        with engine.connect() as conn:
            if not inspect(conn).has_table("daily_counts"):  # pipeline has never run
                return []
            return [{"day": r.day, "requests": int(r.requests), "closed_24h": int(r.closed_24h),
                     "share_closed_24h": round(int(r.closed_24h) / int(r.requests), 4) if r.requests else None}
                    for r in conn.execute(q)]

    @app.get("/api/pipeline/runs")
    def pipeline_runs(engine: Eng, limit: Annotated[int, Query(ge=1, le=100)] = 10) -> list[dict]:
        """Latest pipeline runs, newest first, including failed ones and the checks that failed."""
        q = select(db.pipeline_runs).order_by(db.pipeline_runs.c.id.desc()).limit(limit)
        with engine.connect() as conn:
            if not inspect(conn).has_table("pipeline_runs"):
                return []
            out = []
            for r in conn.execute(q).mappings():
                checks = json.loads(r["checks"]) if r["checks"] else []
                out.append({**{k: r[k] for k in ("id", "first_day", "last_day", "status", "rows", "message")},
                            "started_at": r["started_at"].isoformat(),
                            "finished_at": r["finished_at"].isoformat() if r["finished_at"] else None,
                            "failed_checks": [ch for ch in checks if not ch["ok"]]})
            return out

    return app


app = create_app()

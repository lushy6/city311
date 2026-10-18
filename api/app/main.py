"""Read-only JSON API over the loaded 311 aggregates."""

from __future__ import annotations

from typing import Annotated, TypeAlias

from fastapi import Depends, FastAPI, HTTPException, Query, Request
from sqlalchemy import func, select
from sqlalchemy.engine import Engine

from app import db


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

    return app


app = create_app()

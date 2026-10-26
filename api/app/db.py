"""Database schema and engine helpers (SQLAlchemy Core; runs on PostgreSQL and SQLite)."""

from __future__ import annotations

import os

from sqlalchemy import (BigInteger, Column, DateTime, Float, Index, Integer, MetaData, String, Table,
                        create_engine)
from sqlalchemy.engine import Engine

metadata = MetaData()

# One row per load: what was loaded and when.
run_meta = Table(
    "run_meta", metadata,
    Column("id", Integer, primary_key=True, autoincrement=True),
    Column("loaded_at", DateTime(timezone=True), nullable=False),
    Column("rows", BigInteger, nullable=False),
    Column("bad_rows", BigInteger, nullable=False),
    Column("source", String, nullable=False),
)

borough_stats = Table(
    "borough_stats", metadata,
    Column("borough", String, primary_key=True),
    Column("requests", BigInteger, nullable=False),
    Column("closed", BigInteger, nullable=False),
    Column("median_close_hours", Float, nullable=True),  # NULL when no request has a valid close time
)

agency_counts = Table(
    "agency_counts", metadata,
    Column("agency", String, primary_key=True),
    Column("requests", BigInteger, nullable=False),
)

complaint_counts = Table(
    "complaint_counts", metadata,
    Column("complaint_type", String, primary_key=True),
    Column("requests", BigInteger, nullable=False),
)
Index("ix_complaint_counts_requests", complaint_counts.c.requests.desc())

month_counts = Table(
    "month_counts", metadata,
    Column("month", String(7), primary_key=True),  # 'YYYY-MM'
    Column("requests", BigInteger, nullable=False),
)


# Written by the nightly pipeline (app.pipeline): one row per day x agency x complaint type x borough.
daily_counts = Table(
    "daily_counts", metadata,
    Column("day", String(10), primary_key=True),  # 'YYYY-MM-DD', the day the request was created
    Column("agency", String, primary_key=True),
    Column("complaint_type", String, primary_key=True),
    Column("borough", String, primary_key=True),
    Column("requests", BigInteger, nullable=False),
    Column("closed_24h", BigInteger, nullable=False),
)

# One row per pipeline run, including failed ones, so a gap or a failure is visible from the API.
pipeline_runs = Table(
    "pipeline_runs", metadata,
    Column("id", Integer, primary_key=True, autoincrement=True),
    Column("started_at", DateTime(timezone=True), nullable=False),
    Column("finished_at", DateTime(timezone=True), nullable=True),
    Column("first_day", String(10), nullable=False),
    Column("last_day", String(10), nullable=False),
    Column("status", String(16), nullable=False),  # running | ok | failed
    Column("rows", BigInteger, nullable=True),
    Column("checks", String, nullable=True),  # JSON list of check results
    Column("message", String, nullable=True),
)


def database_url() -> str:
    return os.environ.get("DATABASE_URL", "sqlite:///city311.db")


def make_engine(url: str | None = None) -> Engine:
    url = url or database_url()
    # Accept the common "postgresql://" form while using the psycopg 3 driver.
    if url.startswith("postgresql://"):
        url = "postgresql+psycopg://" + url[len("postgresql://"):]
    return create_engine(url, pool_pre_ping=True)

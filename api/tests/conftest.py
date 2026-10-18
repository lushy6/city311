"""Tests run on SQLite by default and on any database via TEST_DATABASE_URL (CI uses PostgreSQL)."""

from __future__ import annotations

import os
import sys
from pathlib import Path

import pytest
from fastapi.testclient import TestClient
from sqlalchemy import text

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from app import db  # noqa: E402
from app.loader import load_report, parse_report  # noqa: E402
from app.main import create_app  # noqa: E402

SAMPLE_REPORT = """rows\t1000
bad_rows\t3
borough\tBROOKLYN\t400\t390\t6.809
borough\tBRONX\t300\t295\t3.373
borough\tUnspecified\t5\t0\tNA
agency\tNYPD\t500
agency\tHPD\t300
complaint_type\tIllegal Parking\t250
complaint_type\tNoise - Residential\t200
complaint_type\tHEAT/HOT WATER\t150
complaint_type\t100% Heat_Wave\t7
month\t2025-10\t400
month\t2025-11\t600
"""


@pytest.fixture()
def engine(tmp_path):
    url = os.environ.get("TEST_DATABASE_URL") or f"sqlite:///{tmp_path / 'test.db'}"
    eng = db.make_engine(url)
    db.metadata.drop_all(eng)
    db.metadata.create_all(eng)
    yield eng
    db.metadata.drop_all(eng)
    eng.dispose()


@pytest.fixture()
def loaded_engine(engine):
    load_report(engine, parse_report(SAMPLE_REPORT), source="sample.tsv")
    return engine


@pytest.fixture()
def client(loaded_engine):
    return TestClient(create_app(loaded_engine))


@pytest.fixture()
def empty_client(engine):
    return TestClient(create_app(engine))


def count(engine, table) -> int:
    with engine.connect() as conn:
        return conn.execute(text(f"select count(*) from {table}")).scalar_one()

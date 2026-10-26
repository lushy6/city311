"""Features and label for "will this 311 request be closed within 24 hours?".

Only fields that exist at the moment a request is filed are allowed as features. Anything written later
(status, closed_date, resolution_*, due_date) is listed in LEAKY and a test checks it never becomes a feature.
"""

from __future__ import annotations

import pandas as pd
import pyarrow as pa
import pyarrow.csv as pacsv

CATEGORICAL = [
    "agency",
    "complaint_type",
    "descriptor",
    "location_type",
    "incident_zip",
    "address_type",
    "open_data_channel_type",
    "community_board",
    "borough",
]
NUMERIC = ["hour", "dayofweek", "is_weekend", "midnight_stamp", "latitude", "longitude"]
FEATURES = CATEGORICAL + NUMERIC

# Known only after the request is worked or closed. Never use these as inputs.
LEAKY = {
    "closed_date",
    "status",
    "resolution_description",
    "resolution_action_updated_date",
    "due_date",
    "unique_key",
}

RAW_COLUMNS = ["created_date", "closed_date", "latitude", "longitude"] + CATEGORICAL
HORIZON_HOURS = 24.0
TS = "%Y-%m-%dT%H:%M:%S"


def read_raw(path: str) -> pd.DataFrame:
    """Read one monthly CSV, only the needed columns, all as strings (same reader rules as analysis/findings.py)."""
    t = pacsv.read_csv(
        path,
        parse_options=pacsv.ParseOptions(newlines_in_values=True, invalid_row_handler=lambda _r: "skip"),
        convert_options=pacsv.ConvertOptions(
            include_columns=RAW_COLUMNS,
            column_types={c: pa.string() for c in RAW_COLUMNS},
            strings_can_be_null=True,
        ),
    )
    return t.to_pandas()


def build(raw: pd.DataFrame) -> pd.DataFrame:
    """Turn raw string columns into model features plus the label.

    Row rules: created_date must parse; closed_date must be empty or not earlier than created_date.
    Label: closed within HORIZON_HOURS. Still-open requests count as not closed in time, which is safe because
    every file was downloaded weeks after its last request was created.
    """
    created = pd.to_datetime(raw["created_date"].str.slice(0, 19), format=TS, errors="coerce")
    closed = pd.to_datetime(raw["closed_date"].str.slice(0, 19), format=TS, errors="coerce")
    hours = (closed - created).dt.total_seconds() / 3600.0

    keep = created.notna() & ~(hours < 0)
    out = pd.DataFrame(index=raw.index[keep])
    for c in CATEGORICAL:
        out[c] = raw.loc[keep, c].fillna("").str.strip().str.upper()
    c = created[keep]
    out["created"] = c
    out["hour"] = c.dt.hour.astype("int8")
    out["dayofweek"] = c.dt.dayofweek.astype("int8")
    out["is_weekend"] = (c.dt.dayofweek >= 5).astype("int8")
    # A created time of exactly 00:00:00 usually means the agency logged a date, not a time.
    out["midnight_stamp"] = ((c.dt.hour == 0) & (c.dt.minute == 0) & (c.dt.second == 0)).astype("int8")
    out["latitude"] = pd.to_numeric(raw.loc[keep, "latitude"], errors="coerce").astype("float32")
    out["longitude"] = pd.to_numeric(raw.loc[keep, "longitude"], errors="coerce").astype("float32")
    h = hours[keep]
    out["hours"] = h.astype("float32")
    out["label"] = (h.notna() & (h <= HORIZON_HOURS)).astype("int8")
    return out.reset_index(drop=True)

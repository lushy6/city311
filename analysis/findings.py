"""Check whether borough differences in time-to-close are explained by complaint mix.

Run after downloading the data:  python analysis/findings.py data/raw/*.csv
Reads only the columns it needs, applies the same row rules as `scan` (valid timestamps, closed >= created).
"""

from __future__ import annotations

import sys

import pandas as pd
import pyarrow as pa
import pyarrow.csv as pacsv

COLS = ["created_date", "closed_date", "agency", "complaint_type", "borough"]
BOROUGHS = ["BRONX", "BROOKLYN", "MANHATTAN", "QUEENS", "STATEN ISLAND"]
TS = "%Y-%m-%dT%H:%M:%S"


def load(files: list[str]) -> pd.DataFrame:
    frames = []
    for f in files:
        t = pacsv.read_csv(
            f,
            parse_options=pacsv.ParseOptions(newlines_in_values=True, invalid_row_handler=lambda _r: "skip"),
            convert_options=pacsv.ConvertOptions(include_columns=COLS, column_types={c: pa.string() for c in COLS},
                                                 strings_can_be_null=False))
        frames.append(t.to_pandas())
    df = pd.concat(frames, ignore_index=True)
    created = pd.to_datetime(df.created_date.str.slice(0, 19), format=TS, errors="coerce")
    closed = pd.to_datetime(df.closed_date.str.slice(0, 19), format=TS, errors="coerce")
    df["hours"] = (closed - created).dt.total_seconds() / 3600.0
    df.loc[~(df.hours >= 0), "hours"] = float("nan")
    return df[df.borough.isin(BOROUGHS)]


def median_by(df: pd.DataFrame, by) -> pd.Series:
    return df.groupby(by)["hours"].median()


def main(files: list[str]) -> None:
    df = load(files)
    print(f"requests in the five boroughs: {len(df):,}\n")

    print("Median hours to close, all complaint types:")
    print(median_by(df, "borough").round(2).to_string(), "\n")

    print("Median hours to close by agency (agencies with >= 50,000 requests):")
    big = df.groupby("agency").size()
    big = big[big >= 50_000].index
    print(median_by(df[df.agency.isin(big)], "agency").sort_values().round(2).to_string(), "\n")

    top = df.complaint_type.value_counts().head(5).index.tolist()
    print("Median hours to close within the five most common complaint types, by borough:")
    sub = df[df.complaint_type.isin(top)]
    table = sub.groupby(["complaint_type", "borough"])["hours"].median().unstack().round(2)
    print(table.loc[top].to_string(), "\n")

    print("Share of each borough's requests that are 'Illegal Parking' (NYPD, closes fast):")
    share = df.assign(parking=df.complaint_type.eq("Illegal Parking")).groupby("borough")["parking"].mean() * 100
    print(share.round(1).to_string(), "\n")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    main(sys.argv[1:])

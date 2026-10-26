"""Build the modelling table once: python model/prepare.py data/raw/*.csv  ->  data/model_table.parquet"""

from __future__ import annotations

import sys
import time

import pandas as pd

from features import build, read_raw

OUT = "data/model_table.parquet"


def main(files: list[str]) -> None:
    t0 = time.perf_counter()
    parts = []
    for f in sorted(files):
        raw = read_raw(f)
        part = build(raw)
        print(f"{f}: {len(raw):,} raw rows -> {len(part):,} kept")
        parts.append(part)
    df = pd.concat(parts, ignore_index=True)
    df.to_parquet(OUT, index=False)
    print(f"wrote {OUT}: {len(df):,} rows, {df.label.mean():.3f} closed within 24 h, {time.perf_counter() - t0:.0f} s")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: python model/prepare.py data/raw/*.csv")
    main(sys.argv[1:])

import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from features import CATEGORICAL, FEATURES, LEAKY, build  # noqa: E402
from train import Lookup, day_bootstrap, encode, fit_vocab  # noqa: E402


def raw(created, closed, **extra):
    row = {c: "X" for c in CATEGORICAL} | {"created_date": created, "closed_date": closed,
                                           "latitude": "40.7", "longitude": "-73.9"} | extra
    return row


def test_no_leaky_column_is_a_feature():
    assert not set(FEATURES) & LEAKY


def test_label_and_row_rules():
    df = build(pd.DataFrame([
        raw("2026-01-05T08:00:00.000", "2026-01-05T10:00:00.000"),   # 2 h -> 1
        raw("2026-01-05T08:00:00.000", "2026-01-06T08:00:00.000"),   # exactly 24 h -> 1
        raw("2026-01-05T08:00:00.000", "2026-01-06T08:00:01.000"),   # just over -> 0
        raw("2026-01-05T08:00:00.000", None),                        # still open -> 0
        raw("2026-01-05T08:00:00.000", "2026-01-04T08:00:00.000"),   # closed before created -> dropped
        raw("not a date", "2026-01-05T10:00:00.000"),                # bad created -> dropped
    ]))
    assert df.label.tolist() == [1, 1, 0, 0]


def test_time_features():
    df = build(pd.DataFrame([raw("2026-01-10T00:00:00.000", None), raw("2026-01-12T15:30:00.000", None)]))
    assert df.is_weekend.tolist() == [1, 0]          # 2026-01-10 is a Saturday
    assert df.midnight_stamp.tolist() == [1, 0]
    assert df.hour.tolist() == [0, 15]


def test_unseen_and_rare_categories_share_the_other_code():
    train = pd.DataFrame({c: ["A"] * 60 + ["B"] * 3 for c in CATEGORICAL})
    for c in ("hour", "dayofweek", "is_weekend", "midnight_stamp", "latitude", "longitude"):
        train[c] = 0
    vocab = fit_vocab(train)
    test = train.iloc[[0, 60]].copy()
    test.loc[test.index[1], "agency"] = "NEVER SEEN"
    X = encode(test, vocab)
    assert X.agency.tolist() == [0, 1]           # "A" kept, unseen -> other
    assert X.complaint_type.tolist() == [0, 1]   # "B" has < 50 rows -> other


def test_lookup_shrinks_small_groups_toward_parent():
    df = pd.DataFrame({"agency": ["A"] * 100 + ["B"] * 2, "complaint_type": ["x"] * 100 + ["y"] * 2})
    y = pd.Series([1] * 50 + [0] * 50 + [1, 1])
    m = Lookup(["agency", "complaint_type"], m=20).fit(df, y)
    p = m.predict(pd.DataFrame({"agency": ["A", "B", "C"], "complaint_type": ["x", "y", "z"]}))
    base = 52 / 102
    assert p[0] == pytest.approx((50 + 20 * ((50 + 20 * base) / 120)) / 120)
    assert base < p[1] < 1.0                     # 2 of 2 closed, but pulled toward the base rate
    assert p[2] == pytest.approx(base)           # unseen group -> base rate


def test_day_bootstrap_interval_contains_mean_and_is_ordered():
    rng = np.random.default_rng(0)
    days = np.repeat(np.arange(30), 100)
    diff = rng.normal(-0.01, 0.05, size=len(days))
    lo, hi = day_bootstrap(days, diff, n_boot=500)
    assert lo < diff.mean() < hi

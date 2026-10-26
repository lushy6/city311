"""Train and evaluate "closed within 24 h" models on a time split.

    python model/train.py            (needs data/model_table.parquet from prepare.py)

Protocol
- Tune:  train on created 2025-10..2026-06, score on 2026-07 (validation). Pick each model's settings here.
- Test:  refit every model with its chosen settings on 2025-10..2026-07, score once on 2026-08..2026-09.
- Uncertainty: block bootstrap over test days (requests on the same day share backlogs and weather).
Writes model/results.json and model/calibration.png.
"""

from __future__ import annotations

import hashlib
import json
import subprocess
import time
from pathlib import Path

import numpy as np
import pandas as pd
from scipy import sparse
from sklearn.ensemble import HistGradientBoostingClassifier
from sklearn.linear_model import LogisticRegression
from sklearn.metrics import brier_score_loss, log_loss, roc_auc_score

from features import CATEGORICAL, FEATURES, LEAKY, NUMERIC

TABLE = Path("data/model_table.parquet")
OUT_DIR = Path("model")
SEED = 311
VAL_START, TEST_START = pd.Timestamp("2026-07-01"), pd.Timestamp("2026-08-01")
# A request created on the last day before a window has its 24 h label only once that window has started,
# so training stops one day early: every label used for fitting is known before the first scored request.
LABEL_GAP = pd.Timedelta(days=1)
MAX_CATS = 250  # HistGradientBoosting needs < 255 categories per feature; the rest share one "other" code
MIN_COUNT = 50
LR_SAMPLE = 1_000_000
EPS = 1e-6

assert not (set(FEATURES) & LEAKY), "a leaky column is listed as a feature"


# ---------- encoding ----------

def fit_vocab(train: pd.DataFrame) -> dict[str, dict[str, int]]:
    vocab = {}
    for c in CATEGORICAL:
        counts = train[c].value_counts()
        keep = counts[counts >= MIN_COUNT].index[:MAX_CATS]
        vocab[c] = {v: i for i, v in enumerate(keep)}
    return vocab


def encode(df: pd.DataFrame, vocab: dict[str, dict[str, int]]) -> pd.DataFrame:
    X = pd.DataFrame(index=df.index)
    for c in CATEGORICAL:
        other = len(vocab[c])
        X[c] = df[c].map(vocab[c]).fillna(other).astype("int16")
    for c in NUMERIC:
        X[c] = df[c].astype("float32")
    return X


def one_hot(X: pd.DataFrame, vocab: dict[str, dict[str, int]]) -> sparse.csr_matrix:
    """Sparse one-hot of the categoricals plus hour and weekday (lat/lon left out: not linear in the outcome)."""
    blocks = []
    for c, width in [(c, len(vocab[c]) + 1) for c in CATEGORICAL] + [("hour", 24), ("dayofweek", 7)]:
        codes = X[c].to_numpy().astype(np.int64)
        blocks.append(sparse.csr_matrix((np.ones(len(codes), dtype=np.float32), (np.arange(len(codes)), codes)),
                                        shape=(len(codes), width)))
    blocks.append(sparse.csr_matrix(X[["midnight_stamp"]].to_numpy(dtype=np.float32)))
    return sparse.hstack(blocks, format="csr")


# ---------- models ----------

class Constant:
    name = "constant (training rate)"

    def fit(self, df, y):
        self.p = float(y.mean())
        return self

    def predict(self, df):
        return np.full(len(df), self.p)


class Lookup:
    """Historical rate per (agency, complaint_type, descriptor), shrunk toward the parent group when counts are small.

    This is the baseline a city analyst would build first: "how often did requests like this close within a day?"
    """

    def __init__(self, keys: list[str], m: float = 20.0):
        self.keys, self.m = keys, m
        self.name = "lookup rate by " + " > ".join(keys)

    def fit(self, df, y):
        d = df[self.keys].assign(y=y.to_numpy())
        self.base = float(y.mean())
        self.tables = []
        for k in range(1, len(self.keys) + 1):
            g = d.groupby(self.keys[:k], observed=True)["y"].agg(["sum", "count"])
            self.tables.append(g)
        return self

    def predict(self, df):
        p = pd.Series(self.base, index=df.index)
        for k, g in enumerate(self.tables, start=1):
            stats = df[self.keys[:k]].merge(g, left_on=self.keys[:k], right_index=True, how="left")
            s, n = stats["sum"].fillna(0).to_numpy(), stats["count"].fillna(0).to_numpy()
            p = pd.Series((s + self.m * p.to_numpy()) / (n + self.m), index=df.index)
        return p.to_numpy()


class Logistic:
    def __init__(self, C: float, vocab):
        self.C, self.vocab = C, vocab
        self.name = f"logistic regression (one-hot, C={C:g})"

    def fit(self, X, y):
        rng = np.random.default_rng(SEED)
        idx = rng.choice(len(X), size=min(LR_SAMPLE, len(X)), replace=False)
        self.m = LogisticRegression(C=self.C, max_iter=300, solver="lbfgs")
        self.m.fit(one_hot(X.iloc[idx], self.vocab), y.to_numpy()[idx])
        return self

    def predict(self, X):
        return self.m.predict_proba(one_hot(X, self.vocab))[:, 1]


class Boosted:
    def __init__(self, leaves: int, iters: int):
        self.leaves, self.iters = leaves, iters
        self.name = f"gradient boosting (HistGB, {leaves} leaves, {iters} trees)"

    def fit(self, X, y):
        self.m = HistGradientBoostingClassifier(
            learning_rate=0.1, max_iter=self.iters, max_leaf_nodes=self.leaves, min_samples_leaf=100,
            categorical_features=[X.columns.get_loc(c) for c in CATEGORICAL],
            early_stopping=False, random_state=SEED)
        self.m.fit(X, y)
        return self

    def predict(self, X):
        return self.m.predict_proba(X)[:, 1]


# ---------- metrics ----------

def metrics(y, p) -> dict:
    p = np.clip(p, EPS, 1 - EPS)
    return {"log_loss": log_loss(y, p), "brier": brier_score_loss(y, p), "auc": roc_auc_score(y, p),
            "accuracy": float(((p >= 0.5) == y).mean())}


def row_log_loss(y, p):
    p = np.clip(p, EPS, 1 - EPS)
    return -(y * np.log(p) + (1 - y) * np.log(1 - p))


def day_bootstrap(days: np.ndarray, diff: np.ndarray, n_boot: int = 2000) -> tuple[float, float]:
    """95% interval for the mean per-request difference, resampling whole days."""
    frame = pd.DataFrame({"d": days, "x": diff}).groupby("d")["x"].agg(["sum", "count"])
    s, c = frame["sum"].to_numpy(), frame["count"].to_numpy()
    rng = np.random.default_rng(SEED)
    picks = rng.integers(0, len(s), size=(n_boot, len(s)))
    means = s[picks].sum(1) / c[picks].sum(1)
    lo, hi = np.percentile(means, [2.5, 97.5])
    return float(lo), float(hi)


def calibration_table(y, p, bins: int = 10) -> list[dict]:
    edges = np.linspace(0, 1, bins + 1)
    b = np.clip(np.digitize(p, edges) - 1, 0, bins - 1)
    rows = []
    for i in range(bins):
        mask = b == i
        if mask.sum():
            rows.append({"bin": f"{edges[i]:.1f}-{edges[i + 1]:.1f}", "n": int(mask.sum()),
                         "mean_predicted": float(p[mask].mean()), "observed": float(y[mask].mean())})
    return rows


GROUPS = {
    # Redundant features hide each other when shuffled one at a time (borough is implied by ZIP, board and
    # coordinates), so each group is also shuffled together, with one shared row permutation.
    "location (borough, zip, board, lat/lon, location/address type)":
        ["borough", "incident_zip", "community_board", "latitude", "longitude", "location_type", "address_type"],
    "time (hour, weekday, weekend, midnight stamp)": ["hour", "dayofweek", "is_weekend", "midnight_stamp"],
    "what the complaint is (agency, type, descriptor)": ["agency", "complaint_type", "descriptor"],
}


def permutation_importance(model: Boosted, X: pd.DataFrame, y: np.ndarray,
                           groups: dict[str, list[str]] | None = None) -> dict[str, float]:
    """Increase in test log loss when a feature (or a group, rows shuffled jointly) is permuted."""
    rng = np.random.default_rng(SEED)
    base = log_loss(y, np.clip(model.predict(X), EPS, 1 - EPS))
    out = {}
    for name, cols in (groups or {c: [c] for c in FEATURES}).items():
        Xp = X.copy()
        order = rng.permutation(len(Xp))
        for c in cols:
            Xp[c] = Xp[c].to_numpy()[order]
        out[name] = float(log_loss(y, np.clip(model.predict(Xp), EPS, 1 - EPS)) - base)
    return dict(sorted(out.items(), key=lambda kv: -kv[1]))


# ---------- run ----------

def provenance() -> dict:
    try:
        commit = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True).stdout.strip()
        # Only the code that produces the numbers matters; outputs and unrelated work in progress do not.
        dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", "model/*.py"],
                                    capture_output=True, text=True).stdout.strip())
    except OSError:
        commit, dirty = "unknown", True
    h = hashlib.sha256()
    with open(TABLE, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return {"git_commit": commit, "git_dirty": dirty, "table_sha256": h.hexdigest()[:16], "seed": SEED}


def candidates(vocab):
    return {
        "lookup": [Lookup(["complaint_type"]), Lookup(["agency", "complaint_type", "descriptor"])],
        "logistic": [Logistic(C, vocab) for C in (0.1, 1.0, 10.0)],
        "boosted": [Boosted(31, 300), Boosted(127, 300), Boosted(255, 500)],
    }


def score(model, frame, X, y):
    return model.predict(frame if isinstance(model, (Constant, Lookup)) else X)


def fit_any(model, frame, X, y):
    return model.fit(frame if isinstance(model, (Constant, Lookup)) else X, y)


def main() -> None:
    t0 = time.perf_counter()
    df = pd.read_parquet(TABLE)
    train = df[df.created < VAL_START - LABEL_GAP]
    val = df[(df.created >= VAL_START) & (df.created < TEST_START)]
    full = df[df.created < TEST_START - LABEL_GAP]
    test = df[df.created >= TEST_START]
    print(f"train {len(train):,}  val {len(val):,}  test {len(test):,}")

    # 1) choose settings on validation
    vocab = fit_vocab(train)
    Xtr, Xva = encode(train, vocab), encode(val, vocab)
    chosen, tuning = {}, []
    for family, models in candidates(vocab).items():
        best = None
        for m in models:
            t = time.perf_counter()
            fit_any(m, train, Xtr, train.label)
            ll = metrics(val.label.to_numpy(), score(m, val, Xva, val.label))["log_loss"]
            tuning.append({"family": family, "model": m.name, "val_log_loss": ll, "fit_s": time.perf_counter() - t})
            print(f"  val  {m.name:60s} log loss {ll:.4f}  ({time.perf_counter() - t:.0f} s)")
            if best is None or ll < best[0]:
                best = (ll, m)
        chosen[family] = best[1]

    # 2) refit chosen settings on train+val, score test once
    vocab = fit_vocab(full)
    Xfu, Xte = encode(full, vocab), encode(test, vocab)
    yte = test.label.to_numpy()
    final = [Constant(), Lookup(["complaint_type"])]
    for family in ("lookup", "logistic", "boosted"):
        m = chosen[family]
        if isinstance(m, Logistic):
            m = Logistic(m.C, vocab)
        elif isinstance(m, Boosted):
            m = Boosted(m.leaves, m.iters)
        elif isinstance(m, Lookup):
            m = Lookup(m.keys, m.m)
        if all(f.name != m.name for f in final):
            final.append(m)

    preds, results = {}, []
    for m in final:
        fit_any(m, full, Xfu, full.label)
        p = np.asarray(score(m, test, Xte, test.label), dtype=float)
        preds[m.name] = p
        r = {"model": m.name, **metrics(yte, p)}
        results.append(r)
        print(f"  test {m.name:60s} log loss {r['log_loss']:.4f}  AUC {r['auc']:.4f}  acc {r['accuracy']:.4f}")

    boosted = final[-1]
    best_baseline = min((r for r in results if r["model"] != boosted.name), key=lambda r: r["log_loss"])["model"]
    days = test.created.dt.normalize().to_numpy()
    diff = row_log_loss(yte, preds[boosted.name]) - row_log_loss(yte, preds[best_baseline])
    lo, hi = day_bootstrap(days, diff)

    # per-agency slice: where does the model gain over the lookup?
    lookup_name = next(m.name for m in final if isinstance(m, Lookup) and len(m.keys) == 3)
    slices = []
    for agency, idx in test.groupby("agency").indices.items():
        if len(idx) < 20_000:
            continue
        slices.append({"agency": agency, "n": int(len(idx)), "rate": float(yte[idx].mean()),
                       "lookup_log_loss": float(log_loss(yte[idx], np.clip(preds[lookup_name][idx], EPS, 1 - EPS), labels=[0, 1])),
                       "boosted_log_loss": float(log_loss(yte[idx], np.clip(preds[boosted.name][idx], EPS, 1 - EPS), labels=[0, 1]))})
    slices.sort(key=lambda s: -s["n"])

    sample = np.random.default_rng(SEED).choice(len(test), size=min(200_000, len(test)), replace=False)
    importance = permutation_importance(boosted, Xte.iloc[sample], yte[sample])
    group_importance = permutation_importance(boosted, Xte.iloc[sample], yte[sample], GROUPS)

    out = {
        "provenance": provenance(),
        "split": {"train": "2025-10-01..2026-06-29", "validation": "2026-07", "test": "2026-08-01..2026-09-30",
                  "final_fit": "2025-10-01..2026-07-30", "n_train_final": len(full), "n_test": len(test),
                  "test_positive_rate": float(yte.mean())},
        "tuning": tuning,
        "test": results,
        "boosted_vs_best_baseline": {"baseline": best_baseline, "mean_log_loss_diff": float(diff.mean()),
                                     "ci95_day_bootstrap": [lo, hi]},
        "calibration": {name: calibration_table(yte, preds[name]) for name in (lookup_name, boosted.name)},
        "per_agency": slices,
        "permutation_importance": importance,
        "group_permutation_importance": group_importance,
        "runtime_s": time.perf_counter() - t0,
    }
    (OUT_DIR / "results.json").write_text(json.dumps(out, indent=2))
    plot_calibration(out["calibration"])
    print(f"boosted - {best_baseline}: {diff.mean():+.4f} log loss, 95% CI [{lo:+.4f}, {hi:+.4f}]")
    print(f"done in {time.perf_counter() - t0:.0f} s")


def plot_calibration(cal: dict) -> None:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig, ax = plt.subplots(figsize=(5, 5))
    ax.plot([0, 1], [0, 1], color="#999", lw=1, ls="--", label="perfect")
    for (name, rows), color in zip(cal.items(), ["#1f77b4", "#d62728"]):
        ax.plot([r["mean_predicted"] for r in rows], [r["observed"] for r in rows], "o-", color=color, ms=4,
                label=name.split(" (")[0])
    ax.set_xlabel("predicted probability of closing within 24 h")
    ax.set_ylabel("observed share closed within 24 h")
    ax.set_title("Calibration on the Aug-Sep 2026 test months")
    ax.legend(loc="upper left", fontsize=8)
    fig.tight_layout()
    fig.savefig(OUT_DIR / "calibration.png", dpi=150)


if __name__ == "__main__":
    main()

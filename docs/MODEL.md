# Will a 311 request be closed within 24 hours?

A trained model on the same year of NYC 311 data, evaluated the way it would be used: fit on the past,
scored on later months it never saw. Code: `model/`. Numbers: `model/results.json` (written by the run,
not by hand), produced at commit `16321c8` with seed 311 on the table with SHA-256 prefix `2d82ba4c8dad5f03`.

```
python model/prepare.py data/raw/*.csv     # 3,962,804 rows -> data/model_table.parquet, 22 s
python model/train.py                      # tune, refit, test, bootstrap, importance; about 2 minutes
```

## Setup

- **Target:** closed within 24 hours of being created (57.9% of requests). Still-open requests count as "no",
  which is safe because every file was downloaded at least 18 days after its last request was created.
- **Features, from fields that are filled in when a request is filed:** agency, complaint type, descriptor,
  location type, ZIP, address type, intake channel, community board, borough, hour, weekday, weekend flag, a
  flag for timestamps of exactly midnight (agencies that log a date rather than a time), latitude, longitude.
  `status`, `closed_date`, `resolution_*` and `due_date` are written later and are kept out; a unit test fails
  if any of them is ever listed as a feature. See the limitations for what that test cannot check.
- **Time split with a label gap:** tune on train = 2025-10-01 to 2026-06-29, validation = July 2026. Then refit
  each model's chosen settings on 2025-10-01 to 2026-07-30 and score **once** on the test months, Aug–Sep 2026
  (651,990 requests). Training stops one day before each scored window because a request's 24-hour label is
  only known a day after it is filed.
- **Uncertainty:** the difference between two models is bootstrapped over **test days** (61 days, 2,000
  resamples), because requests on the same day share backlogs and weather and are not independent.

## Results on the test months

| Model | Log loss | Brier | AUC | Accuracy at 0.5 |
|---|---:|---:|---:|---:|
| Constant (training rate) | 0.680 | 0.243 | 0.500 | 0.581 |
| Lookup rate by complaint type | 0.226 | 0.070 | 0.961 | 0.903 |
| **Lookup rate by agency > complaint type > descriptor** (shrunk toward the parent group) | 0.214 | 0.066 | 0.966 | **0.910** |
| Logistic regression, one-hot (C=10, chosen on July) | 0.216 | 0.067 | 0.966 | 0.902 |
| **Gradient boosting** (HistGB, 31 leaves, 300 trees, chosen on July) | **0.208** | **0.065** | **0.970** | 0.904 |

**Gradient boosting beats the strongest baseline, by a small margin.** Its log loss is 0.0052 lower than
the three-level lookup, 95% interval [−0.0074, −0.0030] over test days, so the gain is not noise, but it is
about 2.4%. At a 0.5 cut-off it is *less* accurate than the lookup (0.904 vs 0.910); the gain is in the
probabilities, not in the yes/no calls.

## What the model relies on

Permutation importance on 200,000 test requests: the rise in log loss when a feature is shuffled. Shuffling
one feature at a time understates features that duplicate each other (borough is implied by ZIP, community
board and coordinates), so the three feature groups are also shuffled together, with the same row order.

| Shuffled together | Log-loss increase |
|---|---:|
| What the complaint is (agency, complaint type, descriptor) | 2.033 |
| Time (hour, weekday, weekend flag, midnight stamp) | 0.017 |
| Location (borough, ZIP, community board, latitude, longitude, location type, address type) | 0.017 |

**Almost all of the predictability is in what the complaint is.** A lookup by complaint type alone already
reaches AUC 0.96: NYPD complaints close within a day 99.3% of the time, HPD (housing) complaints 3.6%.
Location and time each add a small amount, of the same order as boosting's whole margin over the lookup,
which is plausibly where that margin comes from. Shuffled alone, borough scores 0.0000 because the finer
location fields carry the same information; that says borough is redundant, **not** that location is
irrelevant, and it is not evidence for or against the [complaint-mix finding](FINDINGS.md).

## Where the gain comes from (agencies with at least 20,000 test requests)

| Agency | Test requests | Closed ≤ 24 h | Lookup log loss | Boosting log loss |
|---|---:|---:|---:|---:|
| NYPD | 300,574 | 99.3% | 0.041 | 0.041 |
| HPD | 111,937 | 3.6% | 0.120 | 0.119 |
| DSNY | 59,109 | 29.9% | 0.518 | **0.479** |
| DOT | 45,554 | 31.3% | 0.374 | **0.341** |
| DEP | 39,858 | 49.5% | **0.668** | 0.723 |
| DPR | 33,800 | 16.9% | 0.323 | **0.302** |
| DOB | 22,501 | 41.4% | 0.725 | **0.712** |

The two biggest agencies are near-certain either way and both models handle them equally. The model helps
for sanitation, transportation, parks and buildings, and is **worse than the lookup for DEP**
(environmental protection). I have not established why; a plausible cause is that DEP's handling changed
between training and test months and the model's location and time features fit the old pattern more
tightly than a plain rate does.

## Calibration

![Calibration plot](../model/calibration.png)

Both models are well calibrated at the extremes, where most requests sit (about 485,000 of 652,000 test
requests are predicted below 0.1 or above 0.9). In the middle they miss in both directions:

- **Too low at 0.1–0.3:** boosting predicts 0.15 and 0.25 where 20% and 33% closed; the lookup predicts
  0.16 and 0.25 where 21% and 31% closed.
- **Too high at 0.4–0.8 (boosting):** it predicts 0.45–0.75 where 39–69% closed, 5–11 points too high.
- **One bad lookup bin:** predicted 0.45, observed 0.20.

The test months differ from training in both directions, so this is drift rather than a uniform bias.
Recalibrating on recent weeks would be the next step if these probabilities were used for decisions.

## Limitations

- **Feature values come from a later snapshot.** The leakage test guards column *names*. It cannot check
  whether agencies corrected a request's descriptor, complaint type or location after filing; the files
  were downloaded weeks later, so any such edits are baked in. The descriptor is by far the strongest
  feature, so if reclassification on closure is common, part of the margin could be leakage. Pulling the
  same recent requests twice a few days apart and counting changed descriptors would measure this.
- **Rows closed before they were created are dropped** (about 0.03%). That cannot be known at prediction
  time, so the test pool is very slightly cleaner than live traffic. The nightly pipeline keeps those rows
  in its request counts, so its daily "closed within 24 h" share is defined slightly differently.
- **One split, one year.** The test is two late-summer months. Seasonality (heat complaints, construction)
  means the margin could differ in winter; a rolling-origin evaluation over several test windows would
  show that.
- **Settings were chosen on one validation month** (July) from a small grid: two lookup variants and three
  settings each for logistic regression and boosting.
- **Accuracy is not the goal metric.** The models are compared on log loss because a dispatcher would use
  the probability, not a yes/no answer. On accuracy the lookup is better.
- **The label depends on agencies' record keeping.** Some agencies close requests in batches or record
  only a date; the midnight flag captures part of that, not all of it.
- **No workload features.** How many open requests an agency already has is plausibly predictive and is
  known at filing time, but needs a rolling backlog computation that this version does not do.

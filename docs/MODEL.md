# Will a 311 request be closed within 24 hours?

A trained model on the same year of NYC 311 data, evaluated the way it would be used: fit on the past,
scored on later months it never saw. Code: `model/`. Numbers: `model/results.json` (written by the run,
not by hand), produced at commit `6c4e8f7` with seed 311 on the table with SHA-256 prefix `2d82ba4c8dad5f03`.

```
python model/prepare.py data/raw/*.csv     # 3,962,804 rows -> data/model_table.parquet, 22 s
python model/train.py                      # tune, refit, test, bootstrap, importance; about 2 minutes
```

## Setup

- **Target:** closed within 24 hours of being created (57.9% of requests). Still-open requests count as "no",
  which is safe because every file was downloaded weeks after its last request was created.
- **Features, only what exists when a request is filed:** agency, complaint type, descriptor, location type,
  ZIP, address type, intake channel, community board, borough, hour, weekday, weekend flag, a flag for
  timestamps of exactly midnight (agencies that log a date rather than a time), latitude, longitude.
  `status`, `closed_date`, `resolution_*` and `due_date` are written later and are kept out; a unit test
  fails if any of them is ever listed as a feature.
- **Time split:** tune on train = Oct 2025–Jun 2026, validation = Jul 2026. Then refit each model's chosen
  settings on Oct–Jul and score **once** on the test months, Aug–Sep 2026 (651,990 requests).
- **Uncertainty:** the difference between two models is bootstrapped over **test days** (61 days, 2,000
  resamples), because requests on the same day share backlogs and weather and are not independent.

## Results on the test months

| Model | Log loss | Brier | AUC | Accuracy at 0.5 |
|---|---:|---:|---:|---:|
| Constant (training rate) | 0.680 | 0.243 | 0.500 | 0.581 |
| Lookup rate by complaint type | 0.225 | 0.070 | 0.962 | 0.906 |
| **Lookup rate by agency > complaint type > descriptor** (shrunk toward the parent group) | 0.213 | 0.066 | 0.966 | **0.910** |
| Logistic regression, one-hot (C chosen on July) | 0.213 | 0.066 | 0.967 | 0.902 |
| **Gradient boosting** (HistGB, 31 leaves, 300 trees, chosen on July) | **0.206** | **0.064** | **0.970** | 0.906 |

**Gradient boosting beats the strongest baseline, by a small margin.** Its log loss is 0.0068 lower than
the three-level lookup, 95% interval [−0.0087, −0.0048] over test days, so the gain is not noise, but it
is about 3%. At a 0.5 cut-off it is *slightly less* accurate than the lookup (0.906 vs 0.910); the gain is
in the probabilities, not in the yes/no calls.

**Most of the predictability is in what the complaint is.** A lookup by complaint type alone already
reaches AUC 0.96: NYPD complaints close within a day 99.3% of the time, HPD (housing) complaints 3.6%.
Permutation importance on 200,000 test requests agrees: shuffling the descriptor raises log loss by 1.09,
agency by 0.14, complaint type by 0.05, and every location and time feature by 0.011 or less.
**Borough adds nothing** once the complaint is known (0.0000), which matches the
[complaint-mix finding](FINDINGS.md).

## Where the gain comes from (agencies with at least 20,000 test requests)

| Agency | Test requests | Closed ≤ 24 h | Lookup log loss | Boosting log loss |
|---|---:|---:|---:|---:|
| NYPD | 300,574 | 99.3% | 0.041 | 0.041 |
| HPD | 111,937 | 3.6% | 0.120 | 0.120 |
| DSNY | 59,109 | 29.9% | 0.518 | **0.478** |
| DOT | 45,554 | 31.3% | 0.374 | **0.341** |
| DEP | 39,858 | 49.5% | **0.657** | 0.691 |
| DPR | 33,800 | 16.9% | 0.323 | **0.305** |
| DOB | 22,501 | 41.4% | 0.726 | **0.706** |

The two biggest agencies are near-certain either way and both models handle them equally. The model helps
for sanitation, transportation, parks and buildings, and is **worse than the lookup for DEP**
(environmental protection). I have not established why; a plausible cause is that DEP's mix of complaint
handling changed between training and test months, and the model's location and time features fit the
old pattern more tightly than a plain rate does.

## Calibration

![Calibration plot](../model/calibration.png)

Both models are well calibrated at the extremes, where most requests sit (about 485,000 of 652,000 test
requests are predicted below 0.1 or above 0.9). In the middle, boosting predicts 0.55–0.75 for requests
that closed 47–69% of the time, an over-estimate of 5–10 points; the lookup has one bin (predicted 0.46)
where only 24% closed. Both point to some complaint types closing more slowly in late summer than during
the training months. Recalibrating on recent weeks would be the next step if these probabilities were used
for decisions.

## Limitations

- **One split, one year.** The test is two late-summer months. Seasonality (heat complaints, construction)
  means the margin could differ in winter; a rolling-origin evaluation over several test windows would
  show that.
- **Settings were chosen on one validation month** (July) from a small grid (3 settings per model family).
- **Accuracy is not the goal metric.** The models are compared on log loss because a dispatcher would use
  the probability, not a yes/no answer. On accuracy the lookup is as good or better.
- **The label depends on agencies' record keeping.** Some agencies close requests in batches or record
  only a date; the midnight flag captures part of that, not all of it.
- **No workload features.** How many open requests an agency already has is plausibly predictive and is
  known at filing time, but needs a rolling backlog computation that this version does not do.

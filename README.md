# city311

**C++20 · CMake · multithreading · BM25 search · PostgreSQL · FastAPI · Docker · GitHub Actions**

A multithreaded C++ analyzer and a BM25 search engine for NYC 311 service requests, plus a
PostgreSQL/FastAPI/Docker pipeline that serves the results. It runs on a year of real public data
(about 4 million requests, 3.4 GB of CSV).

> **Data:** [NYC 311 Service Requests](https://data.cityofnewyork.us/Social-Services/311-Service-Requests-from-2010-to-Present/erm2-nwe9),
> NYC Open Data, downloaded monthly for 2025-10 through 2026-09 with `scripts/download_311.sh`.
> Check the dataset page for its terms of use before redistributing anything derived from it.
> No raw data is committed to this repository.

## What is in it

| Part | What it does | Where |
|---|---|---|
| `scan` | Aggregates the CSVs: requests by borough, agency, complaint type and month, plus median time-to-close. Memory-mapped input, multithreaded, quote-aware chunking. | `src/scan.cpp`, `include/city311/` |
| `search311` | BM25 and field-aware BM25F search over requests ("illegal parking flatbush avenue"), with exact top-k pruning (block-max WAND) and commands to evaluate against raw term frequency, tune BM25F parameters, and measure latency. | `src/search311.cpp`, `include/city311/inverted_index.hpp` |
| Pipeline | `scan` writes a TSV report, a loader puts it into PostgreSQL in one transaction, and a FastAPI service serves it. One command: `docker compose up --build`. | `api/`, `docker-compose.yml` |
| Benchmarks | The same report produced independently by pandas (with pyarrow's CSV reader) and DuckDB; timings are only accepted if the output is byte-identical. | `bench/` |
| Model | Predicts whether a request closes within 24 h from what is known when it is filed. Time split, three baselines, day-level bootstrap, calibration and per-agency results. | `model/`, [`docs/MODEL.md`](docs/MODEL.md) |
| Nightly pipeline | Re-pulls the last 28 days from NYC Open Data, runs schema-drift and data-quality checks, loads PostgreSQL only if every error-level check passes, logs each run, and opens a GitHub issue on failure. | `api/app/pipeline.py`, `.github/workflows/nightly.yml` |
| Dashboard | Accessible single page at `/`: summary tiles, pipeline health, daily and monthly charts with table views, complaint-type search. | `api/app/static/` |

## The interesting problem: splitting a CSV across threads

A quoted CSV field can contain newlines, so a chunk cannot simply start after the next `\n`; that
newline might be inside quotes. `scan` solves it without a sequential pass over the file:

1. Count the `"` characters in every chunk, in parallel. A quote toggles "inside a quoted field" and
   an escaped quote (`""`) toggles twice, so only the parity of each count matters.
2. A running XOR of those parities gives the quote state at the start of each chunk.
3. From that known state, each chunk start walks forward to the first newline outside quotes, which
   is the next true record boundary.
4. Chunks are scanned by a thread pool, each building its own aggregates, merged at the end. With several
   files, every file's chunks go into the same two pools, so threads never idle at a file boundary, and each
   file keeps its own header (columns may be in a different order per file).

`tests/test_parallel.cpp` checks the parallel result against the sequential one on 1,280 seeded
configurations (LF and CRLF, tiny chunks, newlines and quotes inside fields, a record spanning many
chunks) plus 270 multi-file configurations (files with different column orders, empty and header-only
files). Deliberately breaking the quote logic, or reusing one file's columns for another, makes those tests
fail immediately.

## Build and run

Requires a C++20 compiler (GCC 11+, Clang, or MSVC) and CMake 3.20+.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure

./build/scan --threads 8 --out report.tsv data/raw/*.csv
./build/search311 query --k 5 --query "rat sighting restaurant bronx" data/raw/2025-10.csv
./build/search311 eval --queries eval/queries_heldout.tsv data/raw/*.csv   # BM25 vs BM25F vs term frequency
./build/search311 tune --queries eval/queries.tsv data/raw/*.csv           # grid-search BM25F parameters
```

On Windows with MinGW, select the compiler explicitly: `-DCMAKE_CXX_COMPILER=g++`.

Download the data (about 3 minutes per month; resumes where it left off):

```sh
scripts/download_311.sh            # 2025-10 .. 2026-09
scripts/download_311.sh 2026-01 2026-03
```

### Whole pipeline with Docker

```sh
DATA_DIR=./tests/fixtures docker compose up --build    # tiny sample, runs in seconds
docker compose up --build                              # your downloaded data in data/raw
curl localhost:8000/api/summary
curl "localhost:8000/api/complaint-types?limit=5&q=noise"
```

`/docs` serves interactive API documentation. The database port is not published, and
`POSTGRES_PASSWORD` defaults to a development-only value.

## Tests and CI

| Suite | Count | What it covers |
|---|---:|---|
| C++ unit tests (`ctest`) | 4 suites | CSV edge cases; timestamp validation; medians and merging; BM25 and BM25F against independently hand-computed scores, plus a reproduction of the BM25 decoy failure; parallel vs sequential on 1,280 single-file and 270 multi-file seeded configurations |
| API and pipeline tests (`pytest`) | 33 | Report parsing, idempotent and atomic loading, every endpoint, input validation, LIKE-wildcard escaping; pipeline aggregation, schema drift, row and volume checks, idempotent re-runs, all-or-nothing windows, failures before, during and after fetching marked as failed |
| Model tests (`pytest`) | 6 | No post-close field can become a feature; label edges (exactly 24 h, still open, closed before created); rare/unseen categories; lookup shrinkage; day bootstrap |

GitHub Actions runs the C++ build and tests on **Ubuntu and Windows**, checks `scan` against the
pandas baseline on a fixture containing deliberately awkward rows, runs the API tests on **SQLite and
PostgreSQL**, smoke-tests the full Docker Compose pipeline, and publishes both images to GHCR on `main`.

## Results (full year: 3,963,896 requests, 3,272 MiB of CSV)

### `scan` vs pandas and DuckDB

All implementations produced a byte-identical report. Times are wall-clock for the whole process,
best and median of 5 runs after a warm-up, warm file cache, on a 24-thread Intel desktop
(Windows 11, g++ -O3). Full details: [`bench/results.md`](bench/results.md).

| Implementation | Best (s) | Median (s) | vs fastest pandas time seen (14.0 s) | vs fastest DuckDB time seen (5.36 s) |
|---|---:|---:|---:|---:|
| pandas + pyarrow CSV reader | 17.2 | 17.7 | n/a | 0.3x |
| pandas (C engine) | 28.2 | 29.4 | n/a | 0.2x |
| DuckDB | 5.53 | 5.54 | 2.5x | 1.0x |
| `scan`, 1 thread | 2.42 | 2.45 | 5.8x | 2.2x |
| `scan`, 4 threads | 1.09 | 1.11 | 12.8x | 4.9x |
| `scan`, 8 threads | 0.78 | 0.79 | 18.0x | 6.9x |
| `scan`, 24 threads | 0.57 | 0.57 | 24.7x | 9.5x |

How to read this honestly:

- **pandas timings are noisy here, `scan`'s are not.** Across three full runs, pandas + pyarrow took 14.0, 17.8
  and 17.2 s and the pandas C engine 28.5, 18.0 and 28.2 s (pandas builds multi-gigabyte in-memory string
  tables, so its time moves with memory pressure); DuckDB took 5.46, 5.36 and 5.53 s. `scan` repeated within
  1-5% at every thread count. The "vs" columns use the fastest pandas and DuckDB times seen in any run, the most
  conservative comparison. Earlier runs are kept in [`bench/results_first_run.md`](bench/results_first_run.md)
  and [`bench/results_before_shared_pool.md`](bench/results_before_shared_pool.md).
- **One thread pool for all 12 files helped by about 12% at 24 threads** (0.646 s with a separate pool per file,
  0.567 s shared; both timed the same way from outside the process). The gain is smaller at fewer threads (8
  threads: 0.805 s to 0.778 s). Inside the process the scan itself takes about 0.33 s of the 0.57 s; the rest is
  process start-up, building the report and teardown, which I have not broken down further.
- **Scaling flattens after about 8 threads** (0.78 s at 8, 0.57 s at 24). 24 logical CPUs are fewer physical
  cores, and memory bandwidth is the likely limit; I have not profiled it.
- **`scan` is a specialised tool.** It computes five fixed aggregations; pandas and DuckDB are general
  engines that could answer any question about this data. The comparison shows what specialisation and
  memory-mapped, multithreaded parsing buy for a known workload, not that it replaces them. DuckDB was used
  with default settings plus `all_varchar` and `ignore_errors`; it was not tuned further.

### `search311`: BM25 and BM25F search

Quality on the full-year index (3,963,896 documents, 7,610 terms, 38.8 M postings; built in about 5 s,
about 810 MiB peak). Two query sets of 36 queries each: **training** queries (used once, to tune BM25F) and
**held-out** queries from a different month and random seed (never used for tuning).

| Scorer | nDCG@10, training | nDCG@10, held-out | Fully-relevant precision@10, training | Fully-relevant precision@10, held-out |
|---|---:|---:|---:|---:|
| raw term frequency | 0.912 | 0.904 | 0.811 | 0.769 |
| BM25 | 0.923 | 0.921 | 0.878 | 0.811 |
| **BM25F** (tuned) | **0.990** | **0.973** | **0.975** | **0.925** |

Speed, top 10, full year ([`bench/search_pruning.md`](bench/search_pruning.md); both paths measured in the same session):

| BM25F, training queries | Median latency | Queries/s, 1 thread | Queries/s, 8 threads |
|---|---:|---:|---:|
| Exhaustive (score every posting) | 20.2 – 21.0 ms | 42 | 226 |
| **Block-max WAND** (same results) | **1.65 – 1.84 ms** | **456 – 493** | **4,083** |

Plain BM25 goes from 50–58 to 435–460 queries/s on one thread. Ranges are over three runs.

What this says:

- **Plain BM25 had a specific weakness, and BM25F fixes most of it.** On a single month (336,612 documents)
  BM25 reached nDCG 0.987, so the problem appears with scale. Inspecting the worst query ("Noise - Street/Sidewalk
  West 108 Street Manhattan") showed the top results were all complaint type plain "Noise": short records that
  BM25's length normalisation favours over the longer true matches, while the missing word "sidewalk" is common
  and costs little. `tests/test_index.cpp` reproduces this on a small corpus (BM25 prefers the decoy, BM25F the
  true match). BM25F scores each field separately and lets short structured fields skip length normalisation.
- **How it was tuned, and how far to trust it.** A grid of 486 parameter settings was scored on the training
  queries; five settings tied for best (nDCG 0.9903), and the simplest was kept: no length normalisation for the
  complaint-type and street fields, detail field weighted half. A tie at the top suggests a plateau, not a
  sharply overfit optimum. On the held-out queries the gain persists: **+5.1 points nDCG and +11.4 points precision
  over BM25**. The training score is optimistic by construction; the held-out score is the one to quote.
- **The held-out set is still synthetic and shares the index.** Both query sets are generated from the same
  indexed fields, and tuning and testing use the same index (different queries only). See limitations.
- **Exhaustive scoring was the bottleneck, and pruning removes most of it without changing any result**
  (for any valid BM25F setting; `set_bm25f` rejects weights <= 0, `b` outside [0, 1] and `k1` <= 0).
  Queries touching common terms (an "illegal parking" posting list has about 611,000 entries) used to score
  every posting. Block-max WAND walks documents in id order, keeps an upper bound on the score of every block of 64
  postings, and skips blocks whose summed bounds cannot beat the current tenth-best score. Both paths add each
  document's term scores in the same order with the same function, so the scores are bit-identical: `eval`
  stops with an error if any document, position or score differs, and `tests/test_index.cpp` compares the two on
  21,600 random query/corpus/k/scorer combinations (including exact score ties). The test is checked against a
  planted bug: ctest builds it a second time with block bounds 3% too low and requires that build to fail
  (`index_broken_bound_must_fail`). Two other bugs I planted by hand while developing (skipping one document
  too far, halving a list bound) also failed it; those are not kept in the build.
- **An independent review found two edge cases, both fixed and tested.** A zero field weight made some postings
  score exactly 0, and the *exhaustive* path used "score is 0" to mean "not seen yet", so it listed such
  documents twice. A very large `--k` made the pruned path try to reserve a heap of that size. The first fix
  for the zero-weight case (a separate "seen" array) about doubled the exhaustive baseline's latency, which would
  have made the speedup look twice as large for the wrong reason; zero weights are now rejected instead, and the
  baseline is the code that was timed.
- **What the speedup depends on.** About 11x for BM25F at top 10, about 8x at top 100 (a lower score to beat
  means fewer skips). Queries here are short and structured; long free-text queries full of common words would
  prune less. Thread scaling also improved (exhaustive 5.4x on 8 threads, block-max WAND about 8x), which fits
  the earlier memory-bandwidth explanation because far fewer postings are read; I did not measure memory traffic.
- **Cost of the bounds.** 0.29 s to build after indexing and roughly 7 MB; BM25F bounds are rebuilt when its
  parameters change (the tuner skips this and scores exhaustively).
- **A regression found and fixed along the way.** Moving to per-field lengths raised plain-BM25 median latency
  from 15 to 26 ms because of cache misses over 4 M documents; keeping a compact total-length array restored 16 ms.

### What the data showed

[`docs/FINDINGS.md`](docs/FINDINGS.md) uses the tool's output on a real question: median time-to-close looks
much faster in Queens (4.8 h) than Manhattan (12.4 h), but most of that gap is complaint mix. About 20% of
Queens' requests are NYPD parking complaints that close in about an hour, versus 9% in Manhattan; for heat
and hot-water complaints the ordering reverses. The write-up also lists what the data cannot show.

### Will a request close within a day? (trained model)

[`docs/MODEL.md`](docs/MODEL.md): trained on Oct 2025–Jul 2026, tested once on Aug–Sep 2026 (651,990
requests). Gradient boosting reaches log loss 0.208 and AUC 0.970 against 0.214 / 0.966 for a historical-rate
lookup by agency, complaint type and descriptor. The gain is real (95% interval over test days
[−0.0074, −0.0030]) but small, about 2.4%, and the lookup is *more* accurate at a 0.5 cut-off. What the
complaint is explains nearly everything; location and time, each shuffled as a group, add a small amount.
The model helps for sanitation, transportation, parks and buildings complaints and is worse than the
lookup for DEP. An independent review caught an over-claim in the first write-up (single-feature
importance cannot show that borough is irrelevant); the grouped measurement replaced it.

## Design decisions and limitations

- **Output parity is the correctness check.** `scan`, the pandas baseline and the DuckDB baseline are
  three separate implementations of the same rules (documented in `include/city311/analysis.hpp`). The
  benchmark refuses to report a time unless the outputs are byte-identical.
- **Row rules.** A row with the wrong number of columns is counted as bad and used nowhere else. A
  timestamp counts only if it is a real calendar date-time. Requests closed before they were created
  are excluded from time-to-close, not clamped to zero.
- **Chunking assumption.** A stray `"` in the middle of an unquoted field would desynchronise chunk
  boundaries (the reader treats it as text, the quote counter as a toggle). 311 exports do not contain
  these; `--threads 1` is the exact sequential path.
- **Search evaluation is a faceted-agreement test, not human-judged relevance.** Training and held-out
  queries are generated from real data with the structured fields a result should match (complaint type, street, borough),
  and results are graded by how many facets they satisfy. Because those facets come from fields that
  are also indexed, this verifies ranking behaviour and catches regressions at scale; it does not show
  that BM25 returns what a person would call relevant. Free-text resolution notes are not indexed:
  they are mostly boilerplate (555 distinct values in 336,612 rows). BM25F's field weights were tuned on
  these same kinds of synthetic queries, so the held-out gain shows generalisation across queries, not
  that real users would see the same improvement.
- **Warm-cache timings on one machine.** Benchmarks read from the OS file cache, not cold from disk,
  and were run on a single 24-thread Windows desktop. Treat the ratios as indicative of this machine.
- **Nightly pipeline re-pulls a window instead of appending.** A request's close time is filled in days or
  weeks after it is filed, so each run re-fetches the last 28 days and replaces them in one transaction;
  re-running is idempotent. Error-level checks (missing columns, duplicate keys, rows outside the day,
  more than 1% closed before created, an empty day) block the whole window; warnings (new columns,
  unknown boroughs, volume outside 0.5x–2x of the trailing 28-day median) are logged and loaded. Some closures (mostly HPD)
  carry only a date, read as midnight; on the created day the pipeline counts these as same-day closes. A live
  12-day backfill on 2026-10-26 loaded 131,796 rows with every check passing. In GitHub Actions the
  database is a throwaway service container, so the scheduled job proves the source still matches the
  contract and alerts on failure; it does not keep a long-lived database (that needs a hosted Postgres).
- **Dashboard accessibility, measured:** Lighthouse accessibility 100 on mobile (light) and desktop (dark),
  layout shift reserved per section, every chart has an `aria-label` summary and a table view, status uses
  an icon plus a word rather than colour alone, and all data reaches the page through `textContent`.
- **Aggregates only in Postgres.** The database stores the computed aggregates, not the 4 million rows;
  the search index lives in memory inside `search311`.

## Layout

```
include/city311/   csv, analysis, parallel_scan, mapped_file, tokenizer, inverted_index (header-only)
src/               scan, search311, csvcount
tests/             C++ tests and the fixture CSV
api/               FastAPI service, loader, pytest suite, Dockerfile
bench/             pandas and DuckDB baselines, benchmark harness, results.md
eval/              evaluation query generator and the generated queries
analysis/          findings.py (the complaint-mix check) ; docs/FINDINGS.md has the write-up
model/             closed-within-24h model: features, prepare, train, tests ; docs/MODEL.md has the write-up
scripts/           data download
```

Development used AI assistance (Claude). The design decisions above are documented so they can be
read, questioned and changed.

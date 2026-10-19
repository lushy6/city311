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
| `search311` | BM25 search over requests ("illegal parking flatbush avenue"), with an evaluation command that compares BM25 against raw term frequency and measures latency. | `src/search311.cpp` |
| Pipeline | `scan` writes a TSV report, a loader puts it into PostgreSQL in one transaction, and a FastAPI service serves it. One command: `docker compose up --build`. | `api/`, `docker-compose.yml` |
| Benchmarks | The same report produced independently by pandas (with pyarrow's CSV reader) and DuckDB; timings are only accepted if the output is byte-identical. | `bench/` |

## The interesting problem: splitting a CSV across threads

A quoted CSV field can contain newlines, so a chunk cannot simply start after the next `\n`; that
newline might be inside quotes. `scan` solves it without a sequential pass over the file:

1. Count the `"` characters in every chunk, in parallel. A quote toggles "inside a quoted field" and
   an escaped quote (`""`) toggles twice, so only the parity of each count matters.
2. A running XOR of those parities gives the quote state at the start of each chunk.
3. From that known state, each chunk start walks forward to the first newline outside quotes, which
   is the next true record boundary.
4. Chunks are scanned by a thread pool, each building its own aggregates, merged at the end.

`tests/test_parallel.cpp` checks the parallel result against the sequential one on 1,280 seeded
configurations (LF and CRLF, tiny chunks, newlines and quotes inside fields, a record spanning many
chunks). Deliberately breaking the quote logic makes those tests fail immediately.

## Build and run

Requires a C++20 compiler (GCC 11+, Clang, or MSVC) and CMake 3.20+.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure

./build/scan --threads 8 --out report.tsv data/raw/*.csv
./build/search311 query --k 5 --query "rat sighting restaurant bronx" data/raw/2025-10.csv
./build/search311 eval --queries eval/queries.tsv data/raw/2025-10.csv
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
| C++ unit tests (`ctest`) | 4 suites | CSV edge cases; timestamp validation; medians and merging; BM25 against independently hand-computed scores; parallel vs sequential on 1,280 seeded configurations |
| API tests (`pytest`) | 18 | Report parsing, idempotent and atomic loading, every endpoint, input validation, LIKE-wildcard escaping |

GitHub Actions runs the C++ build and tests on **Ubuntu and Windows**, checks `scan` against the
pandas baseline on a fixture containing deliberately awkward rows, runs the API tests on **SQLite and
PostgreSQL**, smoke-tests the full Docker Compose pipeline, and publishes both images to GHCR on `main`.

## Results (full year: 3,963,896 requests, 3,272 MiB of CSV)

### `scan` vs pandas and DuckDB

All implementations produced a byte-identical report. Times are wall-clock for the whole process,
best and median of 5 runs after a warm-up, warm file cache, on a 24-thread Intel desktop
(Windows 11, g++ -O3). Full details are in [`bench/results.md`](bench/results.md).

| Implementation | Best (s) | Median (s) | vs fastest pandas time seen (14.0 s) | vs DuckDB (5.36 s) |
|---|---:|---:|---:|---:|
| pandas + pyarrow CSV reader | 17.8 | 18.2 | n/a | 0.3x |
| pandas (C engine) | 18.0 | 18.1 | n/a | 0.3x |
| DuckDB | 5.36 | 5.37 | 2.6x | 1.0x |
| `scan`, 1 thread | 2.40 | 2.42 | 5.8x | 2.2x |
| `scan`, 4 threads | 1.13 | 1.13 | 12.4x | 4.8x |
| `scan`, 8 threads | 0.81 | 0.83 | 17.4x | 6.7x |
| `scan`, 24 threads | 0.65 | 0.65 | 21.7x | 8.3x |

How to read this honestly:

- **pandas timings are noisy here.** An earlier identical run (kept in
  [`bench/results_first_run.md`](bench/results_first_run.md)) measured pandas + pyarrow at 14.0 s and the C
  engine at 28.5 s; this run measured 17.8 s and 18.0 s. pandas builds multi-gigabyte in-memory string
  tables, so its time moves with memory pressure. `scan`'s times agreed between the two runs within 1-5%
  (single-threaded 2.415 s and 2.404 s; 24 threads 0.644 s and 0.646 s; 16 threads 0.664 s and 0.698 s). The "vs pandas" column uses the fastest pandas time
  observed (14.0 s), which is the most conservative comparison.
- **`scan` is a specialised tool.** It computes five fixed aggregations; pandas and DuckDB are general
  engines that could answer any question about this data. The comparison shows what specialisation and
  memory-mapped, multithreaded parsing buy for a known workload, not that it replaces them.
- **Scaling flattens after about 8 threads** (0.81 s at 8, 0.65 s at 24). Files are processed one after
  another, each with its own chunking and merge step, and the 24 logical CPUs are fewer physical cores.
  Pooling all files' chunks together is the obvious next step.
- DuckDB was used with default settings plus `all_varchar` and `ignore_errors`; it was not tuned further.

### `search311`: BM25 search

| Measure | 1 month (336,612 docs) | Full year (3,963,896 docs) |
|---|---:|---:|
| Index build | 0.38 s | 5.0 s |
| Peak memory | 279 MiB | 778 MiB |
| Index size | 5,268 terms, 3.3 M postings | 7,610 terms, 38.8 M postings |
| nDCG@10, BM25 | 0.987 | 0.923 |
| nDCG@10, raw term frequency | 0.920 | 0.912 |
| Fully-relevant precision@10, BM25 | 0.983 | 0.878 |
| Fully-relevant precision@10, term frequency | 0.825 | 0.811 |
| Latency p50 / p95, 1 thread | 1.0 / 2.6 ms | 15.2 / 37.8 ms |
| Throughput, 1 thread / 8 threads | 824 / 5,544 queries/s | 55 / 246 queries/s |

What this says:

- BM25 beats raw term frequency at both sizes, but **its lead shrinks at full scale**, and absolute quality
  drops.
- **The failures cluster, so they are probably not noise.** `search311 eval --per-query` shows 7 of the 36
  queries are imperfect: 6 of them are "Noise - ..." complaints and 5 add a numbered street, for example
  "Noise - Street/Sidewalk West 108 Street Manhattan". The likely cause (not proven) is that the index is
  field-blind bag-of-words: the word "street" appears both in the complaint type "Noise - Street/Sidewalk" and
  in street names, and a record matching the rare token "108" can outrank one with the right complaint type.
  Field-aware scoring (BM25F) or phrase/proximity boosts are the likely fix; neither is implemented.
- **Latency is 15x worse at 12x the data, and 8 threads give only 4.5x throughput** with a higher per-query
  latency, which points to memory bandwidth. Queries touching common terms (an "illegal parking" posting list
  has about 611,000 entries) score every posting; skipping work with block-max WAND is future work.
- Quality numbers come from a faceted-agreement test (see limitations below), not human judgement.

### What the data showed

[`docs/FINDINGS.md`](docs/FINDINGS.md) uses the tool's output on a real question: median time-to-close looks
much faster in Queens (4.8 h) than Manhattan (12.4 h), but most of that gap is complaint mix. About 20% of
Queens' requests are NYPD parking complaints that close in about an hour, versus 9% in Manhattan; for heat
and hot-water complaints the ordering reverses. The write-up also lists what the data cannot show.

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
- **Search evaluation is a faceted-agreement test, not human-judged relevance.** Queries are generated
  from real data with the structured fields a result should match (complaint type, street, borough),
  and results are graded by how many facets they satisfy. Because those facets come from fields that
  are also indexed, this verifies ranking behaviour and catches regressions at scale; it does not show
  that BM25 returns what a person would call relevant. Free-text resolution notes are not indexed:
  they are mostly boilerplate (555 distinct values in 336,612 rows).
- **Warm-cache timings on one machine.** Benchmarks read from the OS file cache, not cold from disk,
  and were run on a single 24-thread Windows desktop. Treat the ratios as indicative of this machine.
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
scripts/           data download
```

Development used AI assistance (Claude). The design decisions above are documented so they can be
read, questioned and changed.

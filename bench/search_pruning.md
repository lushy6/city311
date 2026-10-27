# Search latency: exhaustive scoring vs block-max WAND

- Corpus: full year, 12 monthly CSVs, 3,963,896 documents, 7,610 terms, 38,775,433 postings
- Block bounds (64 postings per block, BM25 and BM25F): built in 0.29 s; about 610,000 blocks x 12 bytes,
  roughly 7 MB (computed from the block count). Peak memory stayed at 808 MiB because the bounds are built
  after the indexing peak.
- Machine: Intel64 Family 6 Model 198, 24 logical CPUs, Windows 11; g++ 16.1.0 (MinGW-W64), CMake Release
- Each latency line: 36 queries x 20 repeats per thread, top 10 unless noted
- Command: `./build/search311 eval --queries <file> --repeat 20 --threads <T> [--k K] data/raw/*.csv`
- Before timing, `eval` compares both paths on every query and scorer and stops with an error if any result
  differs in document, order or score (bit-identical floats). Every run below printed
  "block-max WAND top K identical to exhaustive on 72 query/scorer pairs".

## Training queries, 1 thread (three runs)

| Scorer | Path | p50 ms | p95 ms | queries/s |
|---|---|---:|---:|---:|
| BM25 | exhaustive | 15.5 – 17.8 | 35.3 – 39.2 | 50 – 58 |
| BM25 | block-max WAND | 1.63 – 1.81 | 7.3 – 7.5 | 435 – 460 |
| BM25F | exhaustive | 20.2 – 21.0 | 47.8 – 49.2 | 42 |
| BM25F | block-max WAND | 1.65 – 1.84 | 6.1 – 6.2 | 456 – 493 |

About **11x** the throughput for BM25F and 8–9x for BM25, with identical results.

## Other settings (one run each)

| Setting | BM25F exhaustive | BM25F block-max WAND |
|---|---|---|
| Held-out queries, 1 thread | p50 26.5 ms, 38 q/s | p50 1.69 ms, 540 q/s |
| Training queries, 8 threads | p50 32.3 ms, 226 q/s | p50 1.57 ms, 4,083 q/s |
| Training queries, 1 thread, top 100 | p50 20.4 ms, 43 q/s | p50 2.29 ms, 349 q/s |

## What this shows and what it does not

- **The gain comes from skipping, not from a faster scorer.** Both paths call the same per-posting function.
  The common terms ("illegal", "parking", "noise", borough names) have posting lists of hundreds of thousands
  of entries; once ten good documents are held, most of their blocks cannot beat the tenth score and are skipped.
- **It shrinks as k grows** (top 100: about 8x), because the score to beat is lower and fewer blocks can be skipped.
- **Thread scaling improved.** Exhaustive search reached 5.4x on 8 threads; block-max WAND reached about 8x
  (4,083 vs 493 q/s in the same session; single runs are noisy by roughly 10%). That fits the earlier guess
  that exhaustive search was limited by memory bandwidth, since block-max WAND reads far fewer postings. It is
  consistent with that explanation, not proof of it; I did not measure memory traffic.
- **The queries are short and structured** (3–8 words from complaint type, street and borough). Long free-text
  queries with many common words would prune less. The 36 + 36 queries are the same synthetic sets used for
  quality, so this is a measurement on this workload, not a general claim.
- **Exhaustive numbers move between sessions** (the README's earlier 16.4 / 23.1 ms medians came from a
  different day). Compare paths only within one session, as the table does.

Raw output of every run in this file, including the identity check line: [`search_pruning_raw.txt`](search_pruning_raw.txt).

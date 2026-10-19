# Benchmark results

- Files: 12 monthly NYC 311 CSVs, 3,272 MiB total
- Machine: Intel64 Family 6 Model 198 Stepping 2, GenuineIntel, 24 logical CPUs, Windows-11-10.0.26300-SP0
- Repeats: 5 timed runs after 1 warm-up; warm OS file cache
- Python 3.12.10, pandas 3.0.6, pyarrow 26.0.0, DuckDB 1.5.6
- C++: g++ (MinGW-W64 x86_64-ucrt-posix-seh, built by Brecht Sanders, r4) 16.1.0, CMake Release (-O3)
- Every row below produced a report byte-identical to the pandas + pyarrow report.
- `scan` computes only these fixed aggregations; pandas and DuckDB are general-purpose engines.

| Implementation | Min (s) | Median (s) | vs pandas+pyarrow (min) | vs pandas+pyarrow (median) | vs DuckDB (min) |
|---|---:|---:|---:|---:|---:|
| pandas + pyarrow CSV reader | 17.245 | 17.702 | 1.0x | 1.0x | 0.3x |
| pandas (C engine) | 28.241 | 29.431 | 0.6x | 0.6x | 0.2x |
| DuckDB | 5.534 | 5.540 | 3.1x | 3.2x | 1.0x |
| scan, 1 thread | 2.422 | 2.445 | 7.1x | 7.2x | 2.3x |
| scan, 2 threads | 1.739 | 1.751 | 9.9x | 10.1x | 3.2x |
| scan, 4 threads | 1.094 | 1.110 | 15.8x | 16.0x | 5.1x |
| scan, 8 threads | 0.778 | 0.787 | 22.2x | 22.5x | 7.1x |
| scan, 16 threads | 0.619 | 0.627 | 27.9x | 28.2x | 8.9x |
| scan, 24 threads | 0.567 | 0.569 | 30.4x | 31.1x | 9.8x |

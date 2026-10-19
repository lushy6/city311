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
| pandas + pyarrow CSV reader | 17.804 | 18.233 | 1.0x | 1.0x | 0.3x |
| pandas (C engine) | 18.047 | 18.111 | 1.0x | 1.0x | 0.3x |
| DuckDB | 5.359 | 5.367 | 3.3x | 3.4x | 1.0x |
| scan, 1 thread | 2.404 | 2.421 | 7.4x | 7.5x | 2.2x |
| scan, 2 threads | 1.738 | 1.752 | 10.2x | 10.4x | 3.1x |
| scan, 4 threads | 1.125 | 1.133 | 15.8x | 16.1x | 4.8x |
| scan, 8 threads | 0.805 | 0.826 | 22.1x | 22.1x | 6.7x |
| scan, 16 threads | 0.698 | 0.699 | 25.5x | 26.1x | 7.7x |
| scan, 24 threads | 0.646 | 0.653 | 27.6x | 27.9x | 8.3x |

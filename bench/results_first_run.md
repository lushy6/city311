# Benchmark results

- Files: 12 monthly NYC 311 CSVs, 3,272 MiB total
- Machine: Intel64 Family 6 Model 198 Stepping 2, GenuineIntel, 24 logical CPUs, Windows-11-10.0.26300-SP0
- Repeats: 5 timed runs after 1 warm-up; warm OS file cache
- pandas 3.0.6, Python 3.12.10
- Every row below produced a report byte-identical to the pandas report.

| Implementation | Min (s) | Median (s) | Speedup vs pandas (min) | Speedup vs pandas (median) |
|---|---:|---:|---:|---:|
| pandas + pyarrow CSV reader | 13.995 | 16.880 | 1.0x | 1.0x |
| pandas (C engine) | 28.488 | 28.849 | 0.5x | 0.6x |
| DuckDB | 5.456 | 5.618 | 2.6x | 3.0x |
| scan, 1 thread | 2.415 | 2.424 | 5.8x | 7.0x |
| scan, 2 threads | 1.751 | 1.754 | 8.0x | 9.6x |
| scan, 4 threads | 1.103 | 1.112 | 12.7x | 15.2x |
| scan, 8 threads | 0.783 | 0.790 | 17.9x | 21.4x |
| scan, 16 threads | 0.664 | 0.666 | 21.1x | 25.3x |
| scan, 24 threads | 0.644 | 0.648 | 21.7x | 26.0x |

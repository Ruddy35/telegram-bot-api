| read | samples | p50 us | p90 us | p99 us | mean us |
|---|---:|---:|---:|---:|---:|
| O_DIRECT 4 KiB random | 3000 | 28.8 | 32.7 | 43.6 | 29.9 |
| O_DIRECT 16 KiB random | 3000 | 37.7 | 40.2 | 56.8 | 37.6 |
| O_DIRECT 64 KiB random | 3000 | 58.2 | 61.2 | 79.5 | 57.4 |
| buffered 4 KiB, page cache cold, default readahead | 3000 | 30.0 | 33.1 | 48.4 | 31.1 |
| buffered 4 KiB, page cache cold, FADV_RANDOM | 3000 | 31.0 | 35.3 | 51.3 | 32.5 |
| buffered 4 KiB, page cache hit | 30000 | 0.5 | 0.7 | 2.7 | 0.6 |
| buffered 64 B (one record), page cache hit | 30000 | 0.3 | 0.4 | 0.6 | 0.3 |

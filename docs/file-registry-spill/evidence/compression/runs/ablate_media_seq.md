| format | unit | codec | raw B/rec | stored B/rec | ratio vs raw | comp MB/s | comp krec/s | warm p50 us | warm p99 us | cold p50 us | cold p99 us | DDict KiB | CDict KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| variant | C1 per-record B/rec | C2 4K raw B/rec (records only) | C2 4K stored, none | C2 4K stored, lz4 | C2 4K stored, zstd-3 |
|---|---:|---:|---:|---:|---:|
| all tricks | 63.5 | 36.6 | 38.7 | 36.4 | 35.3 |
| - same-remote ref | 63.5 | 62.7 | 64.8 | 39.3 | 37.5 |
| - same-owner ref | 63.5 | 39.5 | 41.5 | 38.2 | 36.2 |
| - canonical remote_name | 86.5 | 59.9 | 61.9 | 46.8 | 42.9 |
| - path tokens (prefix once, file_N) | 75.1 | 48.4 | 50.5 | 38.9 | 37.6 |
| - FileId delta (absolute varint) | 63.5 | 38.6 | 40.7 | 38.4 | 36.9 |
| varints+flags only | 98.2 | 102.2 | 104.3 | 56.2 | 51.1 |

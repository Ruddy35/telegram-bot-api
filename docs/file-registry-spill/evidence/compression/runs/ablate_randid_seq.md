| format | unit | codec | raw B/rec | stored B/rec | ratio vs raw | comp MB/s | comp krec/s | warm p50 us | warm p99 us | cold p50 us | cold p99 us | DDict KiB | CDict KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| variant | C1 per-record B/rec | C2 4K raw B/rec (records only) | C2 4K stored, none | C2 4K stored, lz4 | C2 4K stored, zstd-3 |
|---|---:|---:|---:|---:|---:|
| all tricks | 56.3 | 33.1 | 35.2 | 33.0 | 31.9 |
| - same-remote ref | 56.3 | 56.1 | 58.2 | 35.5 | 33.8 |
| - same-owner ref | 56.3 | 35.4 | 37.5 | 34.4 | 32.6 |
| - canonical remote_name | 79.6 | 56.6 | 58.7 | 45.5 | 41.3 |
| - path tokens (prefix once, file_N) | 65.7 | 42.5 | 44.6 | 35.1 | 33.9 |
| - FileId delta (absolute varint) | 56.3 | 35.1 | 37.2 | 35.1 | 33.6 |
| varints+flags only | 89.0 | 93.0 | 95.1 | 54.2 | 48.3 |

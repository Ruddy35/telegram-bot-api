| format | unit | codec | raw B/rec | stored B/rec | ratio vs raw | comp MB/s | comp krec/s | warm p50 us | warm p99 us | cold p50 us | cold p99 us | DDict KiB | CDict KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| path coding (records with a local location: 80162 of 700000) | bytes per path |
|---|---:|
| absolute literal | 89.9 |
| files directory prefix stored once (1-byte prefix id + rest) | 25.5 |
| front coding vs previous local path (whole stream) | 28.6 |
| front coding vs previous local path, reset per 4 KiB block | 33.1 |
| C1 tokens (mode byte + varint file number / prefix-relative rest) | 9.0 |

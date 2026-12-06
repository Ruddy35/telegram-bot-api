| format | unit | codec | raw B/rec | stored B/rec | ratio vs raw | comp MB/s | comp krec/s | warm p50 us | warm p99 us | cold p50 us | cold p99 us | DDict KiB | CDict KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| C1 field group | B/rec (avg over all records) | share |
|---|---:|---:|
| remote identity (file_reference + id + access_hash [+ dialog source]) | 41.5 | 74% |
|   of it fixed-width high-entropy bytes (file_reference, id, access_hash) | 39.3 | 70% |
| remote_name (mode byte + literal when not canonical) | 3.4 | 6% |
| local path tokens | 1.0 | 2% |
| local mtime_nsec (raw 8 bytes) | 0.9 | 2% |
| owner_dialog_id (varint) | 4.0 | 7% |
| size (varint) | 2.4 | 4% |
| flags, type/dc, generate, url, extra FileIds | 3.1 | 6% |
| total | 56.3 | 100% |

C2 4K: records sharing the remote identity of the previous record in the block: 54.5%; same owner: 45.4%; with extra FileIds: 3.49%

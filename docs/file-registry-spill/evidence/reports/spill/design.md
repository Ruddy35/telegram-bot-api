# Design: cutting TDLib file-registry memory in the Bot API server

Label: design. Evidence directory: `$SCRATCH/spill/` (subdirectories `feasibility/`, `memory/`, `compression/`, `io/`, `latency/`, and `design/` for this document's own benchmark). REPORT.md was not written because the harness refuses report files from subagents; this text is the report. Paths below are relative to `src-pr3/td/td/telegram/` unless they say otherwise. "(est.)" marks an estimate; every other number was measured, by the research labels or by me.

---

## 0. Summary

* **Spilling cold FileNodes works, and the hook is small.** Every node access goes through `FileManager::get_file_node_raw` (files/FileManager.cpp:2682-2694). The feasibility prototype restored 300,000 spilled nodes and merged 150,000 of them inside a real offline TDLib instance, with 0 mismatches (feasibility/proto/run_300k_final.txt).
* **The disk part should not be on the hot path.** Every restore runs synchronously on scheduler 0, the thread of all bots, and one request can need 240-400 restores. Measured disk tails reach 33 ms at p99.99, and one stall took ≥1.7 s. The fork's latency gate allows at most about 1 ms of restores per TDLib event. A compact record in RAM restores in about 1 µs and keeps about 94% of what a disk spill saves.
* **What the proposal leaves resident is mostly index, and it can go too.** About 208 B per remote location sits in the `std::map` indexes, 40 B per FileId in `file_id_info_`, and 8 B per slot. A 96-bit fingerprint index costs 22 B per key (my measurement: 208 → 22.1-22.4 B/key, 5-7x faster lookups). Storing FileIdInfo inline saves 32 B per FileId.
* **Recommended plan:** (0) fix the counters and measure; (1) FileIdInfo inline, and no `file_reference_` copy in the map keys; (2) a fingerprint index instead of the three `std::map`s; (3) a cold tier of compact records in RAM; (4) optionally, and only when gated, a disk tier for the coldest blocks.
* **Expected result (est.).** On the reference workload (700,056 live nodes; measured registry 606.2 MiB) the registry drops to about 72 MiB, i.e. -88%, about 107 B per file. The user's spill-only forecast is 297 MiB. If the user's 800 MiB snapshot is right, the registry would be about 72-78 MiB and the whole heap about 720 MiB, against the forecast of 943 MiB.
* **Caveat 1: the absolute numbers.** The user's absolute numbers do not reproduce: realistic content costs 602-703 B per node, against the user's 818 B. Stage 0 must settle this before the savings are quoted.
* **Caveat 2: used heap is not RSS.** On glibc the freed heap is reused, not returned: RSS changed by +0.0 MiB, and malloc_trim returned 2.3 MiB. Container memory falls only by slower growth, or immediately under jemalloc (measured -215 to -319 MiB RSS).

---

## 1. Verdict on the proposal as stated

### What is right

| Claim | Evidence |
|---|---|
| A single access point makes transparent spilling possible | `FileNodePtr` holds only {FileId, FileManager*} (files/FileManager.h:245-258); `get`/`operator->`/`operator bool` go through `get_unsafe` → `get_file_node_raw` (FileManager.cpp:560-577). The `const` accessors reach it through `const_cast` (FileManager.h:964-969). Nothing outside FileManager.{h,cpp} names FileNode. Prototype: 300k spilled and restored plus 150k merges, 0 mismatches, 0 changed ids (feasibility/proto/run_300k_final.txt) |
| Integer FileIds must stay valid, so a locator must stay in RAM | RESTARTS.md:14. FileIdInfo::node_id_ maps FileId → node id (FileManager.h:830-834). Node ids are never reused (FileManager.cpp:4768-4773) |
| A last-access time can be kept per node | sizeof(FileNode) = 464 B; the last member ends at byte 460, so 4 B of tail padding are free (measured independently by feasibility, memory and latency) |
| Free memory only after the copy is safe | Correct. In RAM: encode, verify, then free. On disk: free only after the write is acknowledged (§3.12) |
| One mechanism for all file types | Correct, provided the record covers all location variants and in-flight nodes are excluded (§3.4) |

### What is wrong, unproven or risky

| Issue | Evidence |
|---|---|
| **Disk reads would block every bot.** Every restore happens inside a synchronous accessor on scheduler 0 | 392 synchronous `file_manager->X(` call expressions outside files/ (feasibility/callers_outside_files.txt); 154 `get_file_view(` call sites. All Td instances run on scheduler 0 (docs/architecture/README.md:103) |
| **Bursts break any disk budget** | `get_sticker_set_object` loops over all stickers (StickersManager.cpp:2391-2400) with 2-3 file nodes each; `getCustomEmojiStickers` takes up to 200 ids (StickersManager.h:486). So 240-400 restores in one event |
| **"Well under a second" is the wrong target, by 3-6 orders of magnitude** | Fork gate (latency_ab.py): p99 +0.5 ms, p99.9 +1 ms. Measured on the real server: 1 ms × 10/s passes; 10 ms × 1/s, 2 ms × 20/s and 1 ms × 100/s fail. A 400-read burst at 1.1/s gave p99 +14 ms (latency/ab/*.txt). Disk under writes: p99.99 33.4 ms, max 49.9 ms (latency/fio/mixed.txt); one synchronous read stalled ≥1.7 s (latency/stats/nvme_r100.*) |
| **The indexes are left resident and become the largest item** | remote `std::map` 208 B per key (160 B node + 48 B copy of `file_reference_`), local 208-224 B, FileIdInfo 40 B per FileId (memory/runs/default.txt; feasibility/bench). After the user's spill, 226 of the 606 MiB registry remain (37%), most of it indexes. An "on-disk lookup index" would add a second I/O per miss |
| **The absolute numbers do not reproduce** | Node plus owned heap is 602-703 B per node over all mixes, 618 B in the default mix, against the user's 818 B. At realistic content, 95% spill frees about 392 MiB of nodes, not 503 MiB. The user's numbers fit only with about 925k live nodes, or if the profile attributed index memory to nodes (allocations made inside FileManager code: 816.7 B per node) (memory/runs/*.txt) |
| **The counters used to size the problem are wrong** | td-patch 0001:201 `remote_file_location` = `remote_location_info_.size()`, which is always 0 for bots (`keep_exact_remote_location()` is `!is_bot`, Td.cpp:1126-1128). 0001:200 `file_node` = `file_nodes_.size()` counts slots: 806,064 slots for 700,056 live nodes |
| **Used heap is not RSS** | glibc: freeing 392 MiB moved RSS by +0.0 MiB; malloc_trim(0) returned 2.3 MiB and took 282 ms. The surviving 32 B FileIdInfo chunks touch 151,925 of 152,600 pages. jemalloc returned 215-319 MiB at once. A disk spill file's page cache is charged to the cgroup (measured in a cgroup v1 test; reclaimable) |
| **Compressing single records gains little** | 70% of a compact record (39.3 of 56.3 B) is high-entropy id, access_hash and file_reference. Generic codecs on TL get 1.11-1.21x. The best generic result on TDLib's format (38.7 B/rec, zstd-19 + 64 KiB dictionary, cold p50 76 µs) is larger than an uncompressed structured block (35.2 B/rec, cold p50 0.85 µs) (compression/runs/main_mixed_seq.md, bench2_c2_mixed_seq.md) |
| **Compression that adapts to disk type or CPU load has no payoff** | Encoding costs ≤1 µs per record for every sensible codec, and restore cost is fixed by the format (compression/runs/encspeed_mixed.txt) |
| **Two preconditions in the proposal are unnecessary** | `pin_flag_` only controls recycling of FileIds (FileManager.cpp:1633-1651). FileView resolves its node again on every access, so live FileView holders do not block eviction |
| **A read error would crash the whole process** | Accessors cannot fail: `FileNodePtr::get` CHECKs (FileManager.cpp:560-564) |

---

## 2. Where the memory is (reference workload, measured)

`memory/fm_mem --download=0.30 --upload=0.05` with real FileNode objects and real map value types (memory/runs/default.txt): 700,056 live nodes, 715,835 FileIds, 806,064 node slots, 806,063 index keys.

| Component | MiB | B per live node | Removed by |
|---|---:|---:|---|
| FileNode objects (480 B chunk) | 320.5 | 480.0 | Stage 3 |
| strings and vector owned by nodes (`file_reference_` 48, `remote_name_` 42.3, path 15.8, `file_ids_` 32) | 92.2 | 138.1 | Stage 3 |
| FileIdInfo chunks (24 → 32 B) | 21.9 | 32.7 | Stage 1 |
| WaitFreeVector slots (`file_nodes_`, `file_id_info_`) | 11.9 | 17.8 | stays |
| remote map nodes (152 → 160 B) | 106.8 | 160.0 | Stage 2 |
| `file_reference_` copies in remote map keys | 32.0 | 48.0 | Stage 1 |
| local map nodes plus path copies | 20.3 | 30.3 | Stage 2 |
| **Registry** | **606.2** | **908.1** | |

Media objects outside FileManager are never freed and this project does not touch them: GeneralDocument 160 B, Video 312 B, Audio 224 B, Sticker 248 B, PhotoSize 48 B, plus strings (memory/runs/sizes2.txt). Graceful restarts release them.

---

## 3. Recommended architecture

### 3.1 Overview

```
FileId --file_id_info_ (inline 8 B)--> node id --file_nodes_ slot (8 B, tagged)--+--> FileNode*  (hot: as today, + last_access_ in padding)
                                                                                   +--> cold locator {block, record, FromServer bit}
                                                                                          |
                                                                block table (16 B / 4 KiB block): RAM block ptr | disk offset (optional tier)
                                                                                          |
                                                    RAM tier: 4 KiB C2 blocks in 64 KiB malloc'ed slabs (default)
                                                    disk tier: same 4 KiB blocks in an O_TMPFILE (optional, gated)

location --FpIndex (96-bit fingerprint -> FileId, 16 B slots)--> FileId   (replaces the three std::maps)
```

### 3.2 Hook and invariants

* **Restore point.** `get_file_node_raw` (FileManager.cpp:2682-2694) is the only restore point. If the slot is tagged cold, it calls `restore_node(node_id)`, stores the new `unique_ptr<FileNode>` in the slot, stamps `last_access_` and returns the pointer.
* **No restore just to test existence.** `FileNodePtr::operator bool` (FileManager.cpp:575-577) returns true for a cold-tagged slot without restoring.
* **The register_remote hit path reads a cached bit.** It reads `get_file_node(other_id)->remote_.full_source` (FileManager.cpp:1777). It instead reads the FromServer bit cached in the cold locator, so seeing an already known file again needs no restore. The node is frozen while cold, so the bit is exact.
* **Invariant: a restore never evicts.** Spilling runs only in its own timer event. Then raw `FileNode*` locals and pointers into locations, which live within one synchronous call (get_file_object FileManager.cpp:4110; FileView::get_full_remote_location FileManager.cpp:970-979), stay valid. Writing a slot never moves other slots: WaitFreeVector reallocates only on `push_back`.
* **The record becomes dead on restore.** The restored node is hot again, and a later sweep writes a new record. merge() therefore needs no extra work: it restores both sides before `file_nodes_[...] = nullptr` (FileManager.cpp:2442).

### 3.3 What stays in RAM per spilled node

| Item | Bytes | Note |
|---|---:|---|
| FileIdInfo (inline, per FileId) | 8 | `node_id_` int32 plus `pin_flag_`. `file_info_` is dead under `STORE_FILE_INFO = false` (FileManager.h:651) |
| `file_nodes_` slot | 8 | tagged value: bit0 cold, bit1 `full_source == FromServer`, 12 bits record index, 50 bits block number. Replaces `unique_ptr`, so the locator costs 0 extra bytes |
| C2 record | 35.2 (est.; 22-38 MiB per 665k) | synthetic data. 56.3 B for a self-contained C1 record. Depends on the real length of file references |
| index keys (unchanged mapping) | 22.1 per key, 1.15 keys per file | FpIndex, measured (§3.11) |
| block table | ≈0.14 | 16 B per 4 KiB block |
| last-access time | 0 | hot nodes only, in the padding |

Total for a cold file ≈ 76 B (est.), against 908 B today. A file whose record went to the optional disk tier keeps ≈ 43 B in RAM (est.).

### 3.4 Eligibility (checked at spill time)

A node may be spilled when all of the following hold:
* `download_id_ == upload_id_ == generate_id_ == 0`;
* all six priorities are 0;
* `is_download_started_`, `generate_was_update_` and both `*_was_update_file_reference_` are false;
* none of its FileIds is in `file_download_requests_`, `file_upload_requests_` or `pending_user_file_downloads_` (FileManager.h:841, 857, 868);
* `local_` is Empty or Full, `remote_.partial` is null, `encryption_key_` is empty and `pmc_id_ == 0` (always for bots: no file DB, Client.cpp:9792).

Nodes in any other state stay hot; they are rare and active.

The record carries the rest instead of requiring it to be clear:
* the locations, `full_source` and `is_full_alive`;
* `generate_`, `size_`, `expected_size_`, `remote_name_`, `url_` and `owner_dialog_id_`;
* `file_ids_`, `main_file_id_` and its priority;
* `upload_pause_`, the download offset and limit, `ignore_download_limit_` and `local_ready_prefix_size_`;
* the dirty, changed, `get_by_hash_`, `can_search_locally_`, `need_reload_photo_`, `need_load_from_pmc_` and `upload_prefer_small_` flags;
* `last_successful_force_reupload_time_`.

This is the field classification from feasibility. `upload_pause_` can stay set after `on_upload_ok` (FileManager.cpp:4952-4970). `pmc_changed_flag_` is never cleared for bots (FileManager.cpp:864-898).

Guards:
* `static_assert(sizeof(FileNode) == 464)`;
* a round-trip test over randomized nodes;
* **verify-on-spill**, on by default: encode, decode and compare with the node before freeing. Then a restore can never meet a record that did not round-trip.

A node that fails the check gets a "never spill" bit (1 bit of the 32-bit `last_access_`) and is counted.

### 3.5 Sweep: who, when, how much

* **Timer.** The sweep is a FileManager actor timer armed in `init_actor` (FileManager.cpp:1322); FileManager has no `timeout_expired` today. It ticks every 100 ms.
* **Budget per tick.** Each tick stops at ≤1 ms of work, i.e. about 1,000 spills. Spill CPU was measured at 0.27-0.51 s per 300k nodes (0.9-1.7 µs per node). A full scan of 700k slots in order costs 6-7.7 ms, so it is spread over ticks.
* **Clock.** `access_epoch_` is a uint32 counter of minutes, incremented by the timer. `get_file_node_raw` stores it into `last_access_` (9 ns per access including the cache miss, measured; no clock read). The sweep sets 0 (never stamped) to the current epoch.
* **Order.** The sweep walks node ids in ascending order, which is registration order. This keeps the sizes of one photo and a document with its thumbnail adjacent. The C2 format depends on it: shuffled order gives 63.4 instead of 35.2 B/rec (compression/runs/c2_mixed_shuf.md).
* **Backlog.** The initial backlog of 665k nodes drains in about 70 s at 10k nodes/s (est.).
* **Small instances.** Instances with fewer than `min_nodes` live nodes (default 20,000) never spill, so small bots pay nothing.

### 3.6 Record format and compression decision

* **Format: C2 from the compression label** (compression/compact.h, round-trip-tested on 700,000 records).
* **Block layout:** a 4 KiB block with a header {format version u8, codec u8 (0 = raw), count u16, CRC32C u32, base node id u32}, `u16 offsets[n+1]`, then the records.
* **Record contents:** varint node-id delta (needed for compaction and relocation), flag bits, a "same remote identity as previous record" reference and a "same owner as previous" reference (chains cut every 16 records), canonical `remote_name` rebuilt from id and type (PhotoSize.cpp:131, DocumentsManager.cpp:512-518), local paths as type + `file_N` tokens with the files directory stored once (Client.cpp:9770 ignore_file_names; FileLoaderUtils.cpp:106-118, 255-257), varints, and an extension TLV for rare fields.
* **Size and speed:** 35.2 B/rec stored; restore by decoding in place: warm p50 0.67 / p99 1.39 µs, cold p50 0.85 / p99 2.41 µs (compression/runs/bench2_c2_mixed_seq.md). The full restore inside TDLib, including FileNode construction, was p50 1.01 / p99 2.13 µs with the bigger TL record (feasibility, RAM backend).
* **No zstd:** it saves 10% (31.8 B) for 7.7x the cold decode time (6.55 / 17.2 µs) plus a 648 KiB CCtx.
* **No dictionaries:** they save about 1.7 B/rec on C2 and cost 14-29 µs cold.
* **No TDLib FileData/TL:** 155 B/rec, an always-zero `pmc_id_`, needs `G()->td()` for file sources (FileData.hpp:62-67), and lacks `file_ids_`, `main_file_id_`, `full_source` and `is_full_alive`.
* **Codec byte reserved.** It is kept for a later LZ4 flag, to be used only if production data shows a saving of 10% or more (LZ4 measured 33.0 B/rec, cold 2.67 µs).

### 3.7 RAM tier storage

* **Blocks in slabs.** Blocks of 4 KiB sit in 64 KiB slabs from `malloc`, with no allocation per record. Using malloc means the fork's HeapSampler attributes them to the bot exactly, so `--tdlib-restart-bot-memory-limit-mib` keeps working.
* **Open block.** One open block per instance; records are appended to it.
* **Block table.** Entries `{ptr | disk offset, live u16, created_epoch u32}`.
* **Compaction.** Inside the same tick budget: when a block's live count drops below 50%, its live records are decoded and re-encoded into the open block (about 1.5 µs per record, est.), their slots are re-pointed through the stored node-id deltas, and the block goes to a free list. Dead records arise only from restores, so with a long T the garbage is small.
* **Backpressure.** Spills are bounded by the tick budget; restores are unbounded but cost about 1 µs each. If slab allocation fails, that tick spills nothing.

### 3.8 Read path and latency

| Source | Latency per restore | Max sustained at 1% of scheduler 0 | Max per event at 1 ms | Basis |
|---|---|---|---|---|
| RAM tier | p50 0.7-1.0 µs, p99 1.4-2.4 µs | ~8,000/s | ~800 | measured (compression, feasibility, latency) |
| disk tier, page-cache hit | +0.5-0.84 µs | ~8,000/s | ~800 | io: warm pread |
| local NVMe | ~45 µs (this VM: 28-80 µs) | ~140-220/s | 7-14 | vendor QD1 22K IOPS; io/latency fio |
| SATA SSD | ~77 µs | ~67-130/s | 2-6 | vendor 13K IOPS QD1 (est. range) |
| cloud io2 / gp3 | <500 µs / single-digit ms | 5-20/s | 0-2 | AWS docs |
| HDD | ~12 ms (est.) | fails at 1/s | 0 | 10 ms × 1/s failed the gate (measured) |

A cold getStickerSet (240-400 restores) costs 0.3-0.5 ms from RAM (est.). From disk it costs 17-60 ms on NVMe, 0.1-0.8 s on network block storage and 1.2-6 s on HDD (latency label, est.).

### 3.9 Errors

| Event | Behaviour |
|---|---|
| Slab allocation fails | that tick spills nothing; counter |
| Verify-on-spill mismatch | node not spilled, marked never-spill; log once with the field diff; counter (alert if > 0) |
| Decode failure at restore | cannot happen by construction; LOG(FATAL), as the existing CHECK at FileManager.cpp:560-564 would |
| Disk tier: ENOSPC or EIO on write | RAM copy kept (freed only on acknowledgement); disk tier disabled for the instance; counter |
| Disk tier: EIO or CRC mismatch on read | fatal, because the accessor cannot fail and the fingerprint index cannot rebuild a location. This is the main reason the disk tier is optional |

### 3.10 Close, restart, graceful restarts

* **Destructor.** `~FileManager` already destroys the containers on the GC scheduler (FileManager.cpp:1334-1337). The cold store's slabs, the block table and the disk fd go into that call.
* **hangup.** `hangup` touches only nodes with active queries (FileManager.cpp:5386-5428), and those are never cold.
* **Graceful restart.** A graceful restart (RESTARTS.md) destroys the instance, and the new instance starts with an empty cold store and a clock at 0. Nothing has to be migrated, and a crash leaves nothing behind.
* **Fewer memory restarts.** Spilling lowers the bot's growth rate (≈107 instead of ≈908 B per file at steady state, est.), so restarts triggered by memory limits become rarer by about that ratio. Restarts stay the only way to free media objects, users and chats.

### 3.11 Location indexes and file_id_info_ (task item 3)

**Stage 1, cheap.** These changes do not alter behaviour:
* **Map keys without `file_reference_`.** Build the remote map key without its `file_reference_`; the comparison ignores it (FileLocation.h:528-540). Measured 208 → 160 B/key.
* **FileIdInfo inline.** Make `file_id_info_` a pointer-stable chunked array of 8 B `FileIdInfo` instead of `WaitFreeVector<unique_ptr<FileIdInfo>>` (FileManager.cpp:4764). Each chunk must be allocated at full capacity, because WaitFreeVector's inner `std::vector` grows by reallocation, which would invalidate `FileIdInfo*` pointers (tdutils/td/utils/WaitFreeVector.h). Chunks grow geometrically from 64 to 32,768 entries, so tiny bots stay tiny. It saves 32 B per FileId (21.9 MiB at 716k ids) and removes 716k small chunks. In the memory test, with these chunks gone, malloc_trim returned 398 MiB of RSS (memory/runs/default.txt line 80).

**Stage 2: fingerprint index (FpIndex)** for `remote_location_to_file_id_`, `local_location_to_file_id_` and `generate_location_to_file_id_` (FileManager.h:894-896).
* **Key: a 96-bit seeded fingerprint of exactly the fields `operator==` compares.**
  * Remote: variant index, file type, dc. Plus the id for common files (FileLocation.h:171-176). For photos, the id, the compare type and, for compare types 2 and 3, volume_id and local_id (PhotoSizeSource.cpp:175-186). For web files, the url.
  * Local: type, path, mtime.
  * Generate: type, original path, conversion.
* **Value:** FileId as int32. For bots the remote part is always 0 (`remote_key` is set only in the `keep_exact` branches, FileManager.cpp:1761-1766, 1962-1968); CHECK it.
* **Exact map semantics.** Index entries keep the mapping key → FileId whatever the node's current state, exactly like the `std::map`. A hash verified against the node would diverge after merges, when the node's remote location changes. With a per-process random seed, the chance of any collision among 1M keys is ≈ n²/2^97 ≈ 6e-18 (arithmetic). False hits measured: 0 of 200,000.
* **Structure:** 256 shards, linear probing, 16 B slots, growth x1.25 at load 0.8. Rehash cost is bounded to one shard (about 3k entries).
* **Call sites to change** (FileManager.cpp): 1336, 1581-1582, 1655, 1677-1678, 1700, 1776, 1844, and the `register_location` lambda at 1950-1958 / 2009-2019. That lambda keeps a `FileId*` across `merge`, so the key must be looked up again after the merge.

**My measurement.** Command: `taskset -c 2 ./idx_bench 806063` in `spill/design/`, built with memory/flags.sh and the build-pr3 static libs, on 806,063 document keys with 29 B file references. Outputs are in idx_bench_run2.txt and run3.txt.

| Index | B/key | insert p50 | hit p50 (random) | miss p50 |
|---|---:|---:|---:|---:|
| `std::map<FullRemoteFileLocation,FileId>` (today) | 208.0 | 1.03-1.32 µs | 1.67 µs | 1.32 µs |
| same, key without `file_reference_` | 160.0 | 0.98-1.05 µs | 1.52 µs | 1.23 µs |
| `td::WaitFreeHashMap<Fp96,FileId>` | 52.1 | 0.10-0.12 µs | 0.29 µs | 0.16 µs |
| `td::WaitFreeHashMap<Fp96,int32>` | 41.7 | 0.08-0.11 µs | 0.29 µs | 0.16 µs |
| custom FpIndex, 16 B slots | 22.1-22.4 | 0.08-0.11 µs | 0.24 µs | 0.09 µs |

* All 300,000 hits were found and there were 0 false hits in every variant.
* Typical worst single inserts were 0.07-0.54 ms. Outliers of 1.5-2.9 ms appeared in different variants in different runs, including the map, so they are noise of the shared VM, not structural.
* Choice: FpIndex. It is about 80 lines and saves about 20 MiB more than WaitFreeHashMap per 800k keys. WaitFreeHashMap is an acceptable first step with no new container code.

**Remaining small items:**
* the `file_nodes_` slots: 8 B per node id ever created, 13% null after merges;
* `file_hash_to_file_id_` (4,697 entries in the reference workload);
* `remote_location_info_`, which is empty for bots.

### 3.12 Optional disk tier (Stage 4, gated)

The disk tier stores whole RAM-tier blocks, so demoting a block is a copy, not a re-encoding.
* **Ceiling.** It saves at most the record bytes: ≤22 MiB per 665k cold records (est.).
* **Not on by default.** Use it only if Stage 0-3 metrics show the cold store above about 10% of the process heap, on local NVMe or SATA SSD.

**File**
* One file per TDLib instance: `open(dir, O_TMPFILE|O_RDWR|O_CLOEXEC|O_NOATIME, 0600)`. It works on ext4, XFS and btrfs, including with O_DIRECT (io/res/fsprobe.txt). It is invisible to tmp cleaners and `du`, and its space is released on close or crash.
* Refuse tmpfs (`statfs` TMPFS_MAGIC: it is RAM, and fallocate zero-fills it). Warn on network file systems.
* `posix_fadvise(POSIX_FADV_RANDOM)`: 1.02x read amplification, against 1.39x by default.
* Never mmap it: read-around gives 12.7x amplification. Never read it with O_DIRECT: warm reads cost 44 µs instead of 0.5 µs from the page cache.

**Layout**
* Fixed 4 KiB, page-aligned block slots, one block per slot: one miss is one pread. Unaligned packing would cost about 1.1 I/Os per miss.
* The on-disk index is the block table in RAM (offset per block). There is no on-disk lookup index, so a miss is exactly one I/O.
* A free-slot bitmap reuses dead slots. Fixed-size slots cannot fragment.
* `FALLOC_FL_PUNCH_HOLE` on runs of free slots; supported on ext4, XFS and btrfs. COLLAPSE_RANGE is missing on btrfs and tmpfs.
* CRC32C per block.

**Write path**
* Scheduler 0 selects blocks older than `disk_delay` (default 7 days) and hands copies to an I/O actor on the GC scheduler (2).
* The I/O actor `fallocate`s in 64 MiB steps (0.4 ms per 256 MiB on ext4; ENOSPC shows up early) and writes ≥1 MiB batches with `pwritev`.
* It calls `fdatasync` once per batch: 1.5-1.9 ms, 1.00-1.02x write amplification on ext4/XFS, 1.16x on btrfs. This is not for crash safety; it surfaces writeback errors before the RAM copy is dropped. Then it acknowledges, and scheduler 0 swaps the block-table entry and frees the RAM block.
* Never fsync per record: ext4 6.0x, btrfs 37.7x write amplification.
* Backpressure: at most 8 MiB in flight; beyond that, demotion pauses and blocks stay in RAM.

**Read path**
* A synchronous 4 KiB pread on scheduler 0, CRC check, then the **whole block is promoted back to RAM**: neighbours such as a sticker set or the sizes of one photo come back together, and disk blocks never collect dead records, so there is no disk compaction.
* Asynchronous prefetch of the persistent ids of `getRemoteFile` and `inputFileRemote` at Td::run_request (Td.cpp:299) is possible (latency label), but it patches Td.cpp. It is Stage 5, and only for slower devices.

**Guard**
* A process-wide account of synchronous disk-restore time (a static: all instances share scheduler 0).
* If it exceeds `disk_budget_percent` (default 1%) of wall time over 60 s, demotion stops and blocks are promoted back as memory allows.
* Disk type is not detected: `/sys/.../rotational` reported 1 on a disk with 28-80 µs reads. Measured latency drives the guard.

**Per disk type**

| Disk type | Disk tier | Demote after |
|---|---|---|
| local NVMe or SATA SSD | allowed | 7 d |
| io2 | only with Stage 5 prefetch | — |
| gp3, HDD, network disks | off | — |

**Per file system**

| File system | Use |
|---|---|
| ext4 or XFS | recommended |
| btrfs | acceptable, because there is no fsync per record; `chattr +C` does not help |
| tmpfs | refused |

**OS tuning:** none.
* Mount options, journaling mode, `vm.dirty_*`, transparent huge pages and global readahead do not matter at this write rate (io label).
* Account for the page cache of the spill file: it is charged to the container's cgroup, but it is reclaimable (measured).

### 3.13 Memory and CPU budgets

| Item | Value |
|---|---|
| Cold file in RAM | ≈76 B (est.) |
| Hot file | 618 B (measured) + 31 B index and slots |
| Metadata per instance | block table ≈0.14 B per record; one open block (4 KiB); FpIndex shards |
| Spill CPU (one-time per file plus re-spills) | ≈1 µs per node |
| Restore CPU | ≈1-2 µs × R(T) |
| Scheduler-0 budget | ≤1 ms per event; ≤1% overall |

If 665k cold nodes are each touched once a day, R ≈ 7.7/s, i.e. ≈10 µs/s of scheduler 0 (est.).

### 3.14 RSS and the allocator

* **On glibc the saving appears as slower growth.** Freed 480 B chunks are reused by later allocations: 35k new nodes after a spill added 21.1 MiB of used heap but only 0.8 MiB of RSS (memory/runs/default.txt line 71). Where spilling runs from the start of an instance, the high-water mark follows the hot set plus about 76 B per file.
* **Immediate RSS return needs jemalloc.** HeapSampler forwards through `dlsym(RTLD_NEXT)` and is tested with jemalloc (VERIFICATION.md:16-18, 184-229). Measured: the same spill returned 215-319 MiB at once.
* **Do not add malloc_trim to the sweep.** On a 600 MiB heap it stalls scheduler 0 for 147-390 ms (memory/runs/trimlock.txt), also when called from scheduler 2 (ClientManager.cpp:232-236).

### 3.15 Metrics

All are exported through the existing once-a-minute `getMemoryObjectCounts` poll (td-patch 0001).

* **`tgbotapi_bot_tdlib_objects{type=...}`:**
  * `file_node` changes to live nodes (hot + cold);
  * new `file_node_cold` and `file_node_slot`;
  * `remote_file_location` is fixed for bots to `remote_location_to_file_id_` or FpIndex size;
  * new `generate_file_location`.
* **New per-bot metrics:**
  * `tgbotapi_bot_file_registry_bytes{part="hot_nodes_est|cold_records|cold_dead|index|file_id_info|slots"}`;
  * `..._file_node_spills_total`;
  * `..._file_node_restores_total{tier}` and `..._file_node_restore_seconds_total{tier}`;
  * a histogram of cold accesses per burst (accesses less than 100 µs apart, timed only on cold accesses; this avoids patching Td.cpp);
  * `..._file_node_accesses_total{idle_ge="1h|6h|24h|7d"}`;
  * `..._file_nodes_idle_ratio{idle_ge}` (4,096 sampled nodes per minute, 0.27-0.32 ms measured);
  * `..._file_spill_verify_failures_total`;
  * disk tier: bytes, misses and errors.
* **Existing server metrics to watch:** `tgbotapi_scheduler_lag_seconds{scheduler="0"}` and `tgbotapi_thread_disk_read_bytes_total{scheduler="0"}`; the latter stays 0 without the disk tier.

### 3.16 Configuration

Options are passed to TDLib with `setOption`, as `message_unload_delay` already is (Client.cpp:9784).

| Server option | Default | Meaning |
|---|---|---|
| `--tdlib-file-spill-delay-seconds` | 0 (off) | idle time T before a node is spilled. Start from Stage 0 data; 21600 is a first guess (est.) |
| `--tdlib-file-spill-min-nodes` | 20000 | instances with fewer live nodes never spill |
| `--tdlib-file-spill-verify` | on | encode/decode/compare before freeing |
| `--tdlib-file-spill-tick-budget-ms` | 1 | per 100 ms tick; covers spills and compaction |
| `--tdlib-file-spill-dir` | empty (no disk tier) | directory for the O_TMPFILE |
| `--tdlib-file-spill-disk-delay-seconds` | 604800 | block age before demotion |
| `--tdlib-file-spill-disk-budget-percent` | 1 | guard for synchronous disk restores |
| hidden test option: delay 0 | — | spill everything on every tick (stress test) |

---

## 4. Staged plan

Savings are for the reference workload (registry 606.2 MiB). The per-object savings carry over to production counts once Stage 0 provides them.

| Stage | Change | Registry after | Saving | Code (est.) | Risk |
|---|---|---:|---:|---|---|
| 0 | Fix the 0001 counters; `last_access_` in padding; idle-age sampling; cold-access counters and burst histogram; census of node bytes by type and file_reference length from 4,096 sampled nodes | 606.2 | 0 | 80-120 lines (FileManager, Requests.cpp) | low |
| 1 | FileIdInfo inline 8 B (pointer-stable chunks); remote map key without `file_reference_` | 552.3 | -53.9 MiB (21.9 + 32.0 measured components) | 40-70 lines | low; upstreamable |
| 2 | FpIndex instead of the three `std::map`s | 442.2 | -110.1 MiB (127.1 measured → 17.0 measured) | 200-250 lines, about 10 call sites | medium (equality must be exact; differential test against `std::map` in debug builds) |
| 3 | Cold RAM tier (C2 blocks, tagged slots, chunked sweep, verify-on-spill) | ≈72.5 | -369.7 MiB (392.0 freed, measured; 22.3 added, est.) | 450-650 lines; 25-35 existing lines touched (2682-2694, 575-577, 1777, slot writes 1664/1708/1795/1850/1938/2442, 1322, 1334-1337, FileManager.h:198) | medium-high; the prototype already passed 300k plus 150k merges |
| 4 | Disk tier (optional) | ≈50 | ≤ -22 MiB (est.) | 400-600 lines | high (I/O on scheduler 0, fatal reads) |
| 5 | Asynchronous prefetch at Td::run_request (only with Stage 4 on slow disks) | — | — | 150-300 lines in Td.cpp/Requests.cpp | high (another file, upstream churn) |

**Stage 0 go/no-go (≥7 days of metrics):**
* `idle_ratio{idle_ge=T} ≥ 0.9`;
* the census confirms or corrects the 618 versus 818 B per node;
* for Stage 4 only: `R(T_disk) × L ≤ 10 ms/s` and the largest burst × L ≤ 1 ms.

**Acceptance for Stage 3:**
* the latency_ab.py gate (VERIFICATION.md) passes with the delay-0 stress option, where every node is cold;
* the offline driver (feasibility/proto/driver with restart-test-fake-auth) gives 0 mismatches;
* `spill_verify_failures_total == 0` on a canary.

**Patch layout.** A new td-patch 0003 owns `files/FileManager.{h,cpp}` plus the new files. The README requires patches to change different files, so the `friend class Requests` hunk of 0001 (its FileManager.h change) moves into 0003, or 0001 calls a new `FileManager::get_memory_stats()`.

**Upstream churn.** class FileNode, `get_file_node_raw`, `register_remote` and `get_sync_file_node` have 0 changed lines from 1.8.41 to 1.8.71. merge has 5 (one next to :2442). From bc9c263 to 1.8.71 there are 9 commits and 91 lines in FileManager.cpp. But 2024 saw a 106-commit refactor, and the record codec must follow every FileNode field change. The static_assert catches size changes but not changes of meaning.

**Overall (est.).** The registry goes from 606 to about 72 MiB (-88%). With the user's own snapshot it would be about 72-78 MiB instead of the forecast 297 MiB, and the whole heap about 720 MiB instead of 943 MiB, if their 800 MiB registry figure holds.

---

## 5. Alternatives considered

| Alternative | Decision | Why |
|---|---|---|
| Graceful restarts (already in the fork) | **Keep as the backstop** | They free everything, including media objects, users and chats, with no cost per access. A restart delays the bot's requests by at most 0.52 s in the tests (RESTARTS.md), and it can be cancelled for busy bots. Spilling makes memory-triggered restarts rarer |
| Disk spill as proposed (synchronous) | **Reject as the primary tier** | Synchronous I/O on scheduler 0, bursts, tails, fatal read errors; it saves only ≈6% more than the RAM tier (§3.8, §3.12) |
| Compact cold tier in RAM | **Adopt (Stage 3)** | About 1 µs per restore and no new failure class; it keeps about 350 of the 370 MiB saving (est.) |
| Fingerprint index and inline FileIdInfo | **Adopt (Stages 1-2)** | They help hot and cold files alike, with no I/O and faster lookups (measured) |
| FileNode diet (split hot and transfer state) | **Defer** | About 190-240 B per node (est.), but about 290 field uses and heavy upstream conflict. After Stage 3 only about 5% of nodes are hot, so it would save about 11 MiB (est.) |
| zstd or LZ4 on records, dictionaries | **Reject** | The entropy floor and the structured format beat them (§3.6). Dictionaries make cold decode 2-4x slower |
| OS level: zswap, zram, MADV_PAGEOUT | **Reject as a mechanism; keep as an experiment** | glibc interleaving leaves 4.3-5.9% of cold bytes on pages with no hot byte when other objects are hot (model, io/res/interleave.txt). It needs host swap and compresses synchronously, 6.4 µs per page. A dedicated arena would mean serializing anyway. A zero-code process_madvise run in production would measure how page-cold the heap is |
| TDLib FileDb (`use_file_database`) | **Reject** | It only persists data and never evicts nodes. `load_from_pmc` is synchronous SQLite (FileManager.cpp:2696-2763) |
| Upstream TDLib change | **Propose Stage 1 upstream** | Key without `file_reference_` and inline FileIdInfo (dead `file_info_`) are pure memory fixes. A spill mechanism is bot-specific and unlikely to be accepted |
| jemalloc | **Recommend trying it in the Stage 3 rollout** | It turns the used-heap saving into immediate RSS (measured) and is already supported by HeapSampler |

---

## 6. Open questions to settle first

1. **What the production figures count.** 818 B per node against 602-703 B measured; the counters are wrong. The Stage 0 census answers it.
2. **The real file_reference length and entropy.** It sets record size within about 22-38 MiB per 665k records (est.). Dump about 100k production nodes into compression/rec.h's fields.bin layout and rerun the benchmark.
3. **R(T) and the burst sizes.** They decide T, and whether any disk tier could ever fit the budget.

## 7. Evidence index

* feasibility/proto/{run_300k_final.txt, prototype.diff, spill_proto.inc, driver.cpp}, feasibility/callers_outside_files.txt, feasibility/bench/results.txt
* memory/runs/{default,remote_only,download_all,upload_half,url_60,jemalloc_*,trimlock}.txt, memory/fm_mem.cpp
* compression/runs/{bench2_c2_mixed_seq,main_mixed_seq,ablate_mixed_seq,budget_mixed,c2_mixed_shuf,paths_mixed}.md, compression/compact.h
* io/res/ (fio JSON, fsprobe.txt, recread_*, pageout_*, interleave.txt)
* latency/{ab,fio,stats,bench}/ (latency_ab A/B runs, mixed.fio, sched0_sim)
* design/idx_bench.cpp and idx_bench_run{1,2,3}.txt (this document's index benchmark; run1 had a broken key-stripping variant and an unreserved timing vector, so run2/run3 are the valid ones)

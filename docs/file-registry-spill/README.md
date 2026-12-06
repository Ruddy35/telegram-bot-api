# FileNode RAM spill: consolidated implementation specification (Stages 0-3)

> **Frozen 2026-12-06** (branch `spill/frozen`, tag `file-registry-spill-v1`). To resume, start with [`RESUME.md`](RESUME.md).
>
> **Status:** specification only. Nothing in this directory is implemented or built; the fork's code is unchanged.
> Reports and measurements are in [`evidence/`](evidence/README.md); their index is §14.
> A reduced variant (Stage 3 only, no index compression, minimal code) is analysed in [`minimal-stage3.md`](minimal-stage3.md).

Version 2, 2026-12-06 (label: revise). Supersedes version 1 (label: synthesis).

This document replaces, for implementation purposes:
* the spill design (Dec 4) and its two critiques;
* the spill-related parts of the multi-core architecture work;
* the four follow-up analyses: core-stage3, index-stages-1-2, fork-integration and evidence-unknowns;
* version 1 of this specification, after review by three critics (TDLib correctness, implementability, performance and operations). Their 48 findings map to 39 defects RV-1 … RV-39 (§11). Each was checked against the code and evidence and is fixed here.

Where these sources disagreed, I checked the code and decided. Every decision is marked **Decision** and listed in §1.4.

**Conventions**
* **Code baseline.** TDLib bc9c263 (1.8.67, the submodule pin of the repository) with td-patches 0001 and 0002 applied. This is what CMake produces from the repository at HEAD 7afd9d2.
* **Path abbreviations.** `FM.cpp` and `FM.h` mean `td/td/telegram/files/FileManager.{cpp,h}`. Other TDLib paths are relative to `td/`. Server paths are relative to the repository root.
* **Line numbers** refer to the baseline. After Stage 0 is applied they shift, so every site also names its function.
* **Markers.** "(est.)" marks an estimate. Every other number was measured, and the evidence file is named. "evidence: X" means file X under `docs/file-registry-spill/evidence/` (§14).
* **Do not use the scratch trees as a baseline.** The scratch trees used during the research are not clean baselines (§11, EU-1/EU-2/SYN-8). Start from a fresh checkout of the repository plus `git submodule update --init --recursive` and CMake.

---

## 1. Summary

### 1.1 Goal
TDLib's FileManager keeps every file node in memory forever. On the user's server the bots' file registry holds about 800 MiB. Most nodes are never touched again: their file ids would be fetched from Telegram again after a restart anyway.

The goal is to keep nodes that have been idle longer than T as compact records in RAM. The live FileIds and their behaviour stay exactly as they are. Where memory is cheap to remove, the indexes that stay resident are also shrunk.

### 1.2 Answers to the user's three questions

**1. Did the reports survive?** Yes, all of them.
* The spill design, the TDLib-correctness critique and the performance and operations critique.
* The five research labels: feasibility, memory, compression, io and latency.
* The architecture design, with its disk report and critiques.
* The raw evidence: the prototype, the codec, the memory model, the benchmarks and the latency A/B runs.
* The unmerged Stage-0 draft.

The prototype was rebuilt against today's tree and re-run:
* 300k nodes spilled and restored, 150k merges;
* 0 mismatches, 0 changed ids or objects, clean close;
* restore p50 0.95 µs, p99 1.99 µs.

Evidence: rerun `run.log`.

**2. Do they contain everything needed?** The original Dec 4 reports alone do not. Built literally, they would have produced a codec that loses data and several crash paths. The follow-up analyses, version 1 and this revision found and closed these gaps:

* **The chosen record format (compact.h "C2") is not lossless on real FileNodes.** Measured on real `td::FileNode` objects (evidence: `rt_out.txt`), it:
  * reorders `file_ids_`;
  * drops `expected_size_` whenever `size_ != 0`;
  * drops 13 node fields, including `need_load_from_pmc_`, which is set on a typical bot node;
  * cannot express 5 of the 7 photo-source kinds that live nodes hold.

  The prototype's TL record loses the invalid-file-reference marker "#", which changes the persistent file_id (FileLocation.hpp:213-216; FileLocation.h:244-248). Fix: the C2+ format of §7.5.
* **Decoder crash paths.**
  * `PhotoSizeSource::get_file_type` is `UNREACHABLE()` for Legacy and FullLegacy (PhotoSizeSource.cpp:46-64), and the public photo constructor calls it (FileLocation.h:501-509). FullLegacy locations must therefore go through the TL kind (§7.5, SYN-5).
  * `store(PhotoSizeSource::Legacy)` is UNREACHABLE (PhotoSizeSource.hpp:19-22), and a new-version parse rejects Legacy and StickerSetThumbnail sources (PhotoSizeSource.hpp:186-197). Nodes with these sources are made ineligible before the oracle runs (RV-10). Live nodes cannot hold them today.
  * `get_file_type_class` is UNREACHABLE for None, Size and out-of-range values (FileType.cpp:246-250), and the photo constructor CHECKs `is_photo()`, which depends on the file type class (FileLocation.h:195-212, 507). The decoder validates the raw file type and its class before any TDLib call (RV-8).
* **FileManager has no access to the private members of `FullRemoteFileLocation`** (FileLocation.h:183-232) or of `FileEncryptionKey` (FileEncryptionKey.h:75-76). The prototype used `#define private public`. The production codec and oracle use public getters, `td::serialize` and the TL kind for web locations (SYN-2, RV-12).
* **Verify-on-spill as first designed would have accepted lossy records,** because `operator==` ignores access_hash and file_reference (D1). It is replaced by an exact per-member oracle, plus checks the oracle cannot make itself: decode status, exact consumed length, decoded node id and FromServer bit (RV-1).
* **Missing or wrong specifications, now specified:**
  * compaction liveness (D2), compaction re-pointing (`repoint_cold`, RV-3) and compaction failure paths (RV-4);
  * the slot destructor (D4) and the cold-store destructor (RV-6);
  * restore without setters (D5);
  * the record-size cap (D7);
  * five transfer priorities, not six (SE1);
  * a sweep budget per TDLib thread, not per instance (arch S1);
  * block selection before encoding, so a record never changes blocks after it is encoded (RV-2);
  * index-only addressing of cold blocks (RV-5);
  * pass frequency, and a stress mode that spills within about a second (RV-17);
  * option plumbing, defaults, clamps and reset (RV-27);
  * accumulation of metrics across graceful restarts;
  * patch ownership, with explicit per-patch file lists (RV-16);
  * a test seam (RV-15) and tests that actually exercise the spill, including FromServer nodes (RV-9, RV-18). The existing offline tests create 0 file nodes.
* **Stage-1/2 gaps:**
  * the fingerprint field list lacked the web dc and `DcId::is_external_`;
  * the hash must be a keyed PRF;
  * references into the maps are held across `merge()`;
  * the dead FileInfo classes block the 8-byte FileIdInfo.

  All were fixed, and the fixes were verified by an in-situ run (evidence: `stages-1-2.diff`, `heap_compare.txt`).
* **The Stage-0 draft works** (built; restart_test 18/18). It needs the 15 fixes in §4.7. The most important new one is the statistics sampler. It blocks scheduler 0 for 1.1-1.4 ms p50 and up to 3.6 ms per poll at 100k-700k nodes (evidence: `run700k.txt`, `run100k.txt`). It must be bounded and moved into the epoch tick (RV-31).

**3. Can it be implemented now?** Yes, in this order: Stage 0 → Stage 1a → Stage 2 → Stage 3.
* **Stages 0, 1a and 2** can be implemented now. Drafts exist for each, and each was built and run. Stage 0 additionally needs the bounded sampler and its cost gate (§4.8).
* **Stage 3** can be coded now from this document, and has two gates:
  * Before merge: the codec, fuzz, mutation and slot tests, a new offline driver test (T1) and a multi-instance lag benchmark (T2) must pass.
  * Before it is enabled in production: at least 7 days of Stage-0 metrics must confirm the idle share and choose T.
* **The disk tier stays rejected.**

### 1.3 Results in numbers

| Quantity | Value | Kind | Source |
|---|---|---|---|
| Registry, reference workload (700,056 live nodes, 715,835 FileIds, 806,064 slots) | 606.2 MiB (908 B per node) | measured, synthetic content | evidence: memory `runs/default.txt` |
| Node plus owned heap | 618.1 B (range 602-703 B over content mixes) | measured, synthetic content | `default.txt` |
| Production registry | about 800 MiB; 700,056 "nodes"; 818 B per node | user-reported; counting method unknown | research_feasibility.md |
| Unexplained part of 800 MiB | about 194 MiB (290 B per node) | arithmetic | crit_perf §1.3 |
| Stage 1a: inline FileIdInfo | 40.2 → 8.0 B per FileId; -21.9 MiB | measured | `fp_bench_run*.txt`, `default.txt` |
| Stage 2: FpIndex instead of 3 std::maps | 208 → 21.3-22.4 B per key; -142 MiB on reference (est. from measured parts) | measured per key | `fp_bench_run*.txt`, `idx_bench_run2/3.txt` |
| Stages 1a+2 in a real TDLib instance (364k files, 150k merges) | heap 365.3-366.2 → 293.7-293.8 MiB (-206 B per file); wall time of requests -14 to -19%; output identical | measured | `heap_compare.txt`, `run300k_*.txt` |
| Stage-0 draft statistics poll (4096 sampled slots), real TDLib instance | 700k nodes: p50 1.37-1.42 ms, max 3.59 ms; 100k nodes: p50 1.07-1.10 ms; `getMemoryObjectCounts` 0.04 ms | measured | `run700k.txt`, `run100k.txt` |
| Bounded Stage-0 sampling (256 slots per epoch tick, §4.3) | ≤0.15 ms per tick per instance (est., linear scaling plus census) | est.; gate §4.8 | §4.3 |
| Stage 3 record (C2+) | 37-49 B per record (est.); C2 measured 35.2 (ordered) / 39.2 / 46.9 (10% / 30% out of order) / 63.4 (shuffled) on synthetic data | est. / measured synthetic | compression `runs/`, `partial_0.1.md`, `partial_0.3.md` |
| Registry after Stages 1a+2+3 at 95% cold | ≈72-110 MiB | est. | index analysis (72), crit_perf (80-110) |
| Registry, Stage 3 alone / 1a+3 / 2+3 | ≈236 / ≈214 / ≈93 MiB | est. | index analysis §0 |
| Restore inside TDLib, prototype TL record | p50 0.95-1.01 µs, p99 1.99-2.13 µs | measured | `run_300k_final.txt`, rerun `run.log` |
| Restore inside TDLib, C2+ | 1.0-1.5 µs p50 (est.) | **not measured** | §7.16 |
| Spill per node with verify | 1.5-4 µs (est.); TL encode without verify measured 0.9-1.7 µs | est. / measured | `run_300k*.txt` |
| Sweep CPU | ≤1% of each TDLib thread (enforced budget) | design bound | §7.7 |
| Initial backlog drain, 665k cold nodes on one thread | 1.3-2.7 s of CPU, i.e. 130-270 s of wall time at 1% (est.) | est. | §7.16 |
| RSS on glibc after freeing 392 MiB of nodes (synthetic) | +0.0 MiB; malloc_trim returned 2.3 MiB in 282 ms | measured synthetic | `default.txt:64-69` |
| RSS in TDLib after the prototype spill (300k nodes) | +49.4 MiB with the prototype's RAM arena (one 80 MiB buffer); +0.1 MiB with its file backend. C2+ 4 KiB blocks not measured | measured (prototype) | rerun `run.log:15, 33` |
| RSS on jemalloc after freeing | default config: 0 MiB while idle, 428 → 294 MiB (≈31%) within 20 s when active; `background_thread:true`: 428 → 205 MiB (≈52%) within 10 s | measured synthetic | `je_default.txt`, `decay_out.txt` |

### 1.4 Decisions made in this document

| # | Decision | Alternatives rejected, and why |
|---|---|---|
| D-01 | Order S0 → 1a → 2 → 3, all TDLib changes in one new td-patch 0003; Stage 1b is skipped | 1b becomes dead code once Stage 2 stores no keys |
| D-02 | 0003 owns `FM.h`, `FM.cpp` and `td/telegram/files/FileLocation.h`. 0001 drops its `FM.h` hunk (`friend class Requests`) and uses public FileManager methods | Two patches on one file break the README regeneration recipe (FI-1, measured) |
| D-03 | **No new files in 0003.** FileLocationIndex goes into FM.h and FM.cpp; the codec goes into FM.cpp | A new file survives `git -C td checkout .` (FI-3, measured), **and `git diff` does not show untracked files**, so the README regeneration recipe would silently drop it (SYN-1) |
| D-04 | Generic statistics TL (name/value gauges and counters), designed once for Stages 0-3 | A fixed-field TL type needs a second schema change; every `td_api.tl` change rebuilds about 628 objects, 38 CPU-minutes (FI-21) |
| D-05 | Record format C2+ (§7.5): compact kinds for common, thumbnail, dialog-photo and the four "photo-other" sources; a TL kind for web, FullLegacy and anything unusual; exact flags and ordered `file_ids_` | Plain C2 is lossy; the TL-only record is about 151 B (3-4x larger) |
| D-06 | Verify-on-spill: decode status, exact consumed length, decoded node id, FromServer bit, and an exact per-member oracle (serialized forms). Always on, no option | `operator==` is lossy (D1); the oracle cannot see the node id (RV-1); an option would only allow turning the guard off |
| D-07 | One sweep budget per TDLib thread: 250 µs per 25 ms window (1%), minimum slice 50 µs, re-arm interval scaled by the number of active instances. Final constants come from T2 | 1 ms per 100 ms has the same share but a 4x longer block; the harm follows the block length (crit_perf §2.2: 10 ms × 1/s fails p99.9 at a 1.12% share, 1 ms × 10/s passes p99 at 1.14%) |
| D-08 | `min_nodes` default 1000 | 20,000 can exempt most of the registry (crit_perf §2.3); break-even is about 8 nodes (est.) |
| D-09 | Options `xfile_spill_delay`, `xfile_spill_min_nodes`, `xfile_spill_stress`. The server sends all three on every start (value or empty) and validates them; FileManager clamps them (§8.2) | Same prefix style as the existing `xallowed_update_types`; a patch to OptionManager.cpp adds a file for no gain |
| D-10 | `upload_pause_` set → node ineligible | It means `is_uploading()` (FM.cpp:1106-1108) |
| D-11 | `tdlib_objects{type="file_node"}` becomes live nodes (hot + cold); `file_node_slot` is added; `file_id` excludes recycled ids; `remote_file_location` counts the real map for bots (0 before). METRICS.md documents all three changes | The old values were bugs (`file_node` was 13% too high on the reference workload). The owner may override and keep the old meanings |
| D-12 | Dead FileInfo classes: `#if 0` plus `static_assert(!STORE_FILE_INFO)` | Deleting them is cleaner but makes the patch about 490 lines larger at every regeneration |
| D-13 | Stress mode (tests only) ignores age and `min_nodes`, uses a 50% budget, starts its first pass about 1 s after `init_actor`, and runs passes back to back | At 1%, 700k nodes take at least 140 s per pass (SYN-7); passes started only at 60-s epoch ticks make T1/T6 slow and T3 vacuous (RV-17) |
| D-14 | With the spill turned off at runtime (reachable through `setOption` in tests or an optional server switch, D-22), slices only free empty blocks: no spills and no compaction | The off switch must stop all non-trivial new code |
| D-15 | Census of node kinds and file_reference lengths added to Stage 0 | Needed to quote record size and coverage (EU-5) |
| D-16 | Restore-path containers never grow: the block lists are intrusive, and free-list pushes happen only in slices | No O(n) work on the restore path (EU-3, SYN-3) |
| D-17 | `remote_name` stored literally in v1 (no "canonical name" mode) | compact.h's canonical form is a synthetic assumption. It may be added later if the census shows it pays, and it must stay self-verifying |
| D-18 | Stage-0 sampling runs in the 60-s epoch tick (256 random slots per tick, 16-tick ring of sums). The poll only sums the ring | Sampling 4096 slots inside the request blocks scheduler 0 for 1.1-3.6 ms (RV-31); a smaller per-poll sample loses precision without a ring |
| D-19 | Test seam: `friend class FileManagerTestAccess;` in FileNode and FileManager (FM.h). The class is defined only in test translation units | `#define private public` stays forbidden; a public test API would widen FileManager for production code (RV-15) |
| D-20 | Photo sources Legacy and StickerSetThumbnail → ineligible (`unsupported_source`), checked before the oracle and encoder. FullLegacy → kind 7 | Kind 7 cannot represent them: store(Legacy) is UNREACHABLE and parse rejects both (RV-10) |
| D-21 | Compaction failure: the old record stays live, the block is marked uncompactable and leaves the compaction list, a counter is raised. A cold node is never moved back to hot by compaction | Making the node hot from the temporary decode changes the tier silently; retrying forever livelocks inside the budget (RV-4) |
| D-22 | Stage-3 rollback is a process (or shard) restart without the flag. A stat-port switch that sends `setOption("xfile_spill_delay", empty)` to live clients is an optional owner decision | Options are sent only at instance start (Client.cpp:9766-9786), and flags are parsed once, so no per-bot rollback exists (RV-38) |
| D-23 | Ineligibility is reported as per-pass gauges (`ineligible_nodes:<reason>`). Counters exist only for one-time events (verify, too_big, no_memory, compaction failures). too_big nodes go into `spill_rejected_` | Per-node counters re-incremented at every pass grow with pass frequency and answer nothing (RV-33); re-encoding a too_big node every pass wastes CPU |
| D-24 | Explicit per-patch file lists in td-patches/README.md, plus a patch-ownership test | The README recipe takes the file list from the old patch, so regenerating 0003 at Commit C would silently drop FileLocation.h (RV-16) |
| D-25 | Stage-0 idle thresholds 10 min, 30 min, 1 h, 6 h, 1 d and 7 d. T is evaluated at the smallest measured threshold ≥ T | The flag allows T from 10 min, and the default minimum uptime is 1 h (ClientParameters.h:127); without sub-hour thresholds, go/no-go has no data there (RV-35) |
| D-26 | The encoder targets a fixed (block, index). If the record does not fit, the block is closed, a new one opened, and the record re-encoded as record 0 (an anchor) | Encoding against the old block's context and appending to a new block fails verify at every rollover (RV-2); reserving 1 KiB headroom wastes about 25% of each block (est.) |

### 1.5 Readiness (detail in §13)
* **Ready now:** Stage 1a; Stage 0 with the fixes of §4.7 and the sampler cost gate (ready with caveats); Stage 2 with caveats; fork integration with the explicit file lists (§8.1).
* **Stage 3:** ready to implement, with caveats. Merge after the codec, fuzz, mutation and slot tests, T1, T2 and T3-T8. Enable after Stage-0 data and a canary.
* **Disk tier:** rejected.

---

## 2. Background

### 2.1 Where the memory goes (measured, synthetic content)

Reference workload: `fm_mem --download=0.30 --upload=0.05` with real FileNode objects and the real map value types (evidence: `default.txt`).

| Component | MiB | B per live node | Removed by |
|---|---:|---:|---|
| FileNode objects (464 B → 480 B chunk) | 320.5 | 480.0 | Stage 3 |
| Strings and vector owned by nodes: `file_reference_` 48, `remote_name_` 42.3, local path 15.8, `file_ids_` 32 | 92.2 | 138.1 | Stage 3 |
| FileIdInfo chunks (24 → 32 B) | 21.9 | 32.7 | Stage 1a |
| WaitFreeVector slots (`file_nodes_`, `file_id_info_`) | 11.9 | 17.8 | stays (8 B per slot) |
| Remote map nodes (152 → 160 B) | 106.8 | 160.0 | Stage 2 |
| `file_reference_` copies in remote map keys | 32.0 | 48.0 | Stage 2 (or 1b) |
| Local map nodes plus path copies | 20.3 | 30.3 | Stage 2 |
| **Registry** | **605.6 (606.2 measured delta)** | **907-908** | |

* sizeof(FileNode) is 464 B with alignof 8. The last member, `ignore_download_limit_`, sits at offset 459. Members are contiguous from 0 to 459, so there is no internal padding and 4 bytes of tail padding are free (evidence: `rt_out.txt`, feasibility `sizes/results.txt`).
* The counters of td-patch 0001 are wrong (verified in code):
  * `file_node` counts slots (Requests.cpp:3005).
  * `remote_file_location` reads `remote_location_info_`, which is always empty for bots (Requests.cpp:3006; Td.cpp:1126-1128).
  * `file_id` includes the reserved id 0 and recycled ids (Requests.cpp:3004; FM.cpp:4755-4766).
  * The rerun confirmed this on today's code: `file_node` = 450,001 for 300,000 live nodes; `remote_file_location` = 0 with 300,000 remote files.

### 2.2 Production snapshot versus the model
* The user reports about 800 MiB and 700,056 nodes (818 B per node). The model explains 606 MiB.
* Where the other ≈194 MiB lives decides the outcome: 82, 96 or 266 MiB of registry after all stages, i.e. a heap of 727-911 MiB (est., crit_perf §1.3).
* 700,056 may have come from the slot-counting `file_node` metric.
* Candidates:
  * profile attribution (816.7 B per node are "allocated inside FileManager code", `default.txt:29`);
  * FileReferenceManager;
  * longer strings.
* Stage 0 settles this (§4).

### 2.3 Why RAM and not disk
* Every restore runs synchronously inside an accessor on the TDLib thread that all bots share (scheduler 0, Client.cpp:8977-8980).
* One request can need 240-400 restores, for example a cold `getStickerSet` (StickersManager.cpp:2391-2410).
* The fork's latency gate allows about 1 ms of extra blocking per event.
* Measured disk tails: p99.99 33 ms and one stall of ≥1.7 s. A read error is fatal: `FileNodePtr::get` CHECKs (FM.cpp:559-563), and TDLib builds with `-fno-exceptions`.
* The architecture work's verdict (arch design §4.3) is "no disk tier now".
  * A disk tier would add only 32 MiB of saving per 1M files over the RAM tier.
  * It pays only for single-bot processes with ≥30M cold files on local NVMe or SATA SSD.
* A compact RAM record restores in about 1 µs and keeps about 94% of what a disk spill would save.

### 2.4 Unknown until production data exists
1. The idle share at T (go/no-go: ≥0.9 for ≥7 days).
2. R(T), the restore rate.
3. The location of the 194 MiB.
4. The real record size: file_reference length, out-of-order share, kinds.
5. The share of idle nodes that stay ineligible.
6. Instance uptime against T.
7. Whether RSS falls on the production allocator, and whether it rises temporarily when the cold store is built.

Stage 0 collects 1-6. The Stage-3 canary and T1 collect 7 (§9, §12).

---

## 3. Architecture overview

```
                 FileId (int32, live for the instance)
                    |
   file_id_info_[id].node_id_          (Stage 1a: inline 8 B FileIdInfo in pointer-stable chunks)
                    |
   file_nodes_[node_id] : FileNodeSlot (8 B; Stage 3)
        |                         |
   hot: FileNode* (bit0 = 0)   cold: tag {block, record index, FromServer bit} (bit0 = 1)
        |                         |
   FileNode (464 B + heap)     FileNodeColdStore: 4080-B blocks of C2+ records (slotted pages), owned and freed by the store
                                  restore = decode + construct; only in get_file_node_raw

   location -> FileId indexes: remote / local / generate
        Stage 2: FileLocationIndex (keyed SipHash-2-4, 96-bit fingerprint -> FileId; 16 B slots, 256 shards)

   FileManager::timeout_expired (scheduler 0, Td context):
        60 s access epochs and registry sampling (Stage 0) + spill passes, verify, compaction, block freeing (Stage 3),
        the Stage-3 work under one budget per TDLib thread
```

Principles:
1. **Single restore point.** Every node access goes through `FileManager::get_file_node_raw` (FM.cpp:2682-2694), whose only caller is `FileNodePtr::get_unsafe` (FM.cpp:570-573). FileView holds only a `ConstFileNodePtr` (FM.h:394), i.e. a FileId and a manager pointer, and re-resolves on every access.
2. **No eviction inside synchronous code.**
   * Spilling, compaction and block freeing run only in `FileManager::timeout_expired`.
   * Timeouts are delivered from the scheduler loop (`Scheduler::run_events` → `run_timeout` → `send_immediately(Event::timeout())`, Scheduler.cpp:565-584), never nested in another event.
   * Therefore a raw `FileNode*` stays valid for one synchronous call.
3. **Restores are transparent.** A restore writes only its own slot and allocates a new node. FileIds, pin flags, the indexes and FileReferenceManager are untouched.
4. **Bots only.** The spill is gated by `!file_db_ && !context_->keep_exact_remote_location()` (FM.cpp:1311-1313; Td.cpp:1126-1128).
5. **Losslessness is enforced at runtime.** Every record is decoded from its final bytes, and its status, consumed length, node id, FromServer bit and oracle string are compared with the node before the node is freed.

---

## 4. Stage 0: metrics, counter fixes and Stage-3-ready accessors

### 4.1 Purpose
* Fix the counters.
* Measure idle shares, idle accesses (≈ restores for T = threshold), memory parts and a census of node kinds.
* Introduce the accessor API that Stage 3 needs, so Stage 3 does not have to change call sites again.
* No behaviour change, and no measurable extra blocking of scheduler 0 (§4.8 gate).

### 4.2 Base: the unmerged draft
Evidence: `p0003.diff`, `p0001-new-parts.diff`, `server.diff`. These diffs are against pristine TDLib bc9c263, not against a tree with 0001 applied:
* `p0003` applies to the baseline with a 2-line offset in FM.h;
* `p0001-new-parts` replaces the corresponding parts of 0001 rather than adding to them.

fork-integration split them into a new 0001 and a new 0003 (evidence: `patchsplit/0001-new.patch`, `patchsplit/0003-file-registry.patch`). It verified that:
* real CMake applies all three patches and skips them on re-run;
* the README recipe reproduces each patch byte for byte;
* `0003` applies strictly to TDLib 1.8.71 (f10611ee);
* the full build passes: 628 steps, no new warnings;
* container-test passes;
* the metrics reach `/metrics` and survive a graceful restart;
* restart_test passes 18/18.

Evidence: `s0-build.log`, `s0-container.log`, `s0-metrics.log`, `s0-restart.log`.

What the draft does, and what is kept:
* **`last_access_`.** A `uint32 last_access_ = 0;` after `ignore_download_limit_` (after FM.h:197-198). It sits in tail padding, so sizeof stays 464.
* **Access epochs.** `access_epoch_` = whole minutes since `access_epoch_start_time_`, plus 1 (`ACCESS_EPOCH_DURATION = 60.0`).
* **Stamping.** The 5 node creation sites stamp (FM.cpp:1664, 1708, 1795, 1850, 1938). `get_file_node_raw` stamps through `on_file_node_access` when `last_access_ != access_epoch_`.
* **Idle-access counters.** Each counts the first access after an idle period ≥ the threshold. The draft has 1 h, 6 h, 1 d and 7 d; this spec adds 10 min and 30 min (D-25).
* **`deleted_file_node_count_`**, incremented at FM.cpp:2442.
* **Corrected counts** in `get_memory_object_counts()`.
* **`get_file_registry_statistics()`.** The draft samples up to 4096 random slots inside the request (`MAX_SAMPLED_FILE_NODES`), and it **writes** `last_access_` when the value is 0 or in the future. Both are replaced (S0-12, S0-13). glibc chunk sizes are assumed, so the parts are estimates.
* **A 60 s timer** through a new `timeout_expired()`. FileManager had no timer before.

### 4.3 Final TDLib specification (in 0003)

**Accessors.** These replace the draft's `find_file_node`, which returns `FileNode*` and would dereference null or a tag on cold slots (N10, N11, FI-18, EU-6). Declare them in the private part of FileManager:
```cpp
FileNodeId get_file_node_id(FileId file_id) const;            // 0 if the id is out of range or forgotten; no access
bool has_file_node(FileId file_id) const;                      // node exists (hot or cold); no stamp, no restore
bool is_file_node_from_server_no_access(FileId file_id) const; // CHECKs that the node exists; no stamp, no restore
FileNode *get_file_node_raw(FileId file_id, FileNodeId *file_node_id = nullptr);  // the only access path; stamps
```
* **`FileNodePtr::operator bool`** (FM.cpp:575-577) returns `file_manager_ != nullptr && file_manager_->has_file_node(file_id_)`.
* **register_remote, hit path** (FM.cpp:1776-1781):
  ```cpp
  if (other_id.is_valid() && is_file_node_from_server_no_access(other_id)) { return other_id; }
  ```
  Keep a CHECK on a missing node; today's `get_file_node(...)->` CHECKs through `FileNodePtr::get`.
  In Stage 0, `is_file_node_from_server_no_access` reads `node->remote_.full_source == FileLocationSource::FromServer`. In Stage 3 it reads the slot bit.
* **`get_file_node_raw`** (FM.cpp:2682-2694) keeps its signature and resolves via `get_file_node_id`. If the node is non-null and `node->last_access_ != access_epoch_`, it calls `on_file_node_access(node)`. Stage 3 inserts the restore before the stamp.
* **The sampler** (and later the sweep) reads `file_nodes_[i]` directly through a const path. It never goes through FileNodePtr, FileView or `get_file_node_raw`, and it **never writes to a node** (stamping discipline, crit_tdlib §5; I5). A node with `last_access_ == 0` or `last_access_ > access_epoch_` is counted as idle 0 and left unchanged (S0-12).

**Timer.** `init_actor()` (FM.cpp:1322-1332) must not call `timeout_expired()` synchronously (N9). End `init_actor` with:
```cpp
update_access_epoch();
set_timeout_at(access_epoch_start_time_ + ACCESS_EPOCH_DURATION * access_epoch_);
```
(Stage 3 may arm an earlier first timeout in stress mode, §7.7.)
* `timeout_expired()` updates the epoch, runs the epoch-tick work and re-arms.
* `set_timeout_at` works in `init_actor`, because FileManager is already registered on the scheduler (Td.cpp:1138-1141; Actor.h:63-65).
* The timer runs in Td's Global context (ActorInfo.h:40-41), so its CPU time and memory are charged to the bot.

**Registry sampling in the epoch tick (D-18, S0-13).**
* At every epoch tick, `sample_registry()` reads `SAMPLES_PER_TICK = 256` uniformly random slots (all slots if there are fewer than 256). It prefetches the slot 8 positions ahead and the node 4 positions ahead (`__builtin_prefetch`, guarded for GCC/Clang).
* It writes the tick's sums (sampled node count, idle counts per threshold, byte sums per part, census counts) into `sample_ring_[tick % 16]`.
* `get_file_registry_statistics()` only sums the 16 ring entries (O(16 × fields)) and reads exact values directly. A window holds 4096 samples, as many as the draft's per-poll sample, so the standard error of an idle share stays ≤0.8 points. The values describe the last 16 minutes.
* The first poll of an instance (at login, Client.cpp:9830) may report `sampled_nodes = 0`.
* Cost: ≤0.15 ms per tick per instance (est.: 256/4096 of the measured 1.10-1.42 ms, plus census lookups). That is ≤0.0025% of a thread per instance. The sampling is outside the Stage-3 spill budget; its bound is enforced by the §4.8 gate.

**Counts** (`get_memory_object_counts()`, public, after `init_actor` at FM.h:483). It returns `vector<std::pair<const char *, int64>>`:

| Type | Value |
|---|---|
| `file_id` | `file_id_info_.size() - 1 - empty_file_ids_.size()` (FI-8: the draft forgot the recycled ids) |
| `file_node` | `file_nodes_.size() - 1 - deleted_file_node_count_` (live nodes; exact because every `next_file_node_id()` at FM.cpp:1663, 1707, 1794, 1849, 1937 is followed by an assignment, and FM.cpp:2442 is the only place that empties a slot) |
| `file_node_slot` | `file_nodes_.size() - 1` |
| `remote_file_location` | `remote_location_info_.size() + remote_location_to_file_id_.size()` |
| `local_file_location` | `local_location_to_file_id_.size()` |
| `generate_file_location` | `generate_location_to_file_id_.size()` |
| `file_node_cold` (Stage 3) | number of cold slots |

**Statistics.** `get_file_registry_statistics()` is public and returns a plain struct, not a td_api type (FI-4):
```cpp
struct FileRegistryStatistics {
  vector<std::pair<string, int64>> gauges;    // replaced at every poll
  vector<std::pair<string, int64>> counters;  // monotonic within the instance; the server accumulates deltas
};
```
**Name contract.**
* A name is `<name>` or `<name>:<label value>`.
* The server ignores names it does not know, so later stages add names without touching the TL schema.
* **TDLib always emits the full fixed set of gauge names of its stage, zeros included** (S0-15), so no series disappears between polls.

Stage 0 gauges:
* `sampled_nodes`.
* `idle_nodes:<seconds>` for 600, 1800, 3600, 21600, 86400 and 604800: the estimated count, computed in TDLib as `node_count * sampled_idle / sampled` and rounded.
* `bytes:<part>` for the parts `nodes`, `file_references`, `node_slots`, `file_ids`, `location_indexes`. Use the draft's formulas, with the Stage-1a change of `file_ids` (§5.1) and the Stage-2 change of `location_indexes` (§6.5).
* `census:<class>`: estimated number of nodes with the property, from the same sample (D-15). Classes:
  * remote shape, one class per node, matching the kind classifier of §7.5.3: `remote_none` (kind 0), `remote_common` (1), `remote_thumbnail` (2), `remote_dialog_photo` (3/4), `remote_photo_other` (5: DialogPhotoSmallLegacy, DialogPhotoBigLegacy, StickerSetThumbnailLegacy, StickerSetThumbnailVersion), `remote_full_legacy` (7), `remote_web` (7), `remote_other` (7: unusual combinations), `remote_external_dc` (ineligible), `remote_unsupported_source` (Legacy or StickerSetThumbnail; ineligible, expected 0);
  * `local_full`, `local_partial`, `remote_partial`, `generate`, `file_ids_gt1`, `need_load_from_pmc`, `nondefault_state` (any extension field of §7.5 non-default), `busy` (fails conditions 1-6 of §7.6, ignoring idleness);
  * `file_reference_le15`, `file_reference_16_31`, `file_reference_ge32`.
* `census_bytes:<field>` for `remote_name`, `local_path`, `url`, `file_reference`: the estimated total string length.
* The kind classifier is a pure function of the location that calls no function able to CHECK-fail (§7.5.3). Stage 0 adds it, and Stage 3 reuses it.

Stage 0 counters:
* `idle_node_accesses:<seconds>` for the same six thresholds.

**Optional (recommended, non-blocking).** Gauge `idle_access_burst_max:21600`: the largest number of first-after-6h accesses within one burst (accesses less than 100 µs apart) since the last poll, reset at each poll. It is a per-poll maximum, so it is a gauge, not a counter (RV-22). It previews the per-event restore burst of Stage 3. The cost is one `Time::now()` per idle access, and idle accesses are rare.

### 4.4 TL schema (in 0001)
The two types go after `memoryObjectCounts` (td_api.tl:9807):
```
//@description A named value of statistics of the registry of files @name Name of the value @value The value
fileRegistryValue name:string value:int53 = FileRegistryValue;

//@description Statistics of the registry of files of the instance @gauges Current values @counters Values, which only grow during the life of the instance
fileRegistryStatistics gauges:vector<fileRegistryValue> counters:vector<fileRegistryValue> = FileRegistryStatistics;
```
The function goes after `---functions---` (td_api.tl:11290), right after `getMemoryObjectCounts` (td_api.tl:15793). Placed among the types, it would become a constructor, and the server's `make_object<td_api::getFileRegistryStatistics>` would not compile:
```
//@description Returns statistics of the registry of files of the instance
getFileRegistryStatistics = FileRegistryStatistics;
```
`getMemoryObjectCounts` and its types already exist in 0001 and stay unchanged.

### 4.5 Requests.cpp (0001)
* `on_request(getMemoryObjectCounts)` (Requests.cpp:2998-3010) takes the file counts from `td_->file_manager_->get_memory_object_counts()`. The other counts are as today. This is exactly `p0001-new-parts.diff`.
* `on_request(getFileRegistryStatistics)` converts the plain struct into the TL object.
* Remove the `friend class Requests` hunk of `FM.h` from 0001 (FM.h:397-399). Start from evidence `patchsplit/0001-new.patch`, which already has the 18 files without FM.h.
* Document in td-patches/README.md that 0001 does not compile without 0003.

### 4.6 Server side (telegram-bot-api/)
Start from `server.diff` and adapt it to the generic lists.
* **`Client::update_tdlib_statistics`** (Client.cpp:8825-8839) also sends `getFileRegistryStatistics`, guarded by `is_file_registry_statistics_request_active_`.
* **Callback.**
  * Gauges replace the bot's previous values: `BotMetrics::set_file_registry_gauges`. After the first poll of an instance, the server exports 0 for every known gauge name that TDLib did not send (defence in depth for S0-15).
  * For counters, the Client keeps `last_file_registry_counters_` (map name → value; a Client member, so it starts empty for each instance). It adds only positive deltas to `BotMetrics::add_file_registry_counter(name, delta)`. BotMetrics outlives instances.
* **Final poll (FI-10).** Send `getFileRegistryStatistics` right before `td_api::close` in `Client::check_restart` (Client.cpp:8768-8773) and in `Client::close` (Client.cpp:8634-8645). TDLib answers it synchronously, before it handles the close. With D-18 this poll is O(1) in TDLib.
* **Families** (BotMetrics.cpp declarations near :242, writing near :323-327):

  | Family | Type | From | Notes |
  |---|---|---|---|
  | `tgbotapi_bot_idle_file_nodes{idle_ge}` | gauge | `idle_nodes:*` | label "10m", "30m", "1h", "6h", "1d", "7d" (extend the draft's `get_duration_label` to minutes) |
  | `tgbotapi_bot_idle_file_node_accesses_total{idle_ge}` | counter | `idle_node_accesses:*` | **export 0 for all six thresholds from the first poll** (FI-22) |
  | `tgbotapi_bot_file_registry_bytes{part}` | gauge | `bytes:*` | estimates |
  | `tgbotapi_bot_file_node_census{class}` | gauge | `census:*`, `census_bytes:*` (`class="bytes_remote_name"` etc.) | about 27 series per bot; if cardinality is a concern, the owner may aggregate over bots instead |
  | `tgbotapi_bot_tdlib_objects{type}` | gauge | counts | new types `file_node_slot`, `generate_file_location`, later `file_node_cold` |

* **METRICS.md** gets rows for every family; otherwise `test/test_docs.py` fails, as measured for the draft (FI-7). Document:
  * the new meanings of `file_node`, `file_id` and `remote_file_location` (D-11);
  * that the sampled values are estimates over the last 16 minutes;
  * that TDLib counters are accumulated across graceful restarts (METRICS.md:29-36).

### 4.7 Fixes to the draft (all required before merge)

| # | Problem | Fix |
|---|---|---|
| S0-1 (FI-7) | `test_docs.py` fails on 3 undocumented metrics, so `run_all.sh` fails | METRICS.md rows |
| S0-2 (FI-8) | `file_id` counts recycled ids | Subtract `empty_file_ids_.size()` |
| S0-3 (FI-4) | FM.h returns `td_api::fileRegistryStatistics`, so 0003 depends on 0001's schema | Plain struct (§4.3) |
| S0-4 (FI-21) | Fixed-field TL type | Generic TL (§4.4), function after `---functions---` |
| S0-5 (FI-10) | Up to 60 s of counts lost at every restart | Final poll before close |
| S0-6 (FI-22) | Access counter series absent until the first non-zero delta | Export zeros |
| S0-7 (FI-9) | `file_node`, `file_id` and `remote_file_location` change meaning silently | Document all three; keep `file_node_slot` |
| S0-8 | No test asserts the new metrics | restart_test `resources`: new types exist; `file_node ≤ file_node_slot`; counters do not decrease across a graceful restart |
| S0-9 | Estimates assume glibc chunk sizes | Say "estimate" in METRICS.md |
| S0-10 (N9, N10, N11, FI-18, EU-6) | Synchronous `timeout_expired()` from `init_actor`; `find_file_node` returns a pointer | Arm the timer only (§4.3); accessor API of §4.3 |
| S0-11 (EU-5) | No census, no file_reference length data | Census gauges (§4.3) |
| S0-12 (RV-19) | The sampler writes `last_access_` when it is 0 or in the future (contradicts I5) | Count such nodes as idle 0; never write |
| S0-13 (RV-31) | 4096 samples inside the request block scheduler 0 for 1.1-3.6 ms per poll, once a minute per bot plus every final poll | Sampling in the epoch tick, 256 per tick, 16-tick ring (D-18); cost gate (§4.8) |
| S0-14 (RV-35) | Thresholds 1 h-7 d only; no data for T between 10 and 59 min | Add 10-min and 30-min thresholds (D-25) |
| S0-15 (RV-37) | Gauges absent when zero, so series disappear and `sum()/sum()` queries drop bots | Emit the full fixed gauge set; the server also exports 0 for known names |

### 4.8 Tests and gates for Stage 0
See §9. In short:
* `test/run_all.sh <build>` passes, including test_docs and restart_test with the S0-8 asserts.
* `latency_ab.py` with the old binary against the new one passes. The stamping costs about 9 ns per access (measured in a microbenchmark).
* **Sampler cost gate (new).** A driver built on the pattern of evidence `sampler_cost.cpp` registers 700k remote files in one offline instance. It measures `sample_registry()` through `FileManagerTestAccess` (≤0.25 ms p50 and ≤1 ms max per tick, with the cache evicted) and `getFileRegistryStatistics` (≤0.05 ms p50). latency_ab cannot see this cost, because its bots have 0 file nodes. Later the T1 driver absorbs this check.

### 4.9 Size
* Draft: +219 lines (p0003), +62 (0001 parts), +111 (server).
* Fixes, census, ring and thresholds: about +200 (est.).

---

## 5. Stage 1: inline FileIdInfo (1a); 1b skipped

### 5.1 Specification of Stage 1a
Evidence: the `FM.h` and `FM.cpp` hunks of `stages-1-2.diff`.
* **FM.h:830-834.** `struct FileIdInfo { FileNodeId node_id_{0}; bool pin_flag_{false}; };` (8 B). Add `static_assert(!STORE_FILE_INFO, "...")` after FM.h:651.
* **FM.h:898.** `StableChunkedVector<FileIdInfo> file_id_info_;`. **Keep the member name**: 0001 and Stage 0 read `.size()`.
* **`StableChunkedVector<T>`** (class in FM.h, D-03):
  * chunks of 64, 128, …, 32768 elements, then 32768 each;
  * every chunk is allocated at full size, so element addresses never change;
  * `operator[]` costs one branch plus a count_leading_zeroes64;
  * 24 B object; a move constructor that empties the source (needed by `destroy_on_scheduler`);
  * `size()`, `push_back`, `get_memory_size()`.
  * Why pointer-stable: `WaitFreeVector` reallocates its last inner vector (WaitFreeVector.h:22-28). Today no `FileIdInfo*` is held across `next_file_id()` (all sites checked, index analysis §1.1), but pointer stability guards against future upstream code.
* **FM.cpp changes:**
  * `get_file_id_info` (1620-1623): `return &file_id_info_[file_id.get()];`
  * `next_file_id` (4764): `file_id_info_.push_back(FileIdInfo());`
  * `get_file_node_raw` / `get_file_node_id`: `file_id_info_[id].node_id_`.
  * Delete the four `auto file_info = STORE_FILE_INFO ? ... : nullptr;` lines (1662, 1706, 1792-1793, 1851) and the four `file_id_info->file_info_ = std::move(file_info);` lines (1670, 1715, 1802, 1859).
  * Wrap FM.cpp:141-550 (FileInfoLocal / FileInfoGenerate / FileInfoRemote, dead because STORE_FILE_INFO = false at FM.h:651) in `#if 0 … #endif` (D-12).
  * **Statistics (RV-29).** From this commit on, `bytes:file_ids` = `file_id_info_.get_memory_size() + empty_file_ids_.size() * 4`. The draft's `sizeof(unique_ptr<FileIdInfo>)` + allocation formula is wrong once FileIdInfo is inline.
* **Effect:**
  * -32.2 B per FileId (measured); -21.9 MiB at 716k ids;
  * random node_id lookup 17.4-25.7 → 4.1-6.0 ns, which removes one dependent cache miss from every node access;
  * sizeof(FileManager) 832 → 752 B; sizeof(FileNode) unchanged (evidence: `layout.txt`).
* No runtime switch. There is no behaviour change, and rollback is the previous binary.

### 5.2 Stage 1b: remote map key without file_reference_
Skipped. Implement it only if Stage 2 is postponed indefinitely:
* insert a copy with `delete_file_reference(get_file_reference())`, using `lower_bound` + `emplace_hint`;
* -48 B per key at 29-byte references.

### 5.3 Tests for Stage 1a
* Compile with the full warning flags.
* `file-index-test` (§6.6) covers FileIdInfo indirectly.
* The in-situ driver run (evidence: `idx_driver.cpp`, `s12_run.txt`).

### 5.4 Required before Stage 3?
No for correctness. Yes for the memory forecast: a cold file keeps 8 B instead of 40 B of FileIdInfo.

---

## 6. Stage 2: FileLocationIndex (FpIndex) instead of the three std::maps

### 6.1 Data structure
The full prototype text is evidence `clean/b/td/telegram/files/FileLocationIndex.h`. **Per D-03 it is moved into FM.h (class definition) and FM.cpp (non-inline members).**
* **`FileLocationHasher`.** Streaming SipHash-2-4-128: byte-wise, endian-independent, with `add_int`, `add_long` and `add_string` (length-prefixed). Truncated to 96 bits = `Key {uint32 a, b, c}`.
* **Seed.** `Seed {uint64 key0, key1}` per FileManager, from `Random::secure_uint64()` twice, set in the constructor (FM.cpp:1309-1320).
* **API.**
  * `FileId find(const Key &) const` returns an empty FileId if the key is absent.
  * `void insert(const Key &, FileId)` CHECKs that the key is absent, the id is valid and `get_remote() == 0`.
  * `void assign(const Key &, FileId)` CHECKs that the key is present, the id is valid and `get_remote() == 0` (RV-14).
  * `size()`, `empty()`, `get_memory_size()`. Move-only; the move leaves the source empty.
  * **No method returns a reference, and there is no `operator[]`** (resolves D3). Any new upstream `index[key]` site fails to compile.
* **Table.**
  * 256 shards, chosen by `c >> 24`; a shard is allocated on its first insert.
  * 16-byte slots `{a, b, c, int32 file_id}`; file_id 0 = empty slot; linear probing.
  * Growth: 4 → 8 → 16 slots, then ×1.25 when the load would exceed 0.8.
  * Position: `(uint64(a) * capacity) >> 32`. **Not** a 128-bit multiply: MSVC lacks it (IDX-7), and the prototype uses `unsigned __int128` at FileLocationIndex.h:254, which must be replaced.
  * Allocations go through `new[]`, so HeapSampler charges them to the bot.

### 6.2 Fingerprint content (must equal the comparators exactly)
Checked: FileLocation.h:528-540 (`operator<` / `operator==` compare variant, file_type_, dc_id_); DcId.h:75-80 (compares value and `is_external_`).

| Location | Hashed fields, in order |
|---|---|
| Remote, web (offset 0) | offset, file_type_, `dc_id_.get_value()`, is_external, url_ |
| Remote, photo (offset 1) | offset, file_type_, dc value, is_external, id_, `source_.get_unique(...)` |
| Remote, common (offset 2) | offset, file_type_, dc value, is_external, id_ |
| Local (FileLocation.h:714-720) | mtime_nsec_, file_type_, path_ |
| Generate (FileLocation.h:863-870) | file_type_, original_path_, conversion_ |

* **Web dc must be hashed.** Persistent ids set any dc on web locations (FileLocation.hpp:209-211), and `operator==` compares it. `get_dc_id()` CHECKs `!is_web()`, so the remote hash is a member: `FullRemoteFileLocation::hash_key(HasherT &)`, placed right after `operator==` (FileLocation.h:538-540).
* Local and generate get free `hash_location_key` overloads after FileLocation.h:722 and :870.
* Each carries the comment "must be changed together with operator< / operator==". The text is in `stages-1-2.diff`.
* **Never use `as_key()` or `as_unique()`.** They omit dc, and `as_key` omits the photo id for StickerSetThumbnailVersion (FileLocation.hpp:129-132, 276-300).
* **`get_unique()` cannot crash for registered locations.** It LOG(FATAL)s for StickerSetThumbnail and is UNREACHABLE for Legacy (PhotoSizeSource.cpp:86-122), but registered locations never have those types:
  * PhotoRemoteFileLocation::parse converts them for old versions (FileLocation.hpp:76-97);
  * PhotoSizeSource::parse rejects them for new versions (PhotoSizeSource.hpp:186-197).
* **Collisions.**
  * P ≈ n²/2^97: 6.3e-18 at 1M keys per instance; fleet-wide over 10 years about 2e-11 (est.).
  * A keyed PRF is required because users can choose URL and path keys: a forwarded URL reaches `register_url`, FM.cpp:3995-4005 (IDX-2).
  * Consequence of a collision: the wrong FileId is returned, i.e. the wrong file is sent or two files are merged.

### 6.3 Call sites in FM.cpp
There is no erase and no iteration over the maps anywhere. Outside FM.cpp only `.size()` is used.

| Site (FM.cpp) | Today | Stage 2 |
|---|---|---|
| 1334-1337 destructor | moves maps to `destroy_on_scheduler` | unchanged (move-only types). Destroying an 806k-key std::map took 230-254 ms; FpIndex takes 0.04-0.06 ms |
| 1581-1585 `on_recheck_full_local_location` | `find` | `find(key)` |
| 1655-1659 `register_empty` | `auto &id = local[loc]` | `find`; if absent, `next_file_id()` then `insert` |
| 1677-1681 `on_file_unlink` | `find` | `find` |
| 1700-1745 `register_local` | reference kept across `merge()` (1720) and `try_forget_file_id` (1727); written at 1731 | local FileId; `insert` right after `next_file_id()`; **`assign(key, main_file_id)` at 1731**, for new and existing entries, as the old reference write did |
| 1776-1788 `register_remote` | `auto &other_id = remote[loc]` | key computed before `std::move(location)`; `find`; FromServer check (§4.3); `insert` if absent, else `merge_file_id = other_id` |
| 1844-1846 `do_register_generate` | `auto &file_id = generate[*gen]` | key computed before `std::move(generate)`; `find` / `insert` |
| 1950-2018 `register_file` lambda and write-back | `FileId*` into the map, kept across `merge()` / `try_flush_node` | lambda returns bool and records the key; write-back `assign(key, main_file_id)` before `try_forget_file_id` (2019). Reachable only with a FileDb (users), because `load_from_pmc` returns early without one (FM.cpp:2709-2711) |
| 5433-5437 `tear_down` log | `.size()` | unchanged |

Members (FM.h:893-896): the three maps become `FileLocationIndex` **with the same names**, plus `FileLocationIndex::Seed location_index_seed_;`.

### 6.4 Exactness
* Every `[]` site assigns a valid FileId before anything else reads the entry, so "value 0 = empty" is sound and the sizes match. In-situ: remote 60000/60000, local 2000/2000, generate 14000/14000.
* After each call returns, no index value refers to a recycled FileId. In register_local the forget (1727) happens before the rewrite of the entry (1731), but no `next_file_id()` runs in between, so the forgotten id cannot be recycled in that window. register_file rewrites (2010-2018) before it forgets (2019). FpIndex keeps both orders.
* `merge()` never touches the indexes. Entries keep "key → FileId" even when the node of that FileId now holds another location; FpIndex reproduces this.

### 6.5 Stage-0 statistics after Stage 2 (IDX-3)
* `bytes:location_indexes` = the sum of the three `get_memory_size()` values, plus the existing terms for `remote_location_info_` and `file_hash_to_file_id_`.
* Drop the scaled key-size terms for the three indexes.
* (`bytes:file_ids` changes earlier, at Stage 1a, §5.1.)

### 6.6 Tests and canary
1. **New target `file-index-test`** (EXCLUDE_FROM_ALL, links tdcore; added to `test/run_all.sh`, §9). It ports evidence `fp_diff_prod.cpp`:
   * an all-pairs check that "map-equivalent ⟺ equal key" over pools covering every remote variant, every PhotoSizeSource kind, external dc, web dc ≠ 0 (built by parse), FullLegacy (built by parse) and random ignored fields;
   * random find / insert / assign sequences checked against std::map;
   * the 5 mutation cases (dropping is_external gives 1,754 mismatching pairs, dropping web dc 6,014, etc.; evidence `fp_mutations.txt`);
   * the SipHash known-answer vector.
   * Measured result of the prototype: 0 mismatches over 13.5M remote pairs, 6.8M local/generate pairs and 7.8M random operations.
2. **In-situ driver** (evidence `idx_driver.cpp`): output identical to baseline.
3. **Optional `TD_FILE_INDEX_CHECK` build** (prototype `make_idx.py`):
   * keeps the std::maps beside the index; the std::map answer wins on a mismatch; a mismatch counter;
   * run on one canary shard for ≥7 days;
   * it covers paths the offline driver cannot reach: the FromServer early return, the register_local merge after downloads, `on_file_unlink`, recheck.
4. **Rollback:** the previous binary. The state is in memory and per instance.

**Stall bound.** One insert can rehash one shard:
* 806k keys: p99.99 54-58 µs, worst 78-213 µs.
* 8M keys: 0.27-0.33 ms p99.99, worst 0.8-2.9 ms (evidence `grow_bench*.txt`).
* Watch per-instance key counts (Stage 0). Above ~4M keys, raise the shard bits or make rehash incremental.

### 6.7 Required before Stage 3?
No for correctness: Stage 3 references no index, and the indexes hold FileIds, never nodes. Yes for the forecast: a cold file costs ≈324 B without Stage 2 (est.) against ≈78-90 B with it.

---

## 7. Stage 3: the cold RAM tier

### 7.1 Scope, gate and switches
* **Active only if all of these hold:**
  * `!file_db_`;
  * `!context_->keep_exact_remote_location()`, re-checked at every pass start because `is_bot` can change at first login (AuthManager.h:31-33);
  * option `xfile_spill_delay` > 0 (after the clamp of §8.2);
  * live nodes (hot + cold) ≥ `xfile_spill_min_nodes` (default 1000), except in stress mode.
* **Stress mode** (`xfile_spill_stress` = true, tests only; ignored unless the delay is > 0):
  * ignores age and `min_nodes`;
  * starts its first pass about 1 s after `init_actor`, and a new pass as soon as one ends (§7.7);
  * uses the 50% budget (D-13).
* **Options** are read in `init_actor` and at every epoch tick into members, never per access or per slice (a `get_option` call allocates a std::string under a lock, OptionManager.cpp:418-420). They are never read in `~FileManager`: OptionManager is destroyed later (Td.cpp:586-587), but FileManager must not depend on that.
* **Verify-on-spill is always on.**

### 7.2 Data structures

**Slot** (FM.h, after `class FileNode`). It replaces `unique_ptr<FileNode>` in `WaitFreeVector<unique_ptr<FileNode>> file_nodes_` (FM.h:900):
```cpp
class FileNodeSlot {
 public:
  FileNodeSlot() = default;
  FileNodeSlot(std::nullptr_t) {}
  FileNodeSlot(const FileNodeSlot &) = delete;
  FileNodeSlot &operator=(const FileNodeSlot &) = delete;
  FileNodeSlot(FileNodeSlot &&other) noexcept : v_(other.v_) { other.v_ = 0; }  // WaitFreeVector growth (N8)
  FileNodeSlot &operator=(FileNodeSlot &&) = delete;
  ~FileNodeSlot() { if (is_hot()) { delete reinterpret_cast<FileNode *>(v_); } }  // never deletes a cold tag (D4)

  FileNodeSlot &operator=(unique_ptr<FileNode> &&node);  // CHECK(v_ == 0); creation sites only; CHECK alignment
  FileNodeSlot &operator=(std::nullptr_t);              // merge site: CHECK(!is_cold()); deletes the hot node
  FileNode *operator->() const;                          // CHECK(is_hot()); creation sites only
  bool empty() const { return v_ == 0; }
  bool is_cold() const { return (v_ & 1) != 0; }
  bool is_hot() const { return v_ != 0 && (v_ & 1) == 0; }
  FileNode *hot() const { return is_hot() ? reinterpret_cast<FileNode *>(v_) : nullptr; }
  bool cold_from_server() const;     // CHECK(is_cold()); bit 1
  ColdLocator cold_locator() const;  // CHECK(is_cold()); {block, index}
  FileNode *release_hot();           // CHECK(is_hot()); v_ = 0
  void set_cold(ColdLocator loc, bool from_server);  // spill commit: CHECK(v_ == 0)
  void repoint_cold(ColdLocator loc);  // compaction only: CHECK(is_cold()); keeps bits 0-1 (RV-3)
  void set_hot(FileNode *node);      // restore: CHECK(is_cold()); CHECK((uintptr_t(node) & 3) == 0)
 private:
  uintptr_t v_ = 0;
};
```
* `set_cold` and `repoint_cold` CHECK `loc.index <= 4095` and `loc.block < (uint64(1) << 50)`.
* `static_assert(sizeof(uintptr_t) == 8, "")` and `static_assert(alignof(FileNode) >= 4, "")`.
* There is no implicit `get()`, so every reader must choose the hot path, the cold path or the restore path.

**Cold store.** A FileManager member `unique_ptr<FileNodeColdStore> cold_store_;`, forward-declared in FM.h and defined in FM.cpp (td::unique_ptr needs a complete type at destruction, unique_ptr.h:49, which `~FileManager` in FM.cpp provides). It is created on the first spill.
```cpp
struct ColdBlock {               // about 32 B per 4 KiB block (≈0.8%)
  char *data = nullptr;          // malloc(BLOCK_BYTES); nullptr = free block id; owned by the store
  uint16 count = 0;              // records, including dead ones
  uint16 live = 0;               // slots that point into this block
  uint32 dead_bytes = 0;
  uint32 last_access_bound = 0;  // max last_access_ of the records written into the block
  uint32 prev = NONE, next = NONE;  // intrusive doubly linked list (D-16)
  uint8 list = LIST_NONE;           // LIST_NONE, LIST_EMPTY (live == 0) or LIST_SPARSE (2 * live < count)
  bool uncompactable = false;       // a compaction of this block failed (D-21)
};

class FileNodeColdStore {
 public:
  FileNodeColdStore() = default;
  FileNodeColdStore(const FileNodeColdStore &) = delete;
  FileNodeColdStore &operator=(const FileNodeColdStore &) = delete;
  ~FileNodeColdStore() {         // RV-6: frees every block, live or not
    for (auto &b : blocks_) {
      std::free(b.data);
    }
  }
  vector<ColdBlock> blocks_;       // grows only in slices (open_new_block)
  vector<uint32> free_block_ids_;  // pushed and popped only in slices
  uint32 open_block_ = NONE;       // the block being appended to; never listed, compacted or freed while open
  uint32 empty_head_ = NONE, sparse_head_ = NONE;  // the two intrusive lists
  EncoderContext open_ctx_;        // chain context of the last record in the open block
  // totals: cold_nodes_, record_bytes_, dead_bytes_, block_count_
  // counters: spills_, restores_, restore_time_ (double seconds), max_burst_time_ (per poll), spill_work_time_ (double seconds),
  //           verify_failures_, events_[verify, too_big, no_memory], compaction_failures_, compacted_records_
  // per-pass gauges: ineligible_pass_[reason] (published at pass end)
  // exact cold census: cold_census_[class], cold_census_bytes_[field] (§7.12)
  FlatHashSet<FileNodeId> spill_rejected_;  // verify rejects and too_big; expected tiny; bounded by the node count
};
```
**Ownership rules.**
* Block memory is freed only by `free_block(id)` (in a slice) or by `~FileNodeColdStore`. `~FileManager` moves `cold_store_` into the same `destroy_on_scheduler` call as `file_nodes_` (FM.cpp:1334-1337), so all blocks are freed on the GC scheduler. HeapSampler charges a free to the allocation owner on any thread (HeapSampler.cpp:700-722).
* `ColdBlock` is a plain struct, so `vector` growth copies raw pointers. That is safe because only the store frees them, and the store is neither copyable nor movable (it is held by `unique_ptr`).

**Index-only addressing (RV-5, I11).**
* Code addresses blocks by `uint32` id. No `ColdBlock &` or `ColdBlock *` survives a call to `open_new_block()`, `close_open_block()` or `free_block()`, because `open_new_block()` may `push_back` into `blocks_`. Re-fetch `blocks_[id]` after any such call.
* Debug and stress builds keep a `blocks_generation_` counter, incremented on every push_back, and helper accessors assert it unchanged.
* The restore path never opens a block, so it may hold a reference for its whole duration.

**Block list operations** (all O(1), no allocation except in slices):
* `on_record_dead(id, len)` (restore and compaction): `live--`, `dead_bytes += len`. If `id != open_block_`: if `live == 0`, move the block to LIST_EMPTY; else if `2 * live < count && !uncompactable && list == LIST_NONE`, push it to LIST_SPARSE.
* `close_open_block()`: classify the closed block in the same way; `open_block_ = NONE`.
* `open_new_block()` (slices only): pop a free id or `push_back` a new entry; `reset_block(id)` (count, live, dead_bytes, last_access_bound, flags to 0; CHECK `list == LIST_NONE`); `data = malloc(BLOCK_BYTES)`. NULL → return false (the id goes back to `free_block_ids_`).
* `free_block(id)` (slices only): CHECK `live == 0 && id != open_block_`; unlink from its list; `free(data)`; `data = nullptr`; push id to `free_block_ids_`.

**Thread budget** (FM.cpp, anonymous namespace). `TD_THREAD_LOCAL` is `__thread` on GCC and Clang (tdutils/td/utils/port/thread_local.h:19-24), so only trivial types can be used:
```cpp
constexpr double SPILL_WINDOW = 0.025;          // seconds (est., tuned by T2)
constexpr double SPILL_BUDGET = 0.00025;        // seconds of work per window and thread (1%)
constexpr double SPILL_BUDGET_STRESS = 0.0125;  // stress mode only (50%)
constexpr double SPILL_MIN_SLICE = 0.00005;
TD_THREAD_LOCAL double spill_window_start;
TD_THREAD_LOCAL double spill_window_used;
TD_THREAD_LOCAL int32 spill_active_count;       // FileManagers of this thread with pending spill work
```
* The per-instance flag `spill_registered_` changes `spill_active_count` by ±1 (`update_spill_registration()`).
* It is cleared in `hangup()` (before `stop()` at FM.cpp:5430) and in `tear_down()`. Both are idempotent and run on the owning thread.
* **`~FileManager`** (RV-11): if the flag is still set, it logs `LOG(ERROR)` and, if `Scheduler::instance() == owner_scheduler_`, unregisters. A missed unregister only shrinks the other instances' slices; an abort at shutdown would be worse. Debug builds and T1 additionally `DCHECK` that the flag is clear (N12).

### 7.3 Slot encoding (cold)
`v = 1 | (from_server << 1) | (record_index << 2) | (block_id << 14)`
* `record_index` ≤ 4095 (12 bits). A block holds far fewer records: 4064 usable bytes with 2-byte offsets.
* `block_id` uses 50 bits.
* `from_server` = `node->remote_.full_source == FileLocationSource::FromServer`, i.e. exactly the predicate of the register_remote hit path (FM.cpp:1777). It is exact while cold, because a cold node is frozen: every mutation goes through `get_file_node_raw` and restores the node first.
* An empty slot is 0. A hot slot is an 8-aligned `FileNode*` (bit 0 = 0). HeapSampler returns 16-aligned blocks, so the tag bits are free.

### 7.4 Block format (slotted page)
* **Size.** `BLOCK_BYTES = 4080`: one glibc 4 KiB chunk (est.). Plain `malloc`, never an over-aligned allocation: HeapSampler never samples allocations aligned above 4 KiB (telegram-bot-api/HeapSampler.cpp:1015; FI-12).
* **Header, 16 B:**
  * `u8 format` (= 1);
  * `u8 flags`;
  * `u16 count`;
  * `u16 data_end` (absolute byte offset; 16 for an empty block);
  * `u16 reserved`;
  * `u32 base_node_id`: the node id of record 0, **written at every append of record index 0**, including after record 0 was dropped (RV-1);
  * `u32 last_access_bound` (copied from the block table when the block closes; informational).
* **Records** grow upward from byte 16.
* **`u16 offsets[count + 1]`** grows downward from the end: `offsets[k]` is the start of record k and `offsets[count]` = `data_end`. The open block is therefore readable at any time, and record k has length `offsets[k+1] - offsets[k]`.
* **Chains.** Record k is a chain anchor iff `k % 16 == 0`. An anchor never refers to the previous record, so decoding record k needs at most records `k & ~15` … k.
* **Free space** = `BLOCK_BYTES - data_end - 2 * (count + 2)`, with `data_end` absolute (RV-26). It must be ≥ the encoded length before appending. An empty block always fits a record ≤ `MAX_RECORD_BYTES`.
* **No CRC in RAM.** The decode is bounds-checked and checks the node id and the consumed length. A crc32c may be added in debug builds.

### 7.5 Record format C2+

#### 7.5.1 Primitives
* `varint`: unsigned LEB128.
* `zz`: zigzag varint of an int64.
* `raw64`: 8 bytes little-endian.
* `str`: varint length followed by bytes.
* `dialog` (defined here; RV-21). Write `varint v`; the tag is `v & 3`, and the encoder picks the first tag that applies:
  * tag 0: `id = v >> 2`, for `0 < id < 2^62`;
  * tag 1: `id = -1000000000000 - (v >> 2)`, for `-2000000000000 < id < -1000000000000`;
  * tag 2: `v >> 2` is the zigzag of id, for `|id| < 2^61`;
  * tag 3: `v == 3`, followed by `raw64` of id, for any other value.

  Every int64 is representable. compact.h's `put_dialog` (compact.h:63-75) lacks tag 3 and loses the top bits for |id| ≥ 2^61-2^62, so it must not be copied as is.
* All reads are bounds-checked against the record end. A varint is at most 10 bytes. Any violation is a decode error, never a CHECK.

#### 7.5.2 Grammar
```
record      := node_delta h1 h2 [ext] [typedc [dc_escape]] remote [local] [generate] [owner]
               size [expected] [remote_name] [url] main_delta [file_ids] [flags] [dlstate] [frtime] [state]
node_delta  := zz   anchor: node_id - base_node_id (0 for record 0); otherwise node_id - prev.node_id (may be negative)
h1          := u8   bits 0-2 K (remote kind; 6 is reserved), 3 LOCAL, 4 GEN, 5 SAME_REMOTE, 6 OWNER, 7 SAME_OWNER
h2          := u8   bits 0-1 EXPECTED (0: expected_size_ = 0; 1: == size_; 2: explicit; 3 reserved), 2 RNAME,
                    bits 3-4 URL (0 empty; 1 == generate_->original_path_; 2 literal; 3 reserved), 5 INVALID_FREF,
                    6 NEED_LOAD_FROM_PMC, 7 EXT
ext         := u8   (if h2.EXT) bit 0 IDS, 1 FLAGS, 2 DLSTATE, 3 FRTIME, 4 STATE; bits 5-7 reserved (0)
typedc      := u8   (if K in 1..5) bits 0-4 remote file_type_, bits 5-7 dc code (0..6 = dc value; 7 = escape)
dc_escape   := zz   (dc code 7) DcId::get_value()
remote(K):
  K=0 none:            nothing
  K=1 common:          [fref id:raw64 access_hash:raw64]  (omitted if SAME_REMOTE)
  K=2 thumbnail:       [fref id access_hash]  thumbnail_type:u8
  K=3/4 dialog photo:  [fref id access_hash:zz dialog_id:dialog dialog_access_hash:raw64]   (3 small, 4 big)
  K=5 photo-other:     [fref id access_hash]  source:str  (td::serialize(PhotoSizeSource))
  K=7 TL:              tl:str  (td::serialize(FullRemoteFileLocation)); SAME_REMOTE forbidden; no typedc
fref        := str  file_reference bytes; empty if INVALID_FREF
local       := local_type:u8 prefix_id:u8 rest:str mtime_nsec:raw64     (local_ is Full)
generate    := gen_type:u8 original_path:str conv_mode:u8 [conversion:str]   (conv_mode 1 = "#url#", 0 = literal)
owner       := dialog                     (OWNER and not SAME_OWNER)
size        := zz size_
expected    := zz expected_size_          (EXPECTED = 2)
remote_name := str                        (RNAME)
url         := str                        (URL = 2)
main_delta  := zz   anchor: main_file_id_.get() - node_id; otherwise main - prev.main
file_ids    := count:varint main_index:varint (count - 1) x zz(id - main)   (IDS: file_ids_ != {main})
flags       := varint  bit 0 is_download_offset_dirty_, 1 is_download_limit_dirty_, 2 get_by_hash_,
                       3 !can_search_locally_, 4 need_reload_photo_, 5 pmc_changed_flag_, 6 info_changed_flag_,
                       7 upload_prefer_small_, 8 ignore_download_limit_; higher bits reserved (0)
dlstate     := zz download_offset_  zz private_download_limit_  zz local_ready_prefix_size_
frtime      := raw64  bits of last_successful_force_reupload_time_
state       := full_source:u8 is_full_alive:u8 main_file_id_priority_:u8
```

**SAME_REMOTE** (RV-26).
* Allowed only in a non-anchor record whose K and whose previous record's K are both in 1..5, and where (K ∈ {3, 4}) ⇔ (previous K ∈ {3, 4}).
* It copies {dc, id, access_hash, fref bytes, dialog_id and dialog_access_hash for K = 3/4} from the previous record.
* The record still carries `typedc` for its own file_type_. Its dc code must be 0 and is ignored; the dc comes from the previous record.
* The record's own INVALID_FREF bit must equal the previous record's; otherwise it is a decode error.
* The K-specific trailer (thumbnail_type for K = 2, source for K = 5) is still written.
* This covers photo sizes and document thumbnails, which share an identity.

**SAME_OWNER.** Allowed only in non-anchor records whose previous record has an owner; it copies the previous owner.

**Prefix table.**
* Built once per FileManager, on the first spill, and never changed afterwards.
* Content: the distinct strings `get_files_dir(t)`, `get_files_temp_dir(t)` and `get_files_base_dir(t)` for all `t < FileType::Size` (FileLoaderUtils.cpp:247-257), sorted by length, longest first.
* `prefix_id` 0 means a literal path; otherwise it is the index + 1 of the longest matching prefix.
* Decoding is exact by construction.

**Encoder context.** For the previous record: node_id, main id, K, dc, id, access_hash, fref, INVALID_FREF, dialog id and hash, owner. The encoder receives the target record index. At an anchor index (`index % 16 == 0`) it starts from the empty anchor context; otherwise it starts from `open_ctx_`. The updated context is committed to `open_ctx_` only when the record is verified and committed (§7.8).

#### 7.5.3 Choosing the remote kind (the encoder never calls a function that can CHECK-fail)

Let `L = node->remote_.full.value()`. Eligibility (§7.6, conditions 7-8) runs first. A live location always has a valid file type, because constructors and parse range-check it (FileLocation.hpp:205-207), so `is_web()`, `is_common()` and `is_photo()` are safe.

| Condition | Kind |
|---|---|
| no full remote location | 0 |
| `L.is_web()` | 7 (FileManager cannot read the web dc_id_; SYN-2) |
| `L.get_dc_id().is_external()` (non-web) | ineligible (`external_dc`, §7.6) |
| `L.is_common()` | 1 |
| `L.is_photo()`, source type Legacy or StickerSetThumbnail | ineligible (`unsupported_source`, D-20). store(Legacy) is UNREACHABLE (PhotoSizeSource.hpp:19-22), and a new-version parse rejects both (PhotoSizeSource.hpp:186-197). Live nodes cannot hold them today, because an old-version parse converts them (FileLocation.hpp:76-97) |
| photo, source **FullLegacy** | 7. `get_file_type` is UNREACHABLE for it (PhotoSizeSource.cpp:59-63), so the photo constructor must never see it (SYN-5). The kind-7 parse handles it without `get_file_type` (FileLocation.hpp:224-236) |
| photo, source Thumbnail, `source.thumbnail().file_type == L.file_type_`, file_type in the parse whitelist {Photo, PhotoStory, SelfDestructingPhoto, Thumbnail, EncryptedThumbnail} (FileLocation.hpp:238-243), thumbnail_type in 0..255 | 2 |
| photo, source DialogPhotoSmall / DialogPhotoBig, `L.file_type_ == ProfilePhoto` | 3 / 4 |
| photo, source DialogPhotoSmallLegacy, DialogPhotoBigLegacy, StickerSetThumbnailLegacy or StickerSetThumbnailVersion, and `source.get_file_type(...) == L.file_type_` | 5 |
| anything else (Temp classes, unexpected combinations) | 7; verify rejects it if it does not round-trip |

`get_file_type` is called only for source types where it is defined. For StickerSetThumbnail it returns Thumbnail (PhotoSizeSource.cpp:55-58), but that type never reaches it because it is ineligible.

**Fallback.** If verification of a compact kind fails, the encoder drops the record and retries once with kind 7. If kind 7 also fails, the node is rejected (§7.9).

#### 7.5.4 Field-by-field table for FileNode (FM.h:141-198 plus the Stage-0 `last_access_`)

Legend:
* **R**: stored.
* **Z**: must be zero, empty or false by eligibility; not stored; restored to the default.
* **B**: rebuilt at restore.
* **C2**: did the original compact.h round-trip it? (evidence `rt_out.txt`)

| # | Member | Default | Handling | Encoding | C2 |
|---|---|---|---|---|---|
| 1 | `local_` | Empty | R if Empty or Full; Partial → ineligible | LOCAL + `local` | ok |
| 2 | `upload_id_` | 0 | Z | — | — |
| 3 | `download_offset_` | 0 | R | `dlstate` | **lost** |
| 4 | `private_download_limit_` | 0 | R | `dlstate` | **lost** |
| 5 | `local_ready_prefix_size_` | 0 | R; it may stay non-zero after Partial → Full, because recalc returns early (FM.cpp:580-583) | `dlstate` | **lost** |
| 6 | `remote_.partial` | null | Z | — | — |
| 7 | `remote_.full` | none | R | K, typedc, `remote`, INVALID_FREF | partial: 5 kinds missing, "#" lost |
| 8 | `remote_.is_full_alive` | false | R; default true if full, false if not (false while full after a forced re-upload, FM.cpp:3512-3513) | `state` if non-default | ok |
| 9 | `remote_.full_source` | None | R; default FromServer if full, None if not; also slot bit 1 | `state` if non-default | ok |
| 10 | `download_id_` | 0 | Z | — | — |
| 11 | `generate_` | null | R | GEN + `generate` | ok |
| 12 | `generate_id_` | 0 | Z | — | — |
| 13 | `size_` | 0 | R | `size` | ok |
| 14 | `expected_size_` | 0 | R | EXPECTED mode, `expected` | **lost if size ≠ 0** |
| 15 | `remote_name_` | "" | R | RNAME + `remote_name` | ok |
| 16 | `url_` | "" | R | URL mode, `url` | ok |
| 17 | `owner_dialog_id_` | invalid | R | OWNER / SAME_OWNER, `owner` | ok |
| 18 | `encryption_key_` | empty | Z (passport and secret files stay hot) | — | — |
| 19 | `pmc_id_` | 0 | Z (always 0 without a file DB) | — | — |
| 20 | `file_ids_` | {main} | R, **ordered** (`file_ids_[0]` FM.cpp:3839/3847; `.back()` FM.cpp:5150; append FM.cpp:2412) | IDS + `file_ids` | **order lost** |
| 21 | `main_file_id_` | — | R; the remote part must be 0 | `main_delta` | ok |
| 22 | `last_successful_force_reupload_time_` | -1e10 | R (raw bits if they differ from -1e10; set at FM.cpp:3478) | `frtime` | **lost** |
| 23 | `upload_pause_` | invalid | Z (D-10) | — | — |
| 24-28 | `upload_priority_`, `download_priority_`, `generate_priority_`, `generate_download_priority_`, `generate_upload_priority_` | 0 | Z (the **five** transfer priorities) | — | — |
| 29 | `main_file_id_priority_` | — | R; default (full ? 1 : 0) (FM.cpp:1799, register_file `has_remote`) | `state` if non-default | ok |
| 30-31 | `is_download_offset_dirty_`, `is_download_limit_dirty_` | false | R (cleared only in run_download, FM.cpp:3242/3245) | `flags` | **lost** |
| 32 | `get_by_hash_` | false | R | `flags` | lost |
| 33 | `can_search_locally_` | **true** | R, inverted (set false at FM.cpp:5163) | `flags` bit 3 | **lost** |
| 34 | `need_reload_photo_` | false | R | `flags` | lost |
| 35 | `is_download_started_` | false | Z | — | — |
| 36 | `generate_was_update_` | false | Z | — | — |
| 37 | `need_load_from_pmc_` | false | R; true after register_* (FM.cpp:1712, 1806, 1855) and register_file (FM.cpp:1999) until the first `get_sync_file_node` (FM.cpp:2709) | h2 bit 6 (always present, D-05) | **lost** |
| 38 | `pmc_changed_flag_` | false | R (cleared only if `need_pmc_flush()`, FM.cpp:2579-2586) | `flags` | **lost** |
| 39 | `info_changed_flag_` | false | R | `flags` | lost |
| 40-41 | `upload_was_update_file_reference_`, `download_was_update_file_reference_` | false | Z | — | — |
| 42 | `upload_prefer_small_` | false | R (FM.cpp:3516) | `flags` | lost |
| 43 | `ignore_download_limit_` | false | R | `flags` | lost |
| 44 | `last_access_` (Stage 0) | 0 | B: set to the block's `last_access_bound` at restore, then stamped by the access (a lower bound of the idle time for the counters) | — | n/a |
| — | capacities of vectors and strings | | B (memory only) | — | |

#### 7.5.5 Decode rules (D5)
0. **Validation before any TDLib call** (RV-8). Each failure returns a decode error, never a CHECK:
   * reserved values: K = 6, EXPECTED = 3, URL = 3, ext bits 5-7, flags bits ≥ 9;
   * SAME_REMOTE or SAME_OWNER in an anchor record, or after a previous record that does not allow it (§7.5.2);
   * the node_delta of record 0 ≠ 0;
   * INVALID_FREF with K = 0, or with K = 7 when the parsed location is web (`delete_file_reference("")` would set "#" on an empty web reference, FileLocation.h:331-337);
   * URL = 1 without GEN; conv_mode not in {0, 1};
   * raw file types (typedc, local_type, gen_type) ≥ `FileType::Size`;
   * `prefix_id` > the table size;
   * state: `full_source` > 4 (FileLocationSource has 5 values, FM.h:58), `is_full_alive` > 1;
   * file_ids: count < 1, `main_index ≥ count`, or an id ≤ 0 or > INT32_MAX;
   * **the record's bytes not consumed exactly** (trailing bytes are an error).
1. **Remote location.**
   * K = 1: require `get_file_type_class(file_type) ∈ {Document, Secure, Encrypted}` (after the range check), then call `FullRemoteFileLocation(file_type, id, access_hash, DcId::from_value(dc), fref)`.
   * K = 2-5: require `get_file_type_class(file_type) == Photo`. Then build the source:
     * K = 2: `PhotoSizeSource::thumbnail(file_type, thumbnail_type)`; also require file_type in the parse whitelist (FileLocation.hpp:238-243).
     * K = 3/4: `PhotoSizeSource::dialog_photo(...)`; require `file_type == ProfilePhoto`.
     * K = 5: parse with a **versioned** parser (RV-7). `td::unserialize` uses a plain `TlParser` (tl_helpers.h:311-316), which has no `version()`, but `PhotoSizeSource::parse` calls it (PhotoSizeSource.hpp:188), so `td::unserialize` does not compile (verified by compiling both variants with the build flags; evidence `unser.cpp`, `unser2.cpp`). Use:
       ```cpp
       log_event::WithVersion<TlParser> p(bytes);
       p.set_version(static_cast<int32>(Version::Next) - 1);
       source.parse(p);
       p.fetch_end();
       if (p.get_error() != nullptr) { return decode error; }
       ```
       Then require the source type to be one of the four kind-5 types before calling `get_file_type`.
     * For all of K = 2-5: require `source.get_file_type(...) == file_type`, then call the photo constructor.
   * K = 7: `log_event::WithVersion<TlParser>` with `set_version(static_cast<int32>(Version::Next) - 1)`, `FullRemoteFileLocation::parse` (as spill_proto.inc:323-324 does), then `fetch_end()`, and check `get_error()`. The parse range-checks the type and sets parser errors (FileLocation.hpp:205-268).
2. **Invalid file reference.** If INVALID_FREF is set, call `location.delete_file_reference("")` after construction. Constructors and parse turn "#" into "" (FileLocation.h:244-248; FileLocation.hpp:213-216), and `delete_file_reference("")` sets "#" again (FileLocation.h:331-337) without touching node flags (N4).
3. **Construct the node.** `make_unique<FileNode>(LocalFileLocation(...) or LocalFileLocation(), NewRemoteFileLocation(), generate, size, expected, remote_name, url, owner, FileEncryptionKey(), FileId(main, 0), main_prio)` (FM.h:74-94). `init_ready_size()` is a no-op for non-Partial (FM.cpp:598-601).
4. **Assign every other member directly**: `remote_.full = std::move(location)`, `remote_.is_full_alive`, `remote_.full_source`, `file_ids_` (exactly; this overwrites the constructor's push_back at FM.h:93), the flags, the download state, the force-reupload time and `last_access_`.
5. **Never call** the setters (FM.cpp:764-807), `on_changed`, `on_*_changed`, `try_flush_*`, Context or FileView.
6. **The codec functions are private static members of FileManager** (it is a friend of FileNode, FM.h:134-135). Friendship does not reliably extend to nested classes, and `#define private public` is forbidden. Tests reach them through `FileManagerTestAccess` (D-19, §9).

#### 7.5.6 Size
* C2 measured 35.2 B/record (synthetic, ordered).
* C2+ adds about 1-2 B for node and main deltas and up to 1 B of flags.
* Records with long literal `remote_name` or local paths cost their length.
* Estimate: 37-49 B ordered or partially ordered, up to about 64 B shuffled (est.). The production value comes from the census and from `bytes:cold_records / file_node_cold` on the canary.

### 7.6 Eligibility (`get_spill_rejection(node, node_id)`, read directly from the slot)
A node is spilled only if all of these hold. Conditions are evaluated in this order, cheapest first (RV-34). Failures of conditions 1-8 are counted per pass by reason in `ineligible_pass_` and published as gauges at pass end (D-23). Condition 9 is not counted.
9. **Idle (checked first):** `access_epoch_ - last_access_ >= delay_epochs`, where `delay_epochs = ceil(delay / 60)`. Skipped in stress mode. A failing node only updates `E_min` (§7.7).
1. `upload_id_ == 0 && download_id_ == 0 && generate_id_ == 0` (reason `busy`).
2. The five transfer priorities are 0 (`busy`). `main_file_id_priority_` is not checked (SE1).
3. `!is_download_started_ && !generate_was_update_ && !upload_was_update_file_reference_ && !download_was_update_file_reference_` (`busy`).
4. `!upload_pause_.is_valid()` (`upload_pause`).
5. `local_.type() != Partial` (`partial_local`); `remote_.partial == nullptr` (`partial_remote`); `encryption_key_.empty()` (`encryption_key`); `pmc_id_.empty()` (`pmc`).
6. Every FileId in `file_ids_` has remote part 0, and `main_file_id_` is among them. None of them is in `file_download_requests_`, `file_upload_requests_` or `pending_user_file_downloads_` (FM.h:841, 857, 868) (`requests`).
7. A full non-web remote location has a non-external dc (`external_dc`).
8. A photo location's source is not Legacy or StickerSetThumbnail (`unsupported_source`, D-20). This is checked before the oracle or the encoder runs.
10. `node_id` is not in `spill_rejected_` (`rejected`).
11. The encoded record is ≤ `MAX_RECORD_BYTES = 1024` (D7: bounds `file_ids_` and strings). A too_big node goes into `spill_rejected_` and raises the `too_big` event counter once; it is not re-encoded at every pass (D-23).

Queries whose node fields were already zeroed by `do_cancel_*` (FM.cpp:2162-2191) stay in the query containers until the manager calls back. This is harmless: `finish_*_query` and `on_*_error_impl` restore the node transparently (SE2).

### 7.7 Timer, passes and budget
**One actor timer** serves the Stage-0 epochs and sampling, and the spill slices:
```
timeout_expired():
  if (is_closed_ || G()->close_flag()) return;            // stop() already cancels the timer; defensive
  CHECK(Scheduler::instance() == owner_scheduler_);       // set in init_actor (crit_tdlib §5 threading)
  now = Time::now(); update_access_epoch();
  if (now >= next_epoch_tick_) { on_epoch_tick(now); next_epoch_tick_ = next boundary; }
  if (has_spill_work(now)) run_spill_slice(now);
  update_spill_registration();                             // spill_active_count +/- 1 on change
  set_timeout_at(has_spill_work(now) ? min(next_epoch_tick_, next_slice_at_) : next_epoch_tick_);

has_spill_work(now) :=                                     // RV-25
  empty_head_ != NONE                                      // empty blocks are freed even when disabled (D-14)
  || (spill_enabled_ && (pass_running_ || sparse_head_ != NONE || (stress_ && now >= next_pass_at_)))
```
Uncompactable blocks leave the sparse list (D-21), so `sparse_head_ != NONE` cannot cause endless wake-ups.

**`init_actor` (Stage 3 part):**
* read the options;
* set `owner_scheduler_ = Scheduler::instance()`;
* set `next_pass_at_ = stress_ ? now : now + delay`;
* in stress mode with the spill enabled, arm the first timeout at `min(next epoch boundary, now + 1.0)` (RV-17);
* never sweep synchronously (N9).

**`on_epoch_tick`:**
* Stage-0 sampling (§4.3), outside the spill budget;
* re-read the options and evaluate the gate;
* if spilling is disabled: end any pass (`pass_running_ = false`) and keep only empty-block freeing (D-14);
* else `maybe_start_pass(now)`.

**`maybe_start_pass(now)`** is called from `on_epoch_tick` and at the start of every slice, and starts at most one pass per call:
```
if (!pass_running_ && gate_ok_ && now >= next_pass_at_ && (stress_ || live_nodes >= min_nodes_)) {
  pass_running_ = true; pass_cursor_ = 1; E_min = undefined; ineligible_pass_ = {};
}
```

**Pass:**
* walks node ids upward from 1 with a resumable cursor; empty and cold slots cost one 8-byte read;
* records `E_min`, the smallest `last_access_` among hot nodes that failed only the idle check.

At pass end, publish `ineligible_pass_` as the `ineligible_nodes:*` gauges, and set:
```
next_pass_at_ = max(now + max(60 s, delay / 32), E_min defined ? epoch_start(E_min) + delay : 0)
```
In stress mode, `next_pass_at_ = now`. Since an all-hot registry starts with `next_pass_at_ = instance_start + delay`, it is never scanned before T (crit_perf §2.3).

**`run_spill_slice(now)`:**
```
if (now - spill_window_start >= SPILL_WINDOW) { spill_window_start = now; spill_window_used = 0; }
budget = stress ? SPILL_BUDGET_STRESS : SPILL_BUDGET
available = budget - spill_window_used
if (available < SPILL_MIN_SLICE) { next_slice_at_ = spill_window_start + SPILL_WINDOW + jitter(0..1 ms); return; }
slice = min(available, max(SPILL_MIN_SLICE, budget / max(1, spill_active_count)))
deadline = now + slice
work, checking Time::now() after every encoded or compacted record and every 64 scanned slots (RV-34):
  1. blocks in the empty list: free_block()
  2. if enabled: compact blocks of the sparse list (§7.10)
  3. if enabled: maybe_start_pass(now); continue the pass (§7.8)
elapsed = Time::now() - now; spill_window_used += elapsed; spill_work_time_ += elapsed
next_slice_at_ = now + SPILL_WINDOW * max(1.0, spill_active_count * slice / budget)
```
* The re-arm scaling (SYN-6) bounds wake-ups to about budget/slice ≤ 5 per window per thread. Without it, N instances with a backlog would wake 40N times per second: 100 actors with 100 ms timers already cost 1.09-1.15% of a core (evidence `tick_out.txt`).
* An instance with no spill work keeps only its 60 s epoch timer, about 600x cheaper than a 100 ms timer (est.).
* A clock read is a vDSO call of about 20 ns (est.), against ≥1.5 µs per record.
* **Upper bound:** sweep, verify, compaction and freeing take ≤1% of each TDLib thread together, plus an overshoot of about one record or 64 slots (≤10 µs, est.). Restores come on top: about 10 µs/s at R = 7.7/s (est., arch defect 20). Stage-0 sampling is outside this budget, ≤0.15 ms per tick per instance (est., gated in §4.8).
* Under architecture option C (TDLib groups), each group thread gets its own budget automatically.

### 7.8 Spilling one node (inside a slice)
```
spill_one(node_id):
  auto &slot = file_nodes_[node_id]; FileNode *node = slot.hot(); if (!node) return;   // empty or cold
  if (!stress_ && !is_idle(node)) { track E_min; return; }                            // condition 9 first
  reason = get_spill_rejection(node, node_id); if (reason) { ++ineligible_pass_[reason]; return; }
  bool from_server = node->remote_.full_source == FileLocationSource::FromServer;
  auto classes = census_classes(*node);                     // for the exact cold census (§7.12)
  for (kind : {preferred_kind(node), KIND_TL if preferred != KIND_TL}) {
    for (;;) {                                              // at most two iterations: the second after a rollover
      if (open_block_ == NONE && !open_new_block()) { ++events_[no_memory]; stop the slice; return; }
      uint32 bid = open_block_; uint32 index = blocks_[bid].count;          // target fixed BEFORE encoding (D-26)
      EncoderContext ctx = index % 16 == 0 ? EncoderContext::anchor() : open_ctx_;
      encode(*node, node_id, kind, index, ctx, scratch_);   // ctx now describes this record
      if (scratch_.size() > MAX_RECORD_BYTES) { spill_rejected_.insert(node_id); ++events_[too_big]; return; }
      if (!block_fits(bid, scratch_.size())) {
        CHECK(index > 0);                                   // an empty block always fits
        close_open_block();                                 // bid may be listed; open_block_ = NONE
        continue;                                           // re-encode as record 0 (an anchor) of a new block
      }
      append(bid, index, scratch_, node_id);                // index 0: writes header.base_node_id = node_id
      if (verify_record(bid, index, node_id, from_server, *node)) { open_ctx_ = ctx; goto commit; }
      drop_last_record(bid);                                // count--, data_end back; open_ctx_ unchanged
      ++verify_failures_; log first N per process (member names);
      break;                                                // try the next kind
    }
  }
  spill_rejected_.insert(node_id); ++events_[verify]; return;
commit:
  auto &b = blocks_[bid];                                   // re-fetched by id (I11)
  b.live++; b.last_access_bound = max(b.last_access_bound, node->last_access_);
  FileNode *p = slot.release_hot(); slot.set_cold({bid, index}, from_server); delete p;
  ++spills_; ++cold_nodes_; record_bytes_ += len; cold_census_add(classes, len)
```
* `drop_last_record` at index 0 leaves an empty block. The next append at index 0 writes `base_node_id` again, and index 0 always uses the anchor context, so `open_ctx_` needs no rollback there. At index > 0, `open_ctx_` still describes record index-1, which is correct for the kind-7 retry.
* `close_open_block()` lists the closed block if `live == 0` (empty) or `2 * live < count` (sparse).
* `open_new_block()` reuses a free id or grows `blocks_`, then calls `malloc(BLOCK_BYTES)`. NULL means stop and retry at the next slice.
* Nothing in this routine pushes into `file_nodes_`, so `slot` stays valid.

### 7.9 Verify-on-spill (D1, RV-1)
`verify_record(bid, index, node_id, from_server, node)` returns true only if all of these hold:
1. `decode_file_node(blocks_[bid], index, tmp, decoded_id)` (**exactly the routine the restore uses**, decoding from the block bytes in their chain context) returns OK. That implies all §7.5.5 validations passed and the record's bytes were consumed exactly.
2. `decoded_id == node_id`. The oracle cannot see this: FileNode has no node-id member (FM.h:141-198), and for non-anchor records `main_delta` does not depend on the node id. Without this check, a node_delta, anchor or `base_node_id` bug would pass verify and turn into a process-wide LOG(FATAL) at the first restore.
3. `(tmp->remote_.full_source == FileLocationSource::FromServer) == from_server`, i.e. the slot bit is right.
4. `oracle(*tmp)` equals `oracle(node)`, computed into two reused scratch strings and compared with memcmp.

**The oracle** (port of `oracle()` in evidence `rt.cpp`, without `#define private public`) writes every member of FileNode in a fixed order, including the Z members:
* `td::serialize(local_)`, `td::serialize(*generate_)` or a "null" marker, and the presence of `remote_.partial`;
* for `remote_.full`: `td::serialize(L)` (the FileLocation.hpp store is complete for Full locations and keeps "#" raw), plus `(!L.is_web() && L.get_dc_id().is_external())`;
* `file_ids_` in order (value and remote part), `main_file_id_`;
* the raw 8 bytes of the double;
* `upload_pause_` (file id and internal upload id);
* all 6 priorities and every bool;
* `remote_.is_full_alive` and `full_source`, `size_`, `expected_size_`, `remote_name_`, `url_`, `owner_dialog_id_`, `pmc_id_` and the three query ids;
* `encryption_key_` as `td::serialize(encryption_key_)` plus the bytes `is_secret()` and `is_secure()`. Its store writes only `key_iv_` (FileEncryptionKey.h:70-73), and `type_` is private (FileEncryptionKey.h:75-76), so the public predicates are needed to see the type (RV-12);
* it excludes `last_access_` and capacities.
* Web dc_id_ cannot be external: there is no setter, and only the constructor and parse (`from_value`) set it (FileLocation.h:522-526; FileLocation.hpp:211).

**Never `operator==`.** It ignores access_hash and file_reference (evidence `eqcheck.txt`: 6 cases equal by `operator==`, different by `serialize`). **Never "compare encodings"**: the oracle is independent of the codec.

The oracle is not valid for Partial locations, whose `ready_size_` the TL drops (FileLocation.h:53-59, 662-668; N5). They are ineligible. Nodes with Legacy sources would crash the oracle itself (store(Legacy) is UNREACHABLE), so condition 8 of §7.6 runs before it.

**Guards:**
* `static_assert(sizeof(FileNode) == 464)` under `#if defined(__GLIBCXX__) && (defined(__x86_64__) || defined(__aarch64__)) && _GLIBCXX_USE_CXX11_ABI && !defined(_GLIBCXX_DEBUG)`. The size holds only on LP64 libstdc++ with the C++11 string ABI and without debug containers (SYN-4, RV-13).
* `static_assert(static_cast<int32>(FileType::Size) <= 28)` (5-bit typedc with raw values < Size; today Size = 28 and None = 29, FileType.h:46-47). Raise the bound together with the typedc width.
* **Oracle mutation test** (§9): for each member the oracle lists, changing it must change the oracle string, including a type-only change of `encryption_key_`. It proves that the oracle covers the members it knows about. It cannot detect a **new** upstream member (RV-23).
* **Layout test** (§9): in the test TU, through `FileManagerTestAccess`, compute every member's offset on an instance (pointer differences) and check that the members are contiguous and end at 464. With no internal padding today, a new upstream member changes either the offsets or sizeof, which fails the test or the static_assert. The rebase checklist (§8.1) remains the primary guard.

**Cost:** oracle ×2 + memcmp 101-106 ns warm (evidence `bench_out.txt`), plus one decode (≈0.7-1 µs, est.).

### 7.10 Compaction and block freeing (D2, RV-3, RV-4)
**Liveness.** Record `(b, i)` with decoded node id n is live iff `file_nodes_[n]` is cold and its locator equals `{b, i}` exactly. Node ids are never reused (`next_file_node_id`, FM.cpp:4768-4773), so a stale record can never match.

**Listing.** A block other than the open one goes to the sparse list when `2 * live < count`, either at restore (O(1)) or when it closes sparse, unless it is uncompactable. A block with `live == 0` goes to the empty list and is freed in a slice.

**Compacting block b** (in a slice; `compact_cursor_ = {b, next_index, running chain context}`, resumable):
```
for i from compact_cursor_ while time allows:
  decode record i of b sequentially (running context); n = decoded node id
  if !(file_nodes_[n].is_cold() && file_nodes_[n].cold_locator() == {b, i}): continue     // dead record
  tmp = the decoded node; a decode failure of a live record is LOG(FATAL), as at restore (§7.13)
  CHECK((tmp->remote_.full_source == FromServer) == file_nodes_[n].cold_from_server())
  re-append *tmp with the §7.8 encode / append / verify loop (node_id = n, from_server = slot bit),
      carrying last_access_bound = blocks_[b].last_access_bound into the target block (re-fetch by id)
  success:   file_nodes_[n].repoint_cold({bid, index});   // never set_cold or release_hot on a cold slot
             on_record_dead(b, len_i); ++compacted_records_; cold census unchanged
  verify failed for both kinds, or too_big:
             leave the slot pointing at (b, i), which stays live; blocks_[b].uncompactable = true;
             unlink b from the sparse list; ++compaction_failures_; stop compacting b       (D-21)
  no_memory: stop the slice; keep compact_cursor_
when blocks_[b].live == 0: b moves to the empty list (on_record_dead) and is freed by step 1 of a slice
```
* Compaction never touches `spill_rejected_` and never moves a cold node to hot.
* Compacted records arrive in b's order, so node ids in the open block can be non-monotonic. `node_delta` is a zigzag and handles this, and the codec test covers it.
* An uncompactable block is freed as soon as restores bring `live` to 0.
* No hot node is touched, so no `FileNode*` can be invalidated.
* Garbage is bounded by about 2x the live record bytes, plus the list backlog and any uncompactable blocks: worst case ≤59.5 MiB per 665k records at 46.9 B (crit_perf), uncompactable blocks excluded (expected 0, alerted).

**Restore never compacts or frees.** It only decrements counters and links the block into a list in O(1).

### 7.11 Restore path
In `get_file_node_raw` (FM.cpp:2682-2694):
```cpp
FileNode *FileManager::get_file_node_raw(FileId file_id, FileNodeId *file_node_id) {
  auto node_id = get_file_node_id(file_id);
  if (node_id == 0) return nullptr;
  if (file_node_id != nullptr) *file_node_id = node_id;
  auto &slot = file_nodes_[node_id];
  FileNode *node = slot.hot();
  if (node == nullptr && slot.is_cold()) node = restore_file_node(node_id, slot);
  if (node != nullptr && node->last_access_ != access_epoch_) on_file_node_access(node);
  return node;
}

FileNode *FileManager::restore_file_node(FileNodeId node_id, FileNodeSlot &slot) {
  CHECK(Scheduler::instance() == owner_scheduler_);
  auto start = Time::now();
  auto loc = slot.cold_locator();
  auto &b = cold_store_->blocks_[loc.block];          // safe: nothing on this path opens a block
  LOG_CHECK(b.data != nullptr && loc.index < b.count) << node_id << ' ' << loc.block << ' ' << loc.index;
  unique_ptr<FileNode> node; FileNodeId decoded_id = 0;
  auto status = decode_file_node(b, loc.index, node, decoded_id);           // bounds-checked; chain from the anchor
  LOG_CHECK(status.is_ok() && decoded_id == node_id) << status << ' ' << decoded_id << ' ' << node_id;
  CHECK((node->remote_.full_source == FileLocationSource::FromServer) == slot.cold_from_server());
  node->last_access_ = b.last_access_bound;
  auto len = record_length(b, loc.index);
  cold_store_->on_record_dead(loc.block, len);        // O(1) list move, no allocation
  cold_census_remove(census_classes(*node), len);     // exact cold census (§7.12)
  auto *p = node.release(); slot.set_hot(p);
  ++restores_; --cold_nodes_; account_restore_time(start, Time::now());     // double seconds + burst gauge
  return p;
}
```
* **No O(n) work** (EU-3, SYN-3): no rehash, no container growth and no free-list push on this path, only the node's own allocations. The prototype's 3-4 ms restore maximum came from a FlatHashMap erase that rehashed (FlatHashTable.h:466-470; evidence `proto_erase/run.log`). Without the erase, the maximum was 39-139 µs.
* **Burst gauge.** If `start - last_restore_end_ < 100 µs`, add to the current burst; else start a new one. The gauge is the maximum burst since the last poll.
* **Time accounting.** Restore and work times accumulate as double seconds and are exported as rounded microseconds, so ≈1 µs restores do not truncate to 0 or 1 (RV-33).
* The context is the caller's event. It is always a Td actor of this instance, so allocations are charged to the bot.

### 7.12 Interactions
* **merge** (FM.cpp:2193-2450).
  * `x_node.get() == y_node.get()` (FM.cpp:2213) restores both nodes.
  * The FileIdInfo re-pointing loop (2414-2418) reads `other_node->file_ids_` after the restore. Its CHECK (2416) holds because `file_ids_` round-trips exactly.
  * `file_nodes_[node_ids[other_node_i]] = nullptr` (2442) frees a hot node; the slot's `operator=(nullptr_t)` CHECKs that it is not cold.
  * Nothing between 2213 and 2442 can evict.
* **try_forget_file_id** (FM.cpp:1633-1650) restores through `get_file_node` before `td::remove(file_ids_, id)`.
* **register_* creation sites** (FM.cpp:1664, 1708-1716, 1795-1803, 1850-1856, 1938-1945): the same text works. `auto &node = file_nodes_[id]` stays valid, because nothing pushes into `file_nodes_` before its last use (true today; register_file's last use at 1999 precedes its merges), and a restore writes only its own slot.
* **register_remote hit path:** `is_file_node_from_server_no_access` reads the slot bit when the slot is cold (no restore).
* **FileReferenceManager** is untouched. Its calls (`get_main_file_id`, `add_file_source` → `get_sync_file_node`, FM.cpp:2483) restore transparently, which costs only performance.
* **TL store path** (`store_file` → `get_file_view`, const via `const_cast`, FM.h:964-966) restores transparently.
* **hangup** (FM.cpp:5386-5431) touches only nodes of queries, and those restore transparently. It also unregisters from the thread budget.
* **Stage 2 indexes** are untouched by spill, restore and compaction.
* **The Stage-0 sampler** (RV-32):
  * uses `slot.hot()` for the census and sizes of hot nodes, scaling by (hot nodes / sampled hot nodes);
  * counts a cold slot as idle ≥ `access_epoch_ - blocks_[block].last_access_bound`;
  * **never decodes a record.** The census of cold nodes is exact: `cold_census_[class]` and `cold_census_bytes_[field]` are incremented at commit (§7.8) and decremented at restore (§7.11), from the same `census_classes()` function. Compaction leaves them unchanged;
  * each `census:<class>` gauge is the sampled hot estimate plus the exact cold count; `census_cold:<class>` additionally exports the exact cold part;
  * adds the gauges `bytes:cold_records`, `bytes:cold_dead`, `bytes:cold_free`, `bytes:cold_block_table` from exact totals.

### 7.13 Error handling

| Event | Behaviour |
|---|---|
| Ineligible (conditions 1-8) | Node stays hot; counted in the per-pass `ineligible_nodes:<reason>` gauge |
| Record > 1 KiB | Node stays hot and goes into `spill_rejected_`; `too_big` event counter +1 |
| Verify mismatch (compact kind) | Record dropped; retry with kind 7; `verify_failures` +1; first N per process logged with member names |
| Verify mismatch (kind 7) | Node stays hot and goes into `spill_rejected_`; `verify` event counter; alert |
| Block malloc returns NULL | Slice stops; `no_memory` event counter; next slice retries |
| Compaction re-append fails (both kinds or too_big) | Old record stays live; block marked uncompactable and unlisted; `compaction_failures` +1; alert (D-21) |
| `operator new` failure | Process abort, as today (`-fno-exceptions`, TdSetUpCompiler.cmake:53) |
| Decode failure or node-id mismatch at restore, or of a live record during compaction | **LOG(FATAL)**. No placeholder is possible: `FileNodePtr::get` CHECKs (FM.cpp:559-563), and dozens of CHECKs outside files/ assume a remote location (a grep for `CHECK(.*remote_location` outside files/ finds 44 lines; not classified one by one). Reachable only through memory corruption or a codec bug that escaped verify. Verify decodes the exact stored bytes and checks status, length, node id, FromServer bit and oracle |
| Restore on the wrong thread | CHECK (cannot happen today: all access is on scheduler 0) |
| Option turned off at runtime (tests via `setOption`, or the optional switch of D-22) | No new spills or compaction; cold nodes restore lazily; empty blocks are freed. In production without the switch, rollback is a process or shard restart without the flag (D-22) |
| Instance close with cold nodes | The slot destructor ignores tags; `cold_store_` goes into the same `destroy_on_scheduler` call, and `~FileNodeColdStore` frees every block (RV-6). Tested by T1 under ASan with LeakSanitizer and by a heap-baseline check |
| Budget registration still set in `~FileManager` | LOG(ERROR) and unregister on the owner thread; DCHECK in debug builds and T1 (RV-11) |

### 7.14 Every touched code site (baseline lines; td bc9c263 + 0001 + 0002)

| File:line | Function | Stage | Change |
|---|---|---|---|
| FM.h:74-94 | FileNode ctor | — | unchanged (decode uses it, then overwrites `file_ids_`) |
| FM.h:134-135 | FileNode friends | S3 | add `friend class FileManagerTestAccess;` (D-19) |
| FM.h:197-198 | FileNode members | S0 | `uint32 last_access_ = 0;` in tail padding |
| FM.h (after FileNode) | — | S1a, S2, S3 | `StableChunkedVector`, `FileLocationIndex`, `FileNodeSlot`; forward declarations of `FileNodeColdStore` and `FileManagerTestAccess` |
| FM.h:242-258 | FileNodePtr | — | unchanged |
| FM.h:483 | public | S0 | `get_memory_object_counts()`, `get_file_registry_statistics()`, struct `FileRegistryStatistics` |
| FM.h:651 | STORE_FILE_INFO | S1a | `static_assert(!STORE_FILE_INFO)` |
| FM.h:830-834 | FileIdInfo | S1a | 8 B struct |
| FM.h:893-896 | three maps | S2 | `FileLocationIndex` (same names) plus seed |
| FM.h:898 | `file_id_info_` | S1a | `StableChunkedVector<FileIdInfo>` |
| FM.h:900 | `file_nodes_` | S3 | `WaitFreeVector<FileNodeSlot>` |
| FM.h:~916 (after `file_node_size_warning_exp_`) | members | S0, S3 | epochs, counters, sample ring, `deleted_file_node_count_`; `cold_store_`, pass state, cached options, `owner_scheduler_`, `spill_registered_` |
| FM.h:1026-1027 | private overrides (`hangup`, `tear_down`) | S0 | add `void timeout_expired() final;` next to them |
| FM.h:1029 | FileManager friends | S0 | add `friend class FileManagerTestAccess;` (D-19; Stage 0 needs it for the sampler gate) |
| FM.h:397-399 | `friend class Requests` (0001) | S0 | removed from 0001 |
| FileLocation.h:538-540, :722, :870 | comparators | S2 | `hash_key` / `hash_location_key` |
| FM.cpp:52 | anonymous namespace | S0, S3 | constants; thread budget variables; codec helpers |
| FM.cpp:141-550 | FileInfo classes | S1a | `#if 0` |
| FM.cpp:575-577 | `FileNodePtr::operator bool` | S0 | `has_file_node` |
| FM.cpp:1309-1320 | constructor | S0, S2 | epoch start; index seed |
| FM.cpp:1322-1332 | `init_actor` | S0, S3 | arm the timer (never sweep); read options; `owner_scheduler_`; stress first timeout |
| FM.cpp:1334-1337 | destructor | S3 | add `cold_store_` to `destroy_on_scheduler`; budget check with LOG(ERROR) |
| FM.cpp:1581-1585, 1655-1681, 1700-1745, 1776-1788, 1844-1846, 1950-2018 | index sites | S2 | §6.3 |
| FM.cpp:1620-1623 | `get_file_id_info` | S1a | inline element |
| FM.cpp:1662/1670, 1706/1715, 1792-1793/1802, 1851/1859 | FileInfo lines | S1a | delete |
| FM.cpp:1664, 1708, 1795, 1850, 1938 | node creation | S0, S3 | stamp `last_access_`; slot `operator=` / `operator->` |
| FM.cpp:1776-1781 | register_remote hit path | S0, S3 | `is_file_node_from_server_no_access` |
| FM.cpp:2442 | merge slot free | S0, S3 | `deleted_file_node_count_++`; slot `= nullptr` CHECKs hot |
| FM.cpp:2682-2694 | `get_file_node_raw` | S0, S3 | stamp; restore |
| FM.cpp:4755-4766 | `next_file_id` | S1a | `push_back(FileIdInfo())` |
| FM.cpp:4768-4773 | `next_file_node_id` | S3 | `emplace_back()` |
| FM.cpp:5386-5431 | hangup | S3 | unregister budget before `stop()` |
| FM.cpp:5433-5437 | tear_down | S3 | unregister budget (idempotent); optional cold counts in the log |
| new in FM.cpp | `timeout_expired`, `on_epoch_tick`, `sample_registry`, `maybe_start_pass`, `run_spill_slice`, `get_spill_rejection`, encode / decode / oracle / `census_classes` (static members), `restore_file_node`, compaction, block lists, `FileNodeColdStore` | S0, S3 | §4, §7 |
| Requests.cpp:2998-3010 (0001) | getMemoryObjectCounts | S0 | public FileManager methods; plus `getFileRegistryStatistics` |
| td_api.tl:9807 (types) and :15793 (function) (0001) | schema | S0 | §4.4 |

Server sites are in §8.

### 7.15 Invariants (each must have a test or a CHECK)
1. **I1. Eviction only in slices.** Spill, compaction and block freeing run only inside `timeout_expired`, from the scheduler loop. A restore never evicts, compacts or frees.
2. **I2. Pointers live for one synchronous call.** A raw `FileNode*`, or a pointer into a node, is valid until the current event returns. No member or lambda stores such pointers (grep over td/telegram finds no `Location *x_;`, `FileNode *x_;` members and no captures of `get_full_remote_location()`). Keep the grep as a review item.
3. **I3. Exactly one live record per node.** Liveness = exact tag; the decoded node id is checked at every restore and at every verify.
4. **I4. Live counts.** `block.live` = the number of slots that point into the block. A block id is reused only after `live == 0` and a free in a slice. A debug audit (stress tests, T1) walks all slots, recounts, and checks that no slot points into a free block.
5. **I5. Stamping discipline.** The sweep, verify, compaction and the sampler never stamp, restore or write a node.
6. **I6. Frozen cold state.** Every mutation of a node goes through `get_file_node_raw`, so a cold node's state, including the FromServer bit, is exact.
7. **I7. FileIds and indexes are never touched by Stage 3.**
8. **I8. No growth on the restore path.**
9. **I9. Single thread.** Every access to a FileManager happens on its scheduler (CHECK in restore and slices).
10. **I10. Budget registration** is balanced by hangup and tear_down, and checked in the destructor (LOG(ERROR), DCHECK).
11. **I11. Index-only block addressing.** No `ColdBlock` reference or pointer survives a call that can open, close or free a block (generation assert in debug and stress builds).
12. **I12. The store owns its blocks.** Every non-null `ColdBlock::data` is freed exactly once, by `free_block` or by `~FileNodeColdStore` (LSan in T1).
13. **I13. Verify is complete.** A record is committed only if its decode status, consumed length, node id, FromServer bit and oracle all match (codec test with corrupted node_delta).

### 7.16 Cost model

| Item | Value |
|---|---|
| Restore (C2+, in TDLib) | 1.0-1.5 µs p50 (est.: C2 decode warm 0.67 / cold 0.85 µs p50, cold p99 2.41 µs measured standalone, chain decode included; plus node construction 0.2-0.3 µs) |
| Restore tail | parse+build p99.9 15-16 µs (latency `run1.txt`); rare 0.1-0.6 ms outliers seen in the prototype |
| Cold `getStickerSet` (120-400 restores) | 0.4-1.0 ms in one event (est.); gate T1/T2; alert at 0.5 ms burst |
| Spill per node | encode ≤1 µs + verify decode ≈0.7-1 µs + oracle ≈0.1 µs + delete ≈0.1 µs ≈ 1.5-4 µs (est.; TL encode measured 0.9-1.7 µs/node without verify) |
| Re-encode at block rollover | one extra encode per block, ≈1 µs per ~80-100 records (est.) |
| Steady pass | ≈4 ms per 806k slots and 35k hot nodes (est.), at most once per max(60 s, delay/32) |
| Initial backlog, 665k nodes | 1.3-2.7 s CPU = 130-270 s at 1% per thread, shared by all instances on the thread (est.) |
| Stage-0 sampling | ≤0.15 ms per tick per instance (est.); outside the spill budget; gated (§4.8) |
| Per cold file, with Stages 1a + 2 | record 37-49 B + slot 8 + FileIdInfo about 8 + index ≈25 (22 B × 1.15 keys) ≈ 78-90 B (est.) |
| Per instance fixed | one 4 KiB open block + block table + an epoch timer + the 16-entry sample ring |

### 7.17 Effort
* 900-1,250 production lines in FM.{h,cpp} (est.);
* 500-700 lines of codec, fuzz, slot, oracle, mutation and layout tests;
* about 600 lines for the T1 driver (including the FromServer and test-access paths) and the T2 bench;
* about 150 lines for server options and metrics.

**The prototype is not a code base to extend.** These parts must not be carried over (N7, evidence `spill_proto.inc`):
* its global `static std::map` keyed by the FileManager address, never freed: a leak, and a new instance at a reused address would inherit old records;
* its `std::string` arena;
* its side FlatHashMap locator;
* `#define private public`;
* its `getFile(-777)` trigger.

Reuse only:
* the hook placement;
* `store_node` / `parse_node` as a reference for the oracle and kind 7;
* `driver.cpp` as the starting point of T1 (it already creates the Td actor directly, driver.cpp:158).

---

## 8. Fork integration

### 8.1 Patch layout (D-01, D-02, D-03, D-24)

| Patch | Owns (exact file list) | Content |
|---|---|---|
| `0001-memory-object-counts.patch` | 18 files: `td/generate/scheme/td_api.tl`; the 14 headers that get `friend class Requests` (`td/telegram/{Animations,Audios,Chat,Documents,FileReference,Messages,Poll,Stickers,Story,User,VideoNotes,Videos,VoiceNotes,WebPages}Manager.h`); `td/telegram/MessagesManager.cpp`; `td/telegram/Requests.h`; `td/telegram/Requests.cpp`. **No FM.h** | as today, plus `getFileRegistryStatistics`; file counts via `get_memory_object_counts()`. Start from evidence `patchsplit/0001-new.patch` |
| `0002-container-retired-slots.patch` | `tdutils/td/utils/Container.h` | unchanged |
| `0003-file-registry.patch` (new) | `td/telegram/files/FileLocation.h`, `td/telegram/files/FileManager.cpp`, `td/telegram/files/FileManager.h` | Stages 0, 1a, 2, 3 (one patch, separate fork commits) |

Rules:
* **No new files** in any patch (D-03). If that is ever needed:
  * the README revert step must become `git -C td checkout . && git -C td clean -f -- <new files>`;
  * the regeneration recipe must run `git -C td add -N <new files>` first.
* **Explicit file lists for regeneration (RV-16).** The README recipe takes the file list from the `diff --git` headers of the existing patch (td-patches/README.md, "Updating TDLib" step 3). 0003 before Commit C contains only FM.h and FM.cpp, so regenerating it at Commit C would silently drop the FileLocation.h hunks. Fresh clones, CI and Docker would then fail to compile FM.cpp, while the developer's locally modified tree still builds. Applying the old recipe to the current 0001 would also pull 0003's FM.h changes into 0001. Replace the `files=$(sed …)` line with the explicit lists of the table above, for example:
  ```
  case $p in
    *0001-*) files="td/generate/scheme/td_api.tl td/telegram/AnimationsManager.h … td/telegram/Requests.cpp" ;;
    *0002-*) files="tdutils/td/utils/Container.h" ;;
    *0003-*) files="td/telegram/files/FileLocation.h td/telegram/files/FileManager.cpp td/telegram/files/FileManager.h" ;;
  esac
  ```
* **Patch-ownership test (new, in run_all.sh):** `test/test_patches.py`, or a function in `test/test_docs.py`, checks that the `diff --git` file set of each patch equals the README list and that the sets of different patches are disjoint.
* **Dependency direction.** 0001 depends on 0003's public methods; 0003 never includes td_api types for these statistics. Rebase them together.
* **No new CMake content check is needed.** A missing 0003 fails loudly when Requests.cpp is compiled.
* **Existing checkouts.** After pulling the changed patches, run `git -C td checkout .` and then CMake. A checkout that still has the old 0001 applied fails configure with "td_api.tl: patch does not apply" (FI-2, measured). Docker builds start from `COPY .` and are unaffected.
* **Upstream.** 0003 applies strictly to TDLib 1.8.71 (FI E3). 0001 already needs manual work there (docs/architecture/08-fork-infra.md:325-336).

**td-patches/README.md must document:**
* the 0003 row and the explicit file lists;
* that 0003 changes behaviour only when `xfile_spill_delay` is set (the index and FileIdInfo layout have no behaviour change);
* the rebase checklist for 0003:
  * compare the FileNode member list with §7.5.4;
  * update the codec, the oracle and the layout test;
  * the `sizeof` static_assert;
  * `PhotoSizeSource::Type` (kind table, census classes) and the hash fields next to the comparators;
  * run `file-index-test` and `file-spill-test`.

### 8.2 Configuration

| Server flag | ClientParameters field (unset value) | TDLib option | Server range | FileManager clamp |
|---|---|---|---|---|
| `--tdlib-file-spill-delay-seconds=<seconds>` | `file_spill_delay_` (int32; 0 = off, default) | `xfile_spill_delay` (integer; empty = off) | 0 or 600-2592000 | absent or ≤ 0 → off; otherwise clamp to [60, 2592000] (60 lets T1/T2 set short delays directly) |
| `--tdlib-file-spill-min-nodes=<nodes>` | `file_spill_min_nodes_` (int64; -1 = not given → empty) | `xfile_spill_min_nodes` (integer; empty = 1000) | -1 (unset) or 0 to 1000000000 | absent → 1000; clamp to [0, 1e9] |
| `--tdlib-file-spill-stress` (tests only) | `file_spill_stress_` (bool) | `xfile_spill_stress` (boolean; empty = false) | requires a delay > 0 | ignored unless the delay is > 0 |

An option value of the wrong type is treated as absent and logged once (RV-27).

**Plumbing:**
* `ClientParameters.h:121-122` (next to `message_unload_delay_`, whose convention is "0 if the default value must be used");
* `telegram-bot-api.cpp:271-275` (option parsing) and `:384-388` (range checks; stress requires a delay);
* `Client.cpp:9776-9786`: **always** send all three setOption requests, with the value or `optionValueEmpty`, exactly like `message_unload_delay` (Client.cpp:9777-9784).

Why always:
* x options persist in td.binlog (OptionManager.cpp:388-399), are reloaded at start (:62-77) and are applied before FileManager exists (Td.cpp:865-873 vs 1138). Without a reset, removing the flag would leave spilling on (FI-5).
* x options are accepted for bots, with any value type and no range check (OptionManager.cpp:1081-1102), so the server validates and FileManager clamps (FI-6).
* A misspelled non-x name is rejected with 400 and logged as an error, which restart_test catches.

**Other configuration notes:**
* **Docker.** `docker/entrypoint.sh:16-33` maps `TELEGRAM_TDLIB_FILE_SPILL_*` to the flags automatically. Extend `test_docker.py` (T8).
* **Not configurable:** the budget constants (a flag would need a unit outside the README's list) and verify. Add a flag only if T2 shows that tuning is needed.
* **Scope.** Flags are process-wide and parsed once, and options are sent only at instance start (Client.cpp:9766-9786). There is no per-bot enable or rollback. A canary is per shard or per process (arch S7). A per-bot filter flag (FI-20) and a stat-port kill switch (D-22: sends `setOption("xfile_spill_delay", optionValueEmpty)` to every live client, and FileManager stops spilling at its next epoch tick) are optional owner decisions.

### 8.3 Metrics (Stage 3 additions)
TDLib names, carried by the generic TL (all gauges always emitted, S0-15):
* gauges: `restore_max_burst_us` (since the last poll), `bytes:cold_records`, `bytes:cold_dead`, `bytes:cold_free`, `bytes:cold_block_table`, `ineligible_nodes:<reason>` (distinct nodes failing conditions 1-8 in the last completed pass; idleness not counted), `census_cold:<class>`;
* counters: `spills`, `restores`, `restore_us`, `spill_work_us` (both accumulated as double seconds, exported rounded), `verify_failures`, `spill_rejects:<event>` for the one-time events `verify`, `too_big`, `no_memory`, `compaction_failures`, `compacted_records`;
* `get_memory_object_counts` adds `file_node_cold`.

| Family | Type | Across graceful restarts |
|---|---|---|
| `tgbotapi_bot_tdlib_objects{type="file_node_cold"}` | gauge | per instance |
| `tgbotapi_bot_file_node_spills_total` | counter | accumulated |
| `tgbotapi_bot_file_node_restores_total` | counter | accumulated |
| `tgbotapi_bot_file_node_restore_seconds_total` | counter | accumulated |
| `tgbotapi_bot_file_spill_work_seconds_total` (sweep, verify, compaction on the TDLib thread) | counter | accumulated |
| `tgbotapi_bot_file_spill_verify_failures_total` | counter | accumulated |
| `tgbotapi_bot_file_spill_rejects_total{reason}` (events: verify, too_big, no_memory) | counter | accumulated |
| `tgbotapi_bot_file_spill_compaction_failures_total` | counter | accumulated |
| `tgbotapi_bot_file_spill_compacted_records_total` | counter | accumulated |
| `tgbotapi_bot_file_spill_ineligible_nodes{reason}` | gauge | per instance |
| `tgbotapi_bot_file_node_restore_max_burst_seconds` (max since the last poll) | gauge | per instance |

Accumulation is the Stage-0 pattern: positive deltas per name, plus the final poll before close.

**Alerts:**
* any increase of `verify_failures_total` or `compaction_failures_total`;
* burst > 0.5 ms;
* a regression of `tgbotapi_scheduler_max_lag_seconds{scheduler="0"}` (METRICS.md:168-169);
* the work share `rate(tgbotapi_bot_file_spill_work_seconds_total[5m])` summed per process > 0.01 × TDLib threads.

### 8.4 HeapSampler and memory limits
* **Attribution.**
  * Each allocation is sampled with p = 1 − exp(−(n+16)/interval) and charged with weight chunk/p to the owner of the current actor context (HeapSampler.h:15-27).
  * A free is charged to the owner recorded at allocation, whatever the thread (HeapSampler.cpp:700-722).
  * FileManager inherits Td's Global context (ActorInfo.h:40-41; Td.cpp:1139), which the Client registers for the bot's `tdlib` part (Client.cpp:8964-8988).
  * Therefore blocks allocated in `timeout_expired` and nodes restored in any Td actor are charged to the bot. Nodes freed by the sweep reduce the charge immediately. Destruction on the GC scheduler is still charged correctly.
  * The heap owner is per bot and outlives instances (BotMetrics.cpp:133-139). A leaked block would therefore stay in the bot's `tdlib` part forever and could make memory-limit restarts repeat; hence the store destructor (RV-6) and the T1 leak checks.
* **Constraints:**
  * never over-align blocks;
  * never sweep in a `need_context=false` helper actor such as SleepActor (docs/architecture/08-fork-infra.md:65-74).
* **The per-bot figure is an unbiased estimate** (σ ≈ √(interval × memory), METRICS.md:212-214), not exact (SE4).
* **`--tdlib-restart-bot-memory-limit-mib`** compares the client + tdlib parts (BotMetrics.cpp:194-198; ClientManager.cpp:381-391). Spilling lowers this directly, so it becomes the primary limit.
* **`--tdlib-restart-memory-limit-mib`** compares process RSS (ClientManager.cpp:371-380).
  * On glibc, freed node memory stays in the arena (+0.0 MiB RSS after freeing 392 MiB, synthetic). It is reused instead: 35k new nodes added only 0.8 MiB of RSS (`default.txt:71`).
  * **RSS may also rise temporarily by up to the cold-store size while the store is built** (RV-36). The prototype's spill raised RSS by 49.4 MiB in TDLib (rerun `run.log:15`). That arena was one 80 MiB buffer, likely mmapped (not verified). 4 KiB C2+ blocks come from the heap and may reuse freed node holes, but this is not measured; T1 measures it.
  * So this trigger keeps choosing victims by heap and frees little RSS. Cooldown and minimum uptime bound the rate. This problem exists today (RESTARTS.md:135-136); spilling widens the gap. On glibc, set this limit higher as a safety net.

### 8.5 Allocator and RSS
* The Docker image is glibc only (Dockerfile:20-25). Never call `malloc_trim` from the sweep: it stalled other threads 137 ms at 700k nodes and 380 ms at 2M (`trimlock.txt`). Leave `--malloc-trim` as it is.
* **jemalloc** (`decay_out.txt`, `je_default.txt`):
  * default configuration: 0 MiB returned while the process is idle; with allocation activity, 428 → 294 MiB (≈31%) within 20 s;
  * `MALLOC_CONF=background_thread:true`: 428 → 205 MiB (≈52%) within 10 s, idle or active;
  * the design's "215-319 MiB at once" used decay 0 (EU-9).
* **Recommendation:** try jemalloc with `background_thread:true` on the Stage-3 canary, and run restart_test `policy`, `policy_limits` and `memory` under `LD_PRELOAD`. Memory-limit restarts may overshoot under decay (arch crit_ops D21).
* **Adopting jemalloc in Docker** is an owner decision:
  * install `libjemalloc2`;
  * set `LD_PRELOAD` in the entrypoint (the path depends on the architecture);
  * set `MALLOC_CONF`;
  * gate it with a `TELEGRAM_BOT_API_*` variable, which test_docs exempts.

### 8.6 Graceful restarts and close paths
* **All close paths go through `Td::close`:**
  * graceful restart (Client.cpp:8768-8773);
  * `Client::close` (8634-8645);
  * shutdown;
  * a close started by TDLib.
* **Order:**
  1. The FileManager actor is reset (Td.cpp:721).
  2. `hangup` (FM.cpp:5386-5431) cancels queries, sets `is_closed_` and calls `stop()`, which cancels the timer.
  3. The object is destroyed (Td.cpp:540), only after its `tear_down` released `parent_`. `~FileManager` moves the containers, `cold_store_` included, to the GC scheduler (FM.cpp:1334-1337).
  4. OptionManager is destroyed (Td.cpp:586-587).
* **Requirements:**
  * the slot destructor frees only hot nodes; `cold_store_` goes into the same `destroy_on_scheduler` call (D4), and `~FileNodeColdStore` frees every block (RV-6);
  * restores still work between hangup and destruction (synchronous, no actor needed);
  * the sweep returns at once when `is_closed_ || G()->close_flag()`;
  * hangup releases the budget registration;
  * a restarted instance starts with an empty registry, so nothing is migrated.
* **Positive side effect (est., to be measured in T1).** Destruction frees about 7.38 allocations per node today, so a cold store should make teardown faster.
* **T against restart cadence.** Nothing spills until T after an instance starts. With `--tdlib-restart-interval-seconds` < T, or memory restarts before T, spilling never runs. Choose T with `tgbotapi_bot_instance_uptime_seconds` (FI-14).
* **Rollback is not per bot.** A graceful restart of one bot (`?restart=<bot_id>`) re-sends the process-wide flag values, so the bot keeps spilling. Rollback is a process or shard restart without the flag, unless the optional switch of D-22 exists.

### 8.7 Multi-bot threads
* All Td instances run on scheduler 0 (Client.cpp:8977-8980).
* The budget is per thread (§7.7), so N instances share 1% instead of taking N%: arch S1, FI-11 (crit_perf measured 1 ms × 100/s as INCONCLUSIVE on p99, +1.07 ms).
* Under architecture option C, each group thread gets its own budget.
* The canary per shard (arch S7) limits the new LOG(FATAL) path to N/K bots.

### 8.8 Documentation to update
* **README.md:98-131:** a bullet under "Changes of this fork" and three option rows.
* **RESTARTS.md:**
  * file nodes are spilled after the idle time and never deleted (:10-25);
  * options, how to choose T against restarts (:62-90), and that rollback needs a process restart (D-22);
  * glibc RSS (including the temporary rise) and jemalloc limitations (:127-138);
  * tests (:140-160).
* **METRICS.md:**
  * types and the new meanings of `file_node`, `file_id` and `remote_file_location` (:104-120);
  * the new families;
  * accumulation of TDLib counters (:29-36);
  * the cold store is charged to `tdlib` (:199-214).
* **VERIFICATION.md:** claims table (:11-22), restart scenario table (:31-47), a new section for T1, T2 and T7.
* **docs/architecture/README.md:** scheduler 0 runs the sweeps and scheduler 2 destroys the cold stores (:101-105); patches (:530).
* **docs/architecture/08-fork-infra.md:**
  * 0001 now has 14 friend classes in 18 files, and 0003 is added (:35);
  * 1.8.71 notes (:325-336);
  * the outbound `getFileRegistryStatistics` (:401-403);
  * the rebase recipe with explicit file lists (:512-522).
* **docs/architecture/04-client-core.md:478-484:** the new request and the final poll.
* **td-patches/README.md:** §8.1.

---

## 9. Tests and acceptance gates

**Common gate for every stage:** `test/run_all.sh <build dir>` passes. It covers:
* container-test;
* heap-sampler-test with glibc and jemalloc, plain and in audit mode;
* `test/verify/test_tools.py`;
* `test/test_docs.py`;
* `test/restart/restart_test.py` (18 scenarios today);
* `test/test_docker.py`;
* new: the patch-ownership test (§8.1), `file-index-test` (from Stage 2) and `file-spill-test --nodes=30000 --stress` (from Stage 3).

**Build.** run_all.sh builds an explicit target list itself (test/run_all.sh:18-19). Extend that line, and the documented command, to:
```
cmake --build "$build" --target telegram-bot-api heap-sampler-test container-test restart-test-fake-auth \
  restart-test-fake-updates file-index-test file-spill-test
```
Fresh build: `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release` followed by the command above. Run CPU-heavy measurements on an idle machine, pinned with `taskset`.

**ASan build (T1 and the slot tests; not tried yet):**
```
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_FLAGS="-fsanitize=address -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address -DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF
cmake --build build-asan --target file-spill-test file-index-test
ASAN_OPTIONS=detect_leaks=1 build-asan/file-spill-test --nodes=200000 --stress
```
This is a separate build directory with a full TDLib rebuild (comparable to the 628-step build; est. ≥40 CPU-minutes). HeapSampling must be off because HeapSampler replaces the allocator. TDLib globals may need an LSan suppression file (not verified).

**Test seam (D-19).** `FileManagerTestAccess` is declared a friend in FileNode and FileManager (FM.h) and defined only in the test TUs. It provides static wrappers: `encode`, `decode`, `oracle`, `census_classes`, `audit_live_counts`, `sample_registry_now`, `make_node` / `set_member` (for the mutation and layout tests), `cold_store_stats`, and a persistent-id helper that serializes a `FullRemoteFileLocation` the way `FileNode::get_persistent_id` (FM.h:213-214, private) does. `#define private public` remains forbidden.

| Stage | Test | Content and pass criterion |
|---|---|---|
| S0 | run_all.sh | passes, including test_docs with the new METRICS.md rows (FI-7) |
| S0 | restart_test `resources` (S0-8) | new types present; `file_node ≤ file_node_slot`; idle access counters present at 0 from the first poll and not decreasing across a graceful restart |
| S0 | `s0_metrics_check.py` (evidence) | families appear in `/metrics`; graceful restart; clean exit |
| S0 | **sampler cost gate** (§4.8; driver on the pattern of `sampler_cost.cpp`) | 700k nodes: `sample_registry` ≤0.25 ms p50 and ≤1 ms max (cache evicted); `getFileRegistryStatistics` ≤0.05 ms p50 |
| S0 | `latency_ab.py` old against new binary, 40 rounds | PASS. Allowances are the larger of a relative and an absolute increase: p99 15% or 0.5 ms, p99.9 25% or 1 ms (latency_ab.py:61-68) |
| all | patch-ownership test | each patch's file set equals the README list; sets disjoint |
| S1a / S2 | compile with build warning flags | 0 warnings |
| S1a / S2 | **`file-index-test`** (new, EXCLUDE_FROM_ALL, in run_all.sh) | §6.6: 0 mismatches; all 5 mutations detected; SipHash known-answer test |
| S1a / S2 | in-situ driver (`idx_driver.cpp` with `restart-test-fake-auth`) | output identical to baseline; sizes equal; clean close |
| S2 | optional `TD_FILE_INDEX_CHECK` canary, ≥7 days | mismatch counter 0 |
| S3 | **codec unit test** (inside `file-spill-test`) | the 22 cases of `rt.cpp`, plus randomized nodes over every kind, every PhotoSizeSource type, "#" references, ordered and merged `file_ids_`, every flag and the download state, web with dc ≠ 0 (kind 7), FullLegacy (kind 7, **must not crash**), extreme dialog ids (tag 3), anchors at k % 16 == 0, a dropped record 0 followed by a different node at index 0, non-monotonic node ids (compaction order), and SAME_REMOTE / SAME_OWNER chains. Decode must equal the oracle. **A deliberately corrupted node_delta must make verify fail** (I13) |
| S3 | **codec fuzz test** | random bytes and single-byte mutations of valid records must return a decode error or decode to a node that verify rejects, and must never abort (run in the ASan build too) |
| S3 | **oracle mutation test** | for each FileNode member the oracle lists, mutate it; the oracle string must change. Includes a type-only change of `encryption_key_` |
| S3 | **layout test** | member offsets contiguous and ending at 464 (catches new upstream members together with the sizeof assert) |
| S3 | slot tests | move across a WaitFreeVector chunk boundary (32758 elements) and inner-vector reallocation; `repoint_cold` keeps bits 0-1; destroy with cold slots; ASan build |
| S3 | **T1 `file-spill-test`** (new target after CMakeLists.txt:176, pattern of `driver.cpp`; links tdcore; creates the Td actor directly on `ConcurrentScheduler(0, 0)` with a DB made by `restart-test-fake-auth`) | see "T1 in detail" below |
| S3 | **T2 lag bench** (mode of T1) | 10 Td instances × 300k nodes on one thread (≈2.6 GiB heap at the measured 922 B per file, rerun `run.log:11`), options set directly (`xfile_spill_delay` = 60, normal budget). A probe actor with a 5 ms timer. Lag is measured over a fixed 5-minute window that starts when all instances are eligible (≥2 epochs after registration), with spilling off and then on. Gate: p99 lag +0.5 ms and p99.9 +1 ms (absolute). Outputs: drain rate (spills/s per thread) and the work share. Sets the final budget constants |
| S3 | T3 restart_test under spill (smoke) | an environment variable read in `testlib.Server.start` (test/testlib.py:170-189) appends `--tdlib-file-spill-delay-seconds=600 --tdlib-file-spill-stress`; all scenarios pass. **These offline bots have about 0 file nodes, so T3 checks only option handling, overhead and regressions, not spilling** |
| S3 | T4 restart_test `options` (restart_test.py:497-511) | rejects a negative delay, a delay below 600, min-nodes below -1, and stress without a delay |
| S3 | T5 restart_test `resources` | `file_node_cold` present; counters non-decreasing across a restart; all Stage-3 gauges present at 0 |
| S3 | T6 new scenario `file_spill` | creates file nodes through the Bot API (sendDocument by file id; ids from the T1 persistent-id helper). Polls `/metrics` until `tgbotapi_bot_file_node_spills_total > 0`, with a 180 s deadline (stress starts about 1 s after init; the server polls every 60 s). Then a graceful restart with cold nodes and a clean exit. Open question: whether the pending send keeps the node busy (§12.4) |
| S3 | T7 `latency_ab.py --config=off=BIN --config=stress=BIN,--tdlib-file-spill-delay-seconds=600,--tdlib-file-spill-stress --rounds=40` | PASS. It checks overhead only, because the registries are tiny. Check the exact `--config` syntax with `--help` (per-config arguments are supported, latency_ab.py:425-430) |
| S3 | T8 `test_docker.py` | entrypoint maps `TELEGRAM_TDLIB_FILE_SPILL_DELAY_SECONDS` |
| S3 | T9 `verify_memory_accuracy.py offline` with stress on | per-bot memory still adds up |
| S3 | T10 `policy`, `policy_limits`, `memory` with `LD_PRELOAD=libjemalloc.so.2` | pass (arch crit_ops D21) |
| S3 | T11 canary shard | `verify_failures_total` = 0 and `compaction_failures_total` = 0; scheduler-0 lag not worse; burst ≤ 0.5 ms; RSS behaviour recorded on glibc and on jemalloc with background_thread |

**T1 in detail (RV-9, RV-18).** All direct FileManager calls run on the Td thread through `send_lambda` on the Td actor, using the Td pointer from `td_actor.get_actor_unsafe()`. `Td::file_manager_` is a public member (Td.h:218), and `register_remote`, `register_local`, `register_generate`, `register_url` and `merge` are public FileManager methods (FM.h:489-502).
1. **Node creation, ≥700k nodes:**
   * FromUser remote nodes of every kind through `td_api::getRemoteFile` with persistent ids built by the test helper: common documents of several types, every compact photo-source kind, sticker-set thumbnails (legacy and version), profile photos, web files with dc ≠ 0, and FullLegacy built by parse (as `fp_diff_prod.cpp` does);
   * **FromServer remote nodes** of the same kinds through `register_remote(loc, FileLocationSource::FromServer, owner, size, expected, name)`. getRemoteFile registers FromUser only (FM.cpp:4069), and inside FileManager only an upload completion registers FromServer (FM.cpp:4984), so this direct call is the only offline route to the dominant production shape;
   * `#url#` generate nodes through `getRemoteFile(<URL>)` (FM.cpp:3995-4005), and other generate nodes through `register_generate`;
   * local nodes, and register_local merges into remote FileIds, through `register_local(FullLocalFileLocation(type, path, mtime), owner, size, false, false, merge_file_id)` for real files in the test directory. This is the same call shape as on_download_ok (FM.cpp:4885);
   * explicit `merge()` of FromServer with FromUser nodes.

   Nodes expected to stay ineligible: none. External-dc and Legacy-source locations cannot be built by public paths, and no transfers are started. Every `ineligible_nodes:*` gauge must be 0.
2. **Spill** with the stress option. Assert `spills > 0` and `file_node_cold` equal to the number of eligible nodes after one pass, `verify_failures = 0`, `compaction_failures = 0`, and empty `spill_rejected_`.
3. **Equality.** `to_string(td_api::file)` and the persistent id before spill equal those after restore for every node: 0 mismatches.
4. **FromServer hit path.** Re-register the same locations FromServer while cold. The returned FileIds must be equal, and `restores` and `file_node_cold` must not change.
5. **Merges** with one side cold and with both sides cold.
6. **Cycles.** Restore every other node, re-spill, and force compaction, including `blocks_` growth during compaction. After each step, `audit_live_counts` (I4, no slot into a free block) must pass and `getFileRegistryStatistics` counts must be consistent.
7. **Close with cold nodes:**
   * ASan build with `detect_leaks=1`: no leak or error reports;
   * Release build: the heap change across create, spill and close (`mallinfo2().uordblks` after the GC scheduler ran) equals that of a control run without spilling within 1 MiB.
8. **RSS.** Record VmRSS before spill, after spill and after restore on glibc. Gate: after-spill RSS ≤ before + `bytes:cold_records` × 1.1 + 8 MiB.
9. **Timings recorded:** restore p50, p99 and max; the maximum burst of a cold 120-sticker set; spill CPU per node with verify and compaction (EU-8); teardown time of 700k hot against 700k cold nodes (CP-19).
10. **Modes:** the full run (merge gate), the 30k-node stress mode in run_all.sh (seconds), the T2 mode, and the sampler-cost mode (S0 gate, until T1 exists).

**Merge gate for Stage 3:** codec, fuzz, mutation, layout and slot tests, T1, T2 and T3-T8 pass.
**Enable gate for Stage 3:** §10.

---

## 10. Rollout, canary and rollback

1. **Stage 0.**
   * Merge (0001 regenerated, 0003 new, server, docs, tests) and deploy.
   * Collect ≥7 days of data.
   * Queries:
     * idle share: `sum(tgbotapi_bot_idle_file_nodes{idle_ge="6h"}) / sum(tgbotapi_bot_tdlib_objects{type="file_node"})`, per bot and for every threshold (10m … 7d);
     * R(T): `sum(rate(tgbotapi_bot_idle_file_node_accesses_total{idle_ge="6h"}[1h]))` and its `max_over_time` over 7 days;
     * uptime: `quantile(0.5, tgbotapi_bot_instance_uptime_seconds)` and `increase(tgbotapi_tdlib_restarts_total[1d])`;
     * small bots: the share of nodes in bots with `file_node < 1000` and `< 20000`;
     * the 194 MiB: `sum by (bot)(tgbotapi_bot_file_registry_bytes)` against 800 MiB and against `tgbotapi_bot_memory_bytes{part="tdlib"}`, plus the FileReferenceManager counts `tgbotapi_bot_tdlib_objects{type=~"file_reference_node|file_source|message_file_source"}`, plus one allocation-stack heap profile of a copy of a big bot;
     * census: kinds, file_reference lengths, busy share.
2. **Stage 1a**, then **Stage 2.** Deploy as binary updates. There is no runtime switch; rollback is the previous binary. Optional: the Stage-2 check-mode canary for ≥7 days.
3. **Stage 3, binary.** Merge with the spill off by default and deploy the binary everywhere. Off means no timer work beyond the epoch tick.
4. **Go/no-go for enabling:**
   * idle share ≥ 0.9 for ≥7 days, evaluated at the smallest measured threshold ≥ the candidate T (D-25);
   * T below the median instance uptime;
   * T1/T2 passed with the measured restore and burst figures.
5. **Canary.** Enable `--tdlib-file-spill-delay-seconds=<T>` on one shard (arch S7: K shards need no code). Without shards, use one process with a subset of bots.
   * Optionally run jemalloc with `MALLOC_CONF=background_thread:true` on the canary.
   * Watch for at least 7 days: `verify_failures_total` and `compaction_failures_total` (must stay 0), restore burst, scheduler-0 lag, `file_spill_work_seconds_total`, `file_node_cold`, `bytes:cold_*`, `ineligible_nodes` by reason, RSS against heap.
6. **Fleet.** Enable shard by shard.
7. **Rollback:**
   * **Stage 3:** remove the flag and restart the process or shard (D-22). The server then sends empty options, so nothing spills. There is no per-bot rollback: a graceful restart of one bot re-sends the process-wide flag. With the optional stat-port switch, spilling stops within one epoch (60 s) without a restart; cold nodes keep working and restore lazily.
   * **Stages 0-2:** previous binary.
   * **Patches:** revert the fork commit and regenerate 0003 with its explicit file list.

---

## 11. Defect register

**Status values:**
* **resolved-spec:** the resolution is specified here; implementation and tests pending.
* **resolved-verified:** resolved and demonstrated by evidence.
* **open-test:** needs a test or measurement before merge.
* **open-data:** needs production data.
* **open-env:** an environment issue outside the repository.
* **n/a:** obsolete (the disk tier).

| ID (aliases) | Sev | Problem | Resolution (§) | Status |
|---|---|---|---|---|
| D1 | critical | Verify via `operator==` accepts lossy records | Exact oracle, decode from final bytes, mutation test (§7.9) | resolved-verified (oracle flags all lossy cases, `rt_out.txt`); impl pending |
| D2 | critical | Compaction liveness unspecified (stale record rollback) | Exact tag + node-id check; restore never compacts (§7.10) | resolved-spec |
| D3 | major | FpIndex rehash invalidates references held across `merge()` | find / insert / assign only, no references (§6.1, §6.3) | resolved-verified (`stages-1-2.diff`, `idx_run.txt`) |
| D4 | critical | Slot destructor deletes cold tags on the GC scheduler | `FileNodeSlot` destructor; `cold_store_` in `destroy_on_scheduler`; T1 close under ASan (§7.2) | resolved-spec |
| D5 | critical | Restore via setters raises flags, sends updateFile, pins ids, duplicates `file_ids_` | Construct, then direct writes; no setters (§7.5.5) | resolved-spec (prototype `parse_node` shows it works) |
| D6 | major | Disk-tier fd lifetime | No disk tier | n/a |
| D7 | major | Unbounded records overflow a block | 1024-byte cap (§7.6) | resolved-spec |
| SE1 (SPEC-2) | major | "All six priorities 0" would never spill remote nodes | Five transfer priorities; carry main prio (§7.6) | resolved-spec |
| SE2 | minor | "hangup touches only active nodes" is wrong | Harmless in RAM; text corrected (§7.6) | resolved-spec |
| SE3 | major | `pmc_changed_flag_` "never cleared" is wrong | Carry `pmc_changed_flag_` and `info_changed_flag_` (§7.5.4) | resolved-spec |
| SE4 | minor | HeapSampler attribution called "exact"; context-less actor | Sweep in FileManager's own timeout; "estimate" (§8.4) | resolved-spec |
| SE5 (crit_tdlib §3) | minor | Dead FileInfo classes block the 8-byte FileIdInfo | `#if 0` + static_assert (§5.1) | resolved-verified |
| COV1 | major | Prototype covered only FromUser getRemoteFile, 4 types | Codec test + T1 over all kinds, FromServer included (§9) | open-test |
| COV2 | critical | C2 cannot represent 5 live photo-source kinds | Kinds 5 and 7 (§7.5.3) | resolved-spec |
| COV3 | minor | file_type packed into 5 bits | static_assert; decoder range check (§7.9, §7.5.5) | resolved-spec |
| TH-1 (crit_tdlib §5) | minor | Restore should check its thread | CHECK `owner_scheduler_` (§7.11) | resolved-spec |
| ST-1 (crit_tdlib §5) | major | Stamping discipline: sweep and sampler must not stamp or restore | Raw slot reads; sampler never writes (§4.3, I5) | resolved-spec |
| FR-1 (crit_tdlib §5) | minor | FileReferenceManager restores nodes | Performance only (§7.12) | resolved-spec |
| GT-1 (crit_tdlib §5) | major | Gate the feature to bots without a FileDb | §7.1 | resolved-spec |
| F1 (crit_tdlib §5) | major | A lost or corrupt record is always fatal | RAM only; verify exact bytes incl. node id; bounds-checked decode; canary per shard (§7.13, §10) | resolved-spec (accepted risk) |
| N1 | critical | C2 loses `file_ids_` order | Ordered vector with main index (§7.5.2) | resolved-spec |
| N2 | major | C2 drops `expected_size_` when size ≠ 0 | 2-bit mode | resolved-spec |
| N3 | critical | C2 lacks 13 node fields; a typical bot node fails | flags, dlstate, frtime, h2 bit 6 | resolved-spec |
| N4 | critical | "#" lost by parse and constructors, so the persistent file_id changes | INVALID_FREF + `delete_file_reference("")` (§7.5.5); forbidden for web | resolved-spec (code verified: FileLocation.h:331-337) |
| N5 | minor | TL drops `ready_size_` of Partial locations | Partials ineligible; oracle not used for them | resolved-spec |
| N6 | major | C2 decoded no node or file ids; no chain anchors | node / main deltas; anchors at k % 16 == 0 (§7.4) | resolved-spec |
| N7 | critical | Prototype's static map keyed by address: leak, wrong file | Not carried over; member store (§7.17) | resolved-spec |
| N8 | critical | Slot move without zeroing causes a double free on vector growth | noexcept zeroing move; test (§7.2) | resolved-spec |
| N9 | major | S0 draft calls `timeout_expired()` from `init_actor` | Arm only (§4.3) | resolved-spec |
| N10 (FI-18, EU-6, S0-10) | major | S0 hit path dereferences `find_file_node` (null or tag when cold) | `is_file_node_from_server_no_access` with CHECK and slot bit (§4.3) | resolved-spec |
| N11 (EU-6) | major | S0 sampler reads cold slots as pointers | `hot()` + cold handling (§7.12) | resolved-spec |
| N12 | major | Thread budget count leaks on close | Unregister in hangup / tear_down; destructor LOG(ERROR) + DCHECK (§7.2) | resolved-spec |
| N13 (D-10) | minor | `upload_pause_` handling undecided | Ineligible; counted | resolved-spec |
| P1 / CP-14 / EU-4 | major | Record order, compaction slack; forecast mixes two synthetic populations | Range 37-64 B; census; dead-bytes metric; compaction at 50% (§7.5.6) | open-data |
| P2 / CP-3 / FI-11 / arch S1 / P-2 | major | Per-instance budget sums to N% of scheduler 0 | Per-thread budget (§7.7) | resolved-spec; constants open-test (T2) |
| P3 / CP-11 | major | Scan frequency undefined | `next_pass_at` (§7.7) | resolved-spec |
| P4 / CP-12 | minor | `min_nodes` = 20000 exempts small bots | 1000 (D-08) | resolved-spec |
| CP-13 | minor | Timers of small instances | Epoch timer only below min_nodes (§7.7) | resolved-spec |
| P5 / CP-18 / EU-10 | major | Restore burst ~0.4-1 ms per event; tail | Burst gauge, alert, T1/T2 gate (§7.11, §9) | open-test |
| P6 / CP-6 / FI-5 / P-3 | major | Options persist in td.binlog; ambiguous off switch | Always send the value or empty; separate stress option (§8.2) | resolved-spec |
| P7 / CP-9 / FI-15 / P-3 | major | Acceptance tests too small; offline bots have 0 file nodes | T1 / T2 (§9); T3 declared a smoke test | open-test |
| P8 / CP-8 / FI-10 | minor | Counters reset; last minute lost | Delta accumulation + final poll (§4.6) | resolved-spec |
| P9 / CP-2 / EU-9 | major | jemalloc claims used non-default decay | `background_thread:true` on the canary; T10 (§8.5) | open-test |
| CP-1 / P-1 | major | Headline forecast not established (194 MiB) | Quote ranges; Stage-0 data (§2.2, §10) | open-data |
| CP-4 | minor | Gate verdicts overstated; disk guard measures share | Disk-only | n/a (text corrected) |
| CP-5 / P-5 | major | Stage 4 unsafe, low payoff | Rejected (arch §4.3) | n/a |
| CP-7 | major | No runtime switch for Stages 1-2 | Exhaustive tests + optional check-mode canary (§6.6) | partially resolved (canary pending) |
| CP-10 / P-4 (EU) | minor | "8.5x rarer restarts" overstated (≈2x) | Text | resolved-spec |
| CP-15 | major | Monitoring gaps (work time, burst, block bytes, out-of-order share, alerts) | §8.3 | resolved-spec |
| CP-16 / FI-13 | major | RSS trigger on glibc frees little | Per-bot limit primary; jemalloc trial (§8.4, §8.5) | partially resolved |
| CP-17 / FI-14 | minor | T longer than uptime gives no benefit | Choose T with the uptime metric (§8.6) | open-data |
| CP-19 | minor | Teardown time change unknown | Measure in T1 | open-test (non-blocking) |
| A20 (arch crit_perf 20) | minor | Spill CPU omitted the sweep | Restores ≈10 µs/s + ≤1% per thread (§7.7) | resolved-spec |
| D21 (arch crit_ops) | minor | jemalloc memory-limit overshoot | T10 | open-test |
| arch S2-S5 | — | Disk-tier rules | Disk rejected | n/a |
| arch S6 | minor | With K shards, process limit = budget/K | Ops note | resolved-spec |
| arch S7 | major | Canary per shard; jemalloc on canary | §10 | resolved-spec |
| IDX-1 (T-EXT) | major | Fingerprint lacked web dc and is_external | Full field list (§6.2) | resolved-verified (`fp_mutations.txt`) |
| IDX-2 | major | Fingerprint not a keyed PRF | SipHash-2-4, per-instance key (§6.1) | resolved-verified |
| IDX-3 | minor | S0 index memory wrong after Stage 2 | §6.5 | resolved-spec |
| IDX-4 | minor | Rehash bound and code size understated | Measured (§6.6) | resolved-verified |
| IDX-5 | minor | Call-site list incomplete | §6.3 | resolved-verified |
| IDX-6 | minor | `as_key` / `as_unique` look reusable but are not | Dedicated `hash_key` | resolved-verified |
| IDX-7 | minor | 128-bit multiply not portable (prototype FileLocationIndex.h:254) | 32-bit fast range (§6.1) | resolved-spec |
| IDX-8 | minor | Shard rehash stall | 256 shards; watch key counts | partially resolved |
| IDX-9 (FI-8) | minor | Pre-existing wrong counters | §4.3 | resolved-spec |
| IDX-10 | minor | 1b dead after Stage 2 | Skip 1b | resolved-spec |
| FI-1 | major | Two patches owning FM.h break regeneration | 0001 drops its hunk; 0003 owns FM.{h,cpp} and FileLocation.h | resolved-verified (E1, E2) |
| FI-2 | minor | Old 0001 applied breaks configure after the update | README instruction | resolved-spec |
| FI-3 | major | A file created by a patch survives the revert step | No new files (D-03) | resolved-spec |
| FI-4 | minor | Cyclic 0001 ↔ 0003 dependency via td_api type | Plain struct | resolved-spec |
| FI-6 | minor | TDLib does not validate x option values | Server validates; FM clamps (§8.2) | resolved-spec |
| FI-7 | major | Draft fails test_docs | METRICS.md rows | resolved-spec |
| FI-9 | minor | `file_node` meaning shifts dashboards | D-11 + docs (three types) | resolved-spec (owner may override) |
| FI-12 | major | Over-aligned blocks / context-less actors escape HeapSampler | Plain malloc; own timeout | resolved-spec |
| FI-16 | minor | Draft lacked runtime evidence | Built and tested | resolved-verified |
| FI-17 / EU-1 | major | src-pr3 server files contain server.diff | Use a clean checkout | open-env |
| EU-2 / SYN-8 | major | build-pr3 is a hybrid; re-verified after the Dec 6 rebuild: the binary contains 16 file-registry strings, libtdcore.a has 0 `getFileRegistryStatistics` symbols, libtdapi.a dates from Dec 5 | Do not use it for verification; rebuild from a clean tree | open-env |
| FI-19 | minor | Fork docs describe the old 0001 | §8.8 | resolved-spec |
| FI-20 | minor | No per-bot canary | Canary per shard; optional filter flag | resolved-spec (decision) |
| FI-21 | minor | Fixed-field TL | Generic TL (§4.4) | resolved-spec |
| FI-22 | minor | Counter series appear late | Export zeros | resolved-spec |
| EU-3 / SYN-3 | minor | 3-4 ms prototype maximum was a side-map rehash; restore must do no O(n) work | Intrusive lists, no growth (I8) | resolved-spec |
| EU-5 | major | S0 lacks a census and file_reference lengths | Census (§4.3) | resolved-spec |
| EU-7 | minor | Draft diffs are against pristine TDLib | Use the split patches (§4.2) | resolved-verified |
| EU-8 | major | Spill CPU with C2 and verify not measured inside TDLib | T1 measures it | open-test |
| EU-11 | minor | Citation errors in the old reports | Corrected here | resolved-spec |
| SPEC-1 | critical | Codec coverage decision | C2+ (§7.5) | resolved-spec |
| SYN-1 | major | README regeneration uses `git diff`, which omits untracked new files | No new files; `add -N` if ever needed (§8.1) | resolved-spec |
| SYN-2 | major | FileManager cannot access private members of `FullRemoteFileLocation`; the prototype used `#define private public` | Public getters; web via kind 7; oracle via `td::serialize` + `get_dc_id().is_external()` for non-web (§7.5.3, §7.9) | resolved-spec |
| SYN-4 | minor | `sizeof(FileNode) == 464` holds only on LP64 libstdc++ | Guarded static_assert, ABI-aware (§7.9) | resolved-spec |
| SYN-5 | critical | `PhotoSizeSource::get_file_type` is UNREACHABLE for FullLegacy, and the photo constructor calls it | FullLegacy → kind 7; decoders validate preconditions and never CHECK (§7.5.3, §7.5.5) | resolved-spec (code verified: PhotoSizeSource.cpp:46-64; FileLocation.h:501-509) |
| SYN-6 | major | Per-instance re-arm every window means 40N wake-ups/s | Re-arm interval scaled by the active count (§7.7) | resolved-spec |
| SYN-7 | minor | Stress mode at 1% budget is too slow for tests | 50% budget in stress (D-13) | resolved-spec |
| SYN-9 | minor | Option name style | `xfile_spill_*`, like `xallowed_update_types` (Client.cpp:18784) | resolved-spec |
| RV-1 (TC-1, IM-1) | critical | Verify never checked the decoded node id; a node_delta / anchor / base_node_id bug passes verify and becomes a LOG(FATAL) at the first restore | Verify checks status, consumed length, node id, FromServer bit, oracle; base_node_id rewritten at every index-0 append; codec tests (§7.9, §7.4, §9) | resolved-spec |
| RV-2 (IM-2) | major | Encode before choosing the block: a record encoded for the old block becomes record 0 of a new block, fails verify twice per rollover, node rejected forever | Target (block, index) fixed before encoding; re-encode as anchor on misfit (D-26, §7.8) | resolved-spec |
| RV-3 (TC-2, IM-3) | critical | Compaction re-points a cold slot with `set_cold`, which CHECKs `v_ == 0` | `repoint_cold()` (§7.2, §7.10) | resolved-spec |
| RV-4 (TC-2, IM-4) | major | Compaction failure paths unspecified (verify fail, too_big, NULL, decode failure) | D-21: keep old record, mark uncompactable, count, alert; NULL stops the slice; decode failure fatal (§7.10, §7.13) | resolved-spec |
| RV-5 (TC-8, IM-5) | major | `ColdBlock&` held across `blocks_` growth: dangling writes, wrong live counts | Index-only addressing, re-fetch, generation assert, reset_block, unlink before free (§7.2, I11) | resolved-spec |
| RV-6 (TC-3, IM-6, PO-1) | critical | No cold-store destructor: every close leaks all blocks, which stay charged to the bot | `~FileNodeColdStore` frees all blocks; non-copyable; T1 LSan + heap baseline (§7.2, §9, I12) | resolved-spec |
| RV-7 (TC-4, IM-7) | major | K=5 decode via `td::unserialize` does not compile | Versioned parser + `fetch_end`, also for K=7 (§7.5.5) | resolved-verified (compiled both variants: `unser.cpp` fails, `unser2.cpp` compiles) |
| RV-8 (TC-5, IM-15) | major | Decoder validations still reach UNREACHABLE / CHECK (file type range, Photo class, other fields) | Validation list before any TDLib call; fuzz test (§7.5.5, §9) | resolved-spec |
| RV-9 (TC-6) | major | No merge-gate test creates FromServer nodes in a real instance | T1 registers FromServer via the Td pointer; hit-path assertions (§9) | resolved-spec; open-test |
| RV-10 (TC-7, IM-15) | minor | Legacy / StickerSetThumbnail routed to kind 7, which cannot represent them (store(Legacy) UNREACHABLE) | Ineligible (`unsupported_source`) before the oracle; text corrected (D-20, §7.5.3) | resolved-spec |
| RV-11 (TC-9) | minor | `~FileManager` CHECK on the budget flag can abort at shutdown | LOG(ERROR) + unregister; DCHECK in debug/T1 (§7.2) | resolved-spec |
| RV-12 (TC-10) | minor | Oracle cannot read the private `FileEncryptionKey::type_` | `td::serialize` + `is_secret()` / `is_secure()`; mutation case (§7.9) | resolved-spec |
| RV-13 (TC-11) | minor | sizeof guard breaks on the old string ABI or debug containers | Guard adds `_GLIBCXX_USE_CXX11_ABI` and `!_GLIBCXX_DEBUG` (§7.9) | resolved-spec |
| RV-14 (TC-12) | minor | `need_load_from_pmc_` citation missed FM.cpp:1999; `assign` lacked the remote-part CHECK | Citation added; CHECK added (§7.5.4, §6.1) | resolved-spec |
| RV-15 (IM-8) | major | No test seam for private FileNode/codec members | `FileManagerTestAccess` friend (D-19, §9) | resolved-spec |
| RV-16 (IM-9) | major | README recipe would drop FileLocation.h when regenerating 0003 | Explicit file lists; patch-ownership test (D-24, §8.1) | resolved-spec |
| RV-17 (IM-10, PO-3) | major | Stress mode cannot spill before the first 60 s epoch; T3 vacuous, T6 slow | Pass start also in slices; first stress timeout at +1 s; T3 smoke; spills > 0 required in T1/T6 (D-13, §7.7, §9) | resolved-spec |
| RV-18 (IM-11) | major | T1 promised offline coverage that is unreachable through public requests | Per-kind creation recipe via public requests and direct public FileManager calls (§9) | resolved-spec; open-test |
| RV-19 (IM-12) | minor | Draft sampler writes `last_access_` | S0-12: idle 0, never write (§4.3) | resolved-spec |
| RV-20 (IM-13) | minor | TL function placed among the types | Types after :9807, function after :15793 (§4.4) | resolved-spec |
| RV-21 (IM-14) | minor | compact.h `dialog` not lossless for all int64 | Defined with a tag-3 raw64 escape (§7.5.1) | resolved-spec |
| RV-22 (IM-16, PO-5) | minor | Per-poll maximum listed as a counter | Gauge, reset per poll (§4.3) | resolved-spec |
| RV-23 (IM-17) | minor | Mutation test claimed to catch new upstream members | Reworded; layout test added (§7.9, §9) | resolved-spec |
| RV-24 (IM-18, PO-12) | minor | Stale references and counts (3510, FM.h:1021-1024, testlib lines, §6.4 order, fix count, 0001 file count, latency_ab allowances, crit_perf §2.4, jemalloc default) | Corrected (FM.cpp:3512-3513; FM.h:1026-1027; testlib.py:170-189; §6.4; 15 fixes; 18 files; max(relative, absolute); §2.2; jemalloc active figures) | resolved-spec |
| RV-25 (IM-19) | minor | `has_spill_work()` undefined | Defined; separate empty and sparse lists (§7.7) | resolved-spec |
| RV-26 (IM-20) | minor | Free-space formula double-counted the header; SAME_REMOTE details open | Absolute data_end formula; SAME_REMOTE rules (§7.4, §7.5.2) | resolved-spec |
| RV-27 (IM-21) | minor | Option sentinels and FileManager clamps unspecified | §8.2 table | resolved-spec |
| RV-28 (IM-22) | minor | Census grouped FullLegacy (kind 7) with kind-5 sources | Census classes match the kind classifier (§4.3) | resolved-spec |
| RV-29 (IM-23) | minor | `bytes:file_ids` wrong from Stage 1a; two meaning changes undocumented | Formula moved to §5.1; D-11 lists three types | resolved-spec |
| RV-30 (IM-24) | minor | run_all.sh target list and ASan recipe missing | §9 | resolved-spec |
| RV-31 (PO-2) | major | Stage-0 sampler blocks scheduler 0 for 1.1-3.6 ms per poll | D-18: 256 samples per epoch tick, 16-tick ring; cost gate (§4.3, §4.8) | resolved-spec; open-test (gate) |
| RV-32 (PO-4) | minor | Census undefined for cold slots | Exact cold census counters; sampler never decodes (§7.12) | resolved-spec |
| RV-33 (PO-5) | minor | Reject counters per pass; integer-µs truncation | Ineligibility gauges per pass; event counters; double-second accumulation (D-23, §8.3, §7.11) | resolved-spec |
| RV-34 (PO-6) | minor | Time checks every 8 records / 256 slots allow ≈90 µs slices | Check after every record and every 64 slots; idle check first (§7.6, §7.7) | resolved-spec |
| RV-35 (PO-7) | minor | Stage-0 thresholds do not cover sub-hour T | 10-min and 30-min thresholds (D-25) | resolved-spec |
| RV-36 (PO-8) | minor | RSS may rise when the cold store is built (prototype +49 MiB) | Documented; T1 measures and gates (§8.4, §9) | open-test |
| RV-37 (PO-9) | minor | Zero gauges omitted, series disappear | Full gauge set emitted; server exports 0 (S0-15) | resolved-spec |
| RV-38 (PO-10) | minor | No runtime kill switch; "per-bot rollback" unreachable | Rollback = process restart; optional stat-port switch (D-22) | resolved-spec (owner decision on the switch) |
| RV-39 (PO-11) | minor | T2 resources and duration unspecified | 10 × 300k nodes, fixed 5-min window (§9) | resolved-spec |

---

## 12. Open questions

### 12.1 Blocking implementation
None. Every decision the reports left open is made in §1.4. The following owner decisions have defaults and can be changed later without redesign:
* the meanings of `file_node`, `file_id` and `remote_file_location` (D-11);
* census cardinality per bot or aggregated;
* `#if 0` against deletion (D-12);
* a per-bot enable flag;
* a stat-port kill switch (D-22);
* jemalloc in Docker.

### 12.2 Blocking the merge of Stage 3 (settled by tests)
1. **C2+ restore latency inside TDLib and the per-event burst** (cold `getStickerSet` of 120-400 stickers). Target: ≤1 ms per event. Settle with T1, and a microbenchmark in a real FileManager.
2. **Spill CPU per node with verify and compaction** (EU-8). Settle with T1; it feeds the drain-time estimate.
3. **Budget constants pass with 10 large instances.** Settle with T2 (p99 +0.5 ms, p99.9 +1 ms).
4. **Codec completeness and robustness.** The randomized codec test, the fuzz test, the mutation and layout tests pass, and `verify_failures` = 0 and `compaction_failures` = 0 in T1, FromServer nodes included.
5. **No leak at close and bounded RSS growth.** T1 under LSan and the heap-baseline and RSS checks.

### 12.3 Blocking production enablement (settled by data)

| Question | How to settle |
|---|---|
| Idle share at T ≥ 0.9? | Stage-0 queries (§10) for ≥7 days, at the smallest measured threshold ≥ T |
| R(T)? (tunes T only: even 1,000/s costs 0.1-0.2% of scheduler 0, est.) | `rate(tgbotapi_bot_idle_file_node_accesses_total{idle_ge=...}[1h])` |
| Do instances live longer than T? | `tgbotapi_bot_instance_uptime_seconds`, restart counters |
| Does RSS fall on the production allocator? | Canary with glibc and with jemalloc `background_thread:true`; T10 |

### 12.4 Non-blocking (refine the forecast or tuning)
* **Where the 194 MiB lives.** Stage-0 bytes against 800 MiB; FileReferenceManager counts; one heap profile.
* **Real record size.** Census; `bytes:cold_records / file_node_cold` on the canary.
* **Share of idle nodes that stay ineligible.** Census `busy`; `ineligible_nodes` gauges.
* **Can T6 create idle file nodes through sendDocument by file id,** or does the pending send keep them busy? Read the MessagesManager send path, or try it in T6. If no Bot API request can create an idle node offline, T6 keeps only the restart-with-cold-nodes part through T1, and the in-server spill is covered by the canary.
* **Teardown time with a large cold store.** T1: close 700k hot against 700k cold.
* **Largest key count per instance** (Stage 2 shard bits). Stage-0 counts; act above ~4M keys.
* **A canonical `remote_name` mode** (D-17). Census `census_bytes:remote_name`.
* **Is the evidence tree's td bit-identical to bc9c263?** It is consistent (version, md5 of FileManager.cpp, the submodule pin). Moot when building from a clean checkout.
* **Should Stage 1a be proposed upstream?** Optional.
* **Abnormal teardown paths.** Whether every abnormal shutdown runs `FileManager::tear_down` before `~FileManager` was not verified. The destructor's LOG(ERROR) path (RV-11) makes this non-fatal.
* **Exact count of remote-location CHECKs outside files/.** Not classified one by one (my grep finds 44 lines matching `CHECK(.*remote_location`); the conclusion "a lost record cannot be replaced by a placeholder" does not depend on the number.
* **LSan suppressions for TDLib globals** in the ASan T1 run: not tried.
* **Whether parse bounds thumbnail types to 0..255.** Not verified. The encoder range-checks and falls back to kind 7, so it is irrelevant for correctness.

---

## 13. Readiness verdict per stage, and the order of work

| Stage | Verdict | Reason |
|---|---|---|
| Stage 0 | **ready with caveats** | Draft built and tested (restart_test 18/18). Apply the 15 fixes of §4.7, the accessor API and the census. The bounded sampler (D-18) replaces a measured 1.1-3.6 ms block and must pass the §4.8 cost gate before merge |
| Stage 1a | **ready** | Draft hunks compile with 0 warnings; in-situ run identical; -21.9 MiB. Move the `bytes:file_ids` formula change here |
| Stage 1b | skipped | Dead code after Stage 2 |
| Stage 2 | **ready with caveats** | Draft run identical, -142 MiB (est.). Before merge: move the header into FM.h/FM.cpp (D-03), replace the 128-bit multiply (IDX-7), add `assign`'s remote-part CHECK, `file-index-test` in CMake and run_all.sh, regenerate 0003 with the explicit file list including FileLocation.h (D-24), and do a full build with the real layout. Optional check-mode canary |
| Stage 3, implementation | **ready with caveats** | Everything is specified, including the code sites, the record format, block selection, compaction, ownership, failure paths and the test seam. New code: codec, cold store, sweep. Merge only after the codec, fuzz, mutation, layout and slot tests, T1 (with FromServer nodes, LSan, heap and RSS checks), T2 and T3-T8 |
| Stage 3, production | **blocked until data** | ≥7 days of Stage-0 data (idle share, T against uptime), canary with verify_failures = 0 and compaction_failures = 0 |
| Stage 4 (disk) | **rejected** | arch §4.3 |
| Fork integration | **ready** | Patch split verified with real CMake, the README recipe and TDLib 1.8.71; explicit file lists and the ownership test added; options, metrics, accounting and close paths specified |

**Order of work:**
1. Start from a clean checkout. Do not use the research trees (EU-1, EU-2, SYN-8).
2. **Commit A, Stage 0:**
   * new 0001 (no FM.h hunk, generic TL with the function after `---functions---`);
   * new 0003 (draft + fixes + accessors + census + epoch-tick sampling + `FileManagerTestAccess` friend);
   * README with explicit patch file lists and the ownership test;
   * server callback, metrics, final poll;
   * METRICS.md and the other docs;
   * restart_test asserts and the sampler cost gate.

   Deploy and start the 7-day data collection.
3. **Commit B, Stage 1a** (0003 regenerated; `bytes:file_ids` formula). Deploy.
4. **Commit C, Stage 2:** 0003 regenerated with the explicit list including FileLocation.h; `file-index-test`. Deploy; optional check-mode canary.
5. **Commit D, Stage 3:**
   * code in 0003;
   * options in the server and Docker;
   * metrics;
   * `file-spill-test` (codec, fuzz, mutation, layout, T1 and T2 modes);
   * restart_test additions;
   * docs.

   Deploy with the spill off.
6. Enable on a canary shard when the go/no-go holds (§10); then roll out to the fleet.

---

## 14. Evidence index (`docs/file-registry-spill/evidence/`)

Grouped by origin. File names are stable; the subdirectory names are a suggestion.

**reports/**

| File | Proves |
|---|---|
| spill design.md (also design.json) | Original design: stages, hook, budgets, the case against disk |
| crit_tdlib.md | D1-D7, specification errors, coverage limits, threading and stamping rules |
| crit_perf.md | Re-derived savings (80-110 MiB), RSS, budget (§2.2 block-length table), scan frequency, rollout gaps |
| research_feasibility.md, research_memory.md, research_compression.md, research_io.md, research_latency.md | The five research labels behind every number |
| arch design.md, disk.md, crit_ops.md, crit_perf.md | S1-S7, the disk verdict (§4.3), D21, defect 20 |
| baseline.md, multiprocess.md, multithread.md | Architecture context (optional) |

**proto/** (feasibility prototype)

| File | Proves |
|---|---|
| prototype.diff, spill_proto.inc, make_patched.py, driver.cpp | Hook placement; a TL record that is lossless except for "#"; harness pattern for T1 (direct Td actor) |
| run_300k_final.txt, run_300k.txt, run_300k_rss.txt, run_300k_file_shuffled.txt | 300k spilled and restored, 150k merges, 0 mismatches; restore p50 / p99; RSS after trim |
| callers_outside_files.txt, churn-FileManager.cpp.diff, churn-FileManager.h.diff | Synchronous call fan-out; upstream churn bc9c263 → 1.8.71 |
| bench/results.txt, node_bench.cpp, index_bench.cpp, sizes/results.txt, sizes.cpp, sizes2.cpp | Node size and tail padding; index cost |

**memory/**

| File | Proves |
|---|---|
| fm_mem.cpp, flags.sh, trimlock.cpp, offsets.cpp | The memory model and build flags |
| runs/default.txt (and the other runs) | The 606.2 MiB breakdown; RSS +0.0 after free; trim 2.3 MiB / 282 ms; reuse |
| runs/trimlock.txt | malloc_trim stalls 136.9 / 380.2 ms |
| runs/jemalloc_*.txt | jemalloc with decay 0 |

**compression/**

| File | Proves |
|---|---|
| compact.h, rec.h | The C2 codec (base of C2+; its `put_dialog` lacks the escape tag) and its synthetic record model |
| gen.cpp, bench.cpp, bench2.cpp, encspeed.cpp, tdser.cpp, run_bench*.sh, flags.sh | Benchmarks (regenerate the .bin data with `gen`) |
| runs/ (bench2_c2_mixed_seq.md, c2_media_seq.md, c2_mixed_shuf.md, budget_mixed.md, encspeed_mixed.txt, main_mixed_seq.md) | 35.2 / 38.7 / 63.4 B per record; decode latencies; encode speed |

**index-bench/** (design)

| File | Proves |
|---|---|
| idx_bench.cpp, idx_bench_run2.txt, idx_bench_run3.txt | FpIndex 22.1-22.4 B/key vs std::map 208 |

**latency/**

| File | Proves |
|---|---|
| ab/summary.md (optional ab/*.txt) | Latency gate verdicts for injected stalls |
| bench/restore_bench.cpp, run1.txt | Restore tail p99.9 15-16 µs |
| bench/scan_bench.cpp, scan_run1.txt | Scan cost 6.0-7.7 ms per 700k nodes; stamp 9 ns |

**critique-measurements/**

| File | Proves |
|---|---|
| eqcheck.cpp, eqcheck.txt | `operator==` true while `serialize()` differs (D1); 10 PhotoSizeSource types; FileType::Size = 28 |
| partial_0.1.md, partial_0.3.md, bench2p.cpp | 39.2 / 46.9 B per record when out of order |
| tick.cpp, tick_out.txt | Timer cost of 100 / 1000 actors |
| je_default.txt, je_decay0.txt, decay.cpp, decay_out.txt | jemalloc: 0 MiB idle by default, ≈31% within 20 s when active; background_thread returns ≈52% in 10 s |

**stage0-draft/**

| File | Proves |
|---|---|
| p0003.diff, p0001-new-parts.diff, server.diff | The Stage-0 draft (against pristine bc9c263), including the 4096-slot sampler that writes `last_access_` |

**spillspec-core-stage3/**

| File | Proves |
|---|---|
| rt.cpp, proto_record.inc, bench_verify.inc | Round-trip harness on real FileNodes; oracle reference implementation (uses private access; port with public forms) |
| rt_out.txt | FileNode layout (464 B, contiguous members); C2 losses (L06-L10 unrepresentable; L15-L22 diffs); prototype "#" loss; persistent id changes |
| bench_out.txt | Oracle cost 101-106 ns; TL store + parse + construct 215-272 ns |

**spillspec-index-stages-1-2/**

| File | Proves |
|---|---|
| stages-1-2.diff, clean/b/td/telegram/files/FileLocationIndex.h | Draft Stage 1a + 2 patch (move the header into FM.h/FM.cpp per D-03; replace the `__int128` at :254) |
| fp_diff.cpp, fp_diff_prod.cpp, fp_diff.txt, fp_diff_prod.txt, fp_mutations.txt | Exact equivalence; 5 mutations detected |
| fp_bench.cpp, fp_bench_run1.txt, fp_bench_run2.txt, key_cost.cpp, key_cost.txt | FpIndex and FileIdInfo costs; SipHash known-answer test; fingerprint cost 17-92 ns |
| grow_bench.cpp, grow_bench.txt, grow_bench10.txt, small_mem.cpp, small_mem.txt, layout.cpp, layout.txt | Rehash stalls; small-instance memory; layouts |
| idx_driver.cpp, idx_run.txt, make_idx.py, run300k_base.txt, run300k_s12.txt, heap_compare.txt, base_run.txt, s12_run.txt | In-situ runs: identical output, -72 MiB, -14 to -19% wall time; check-mode prototype; counter bugs |

**spillspec-fork-integration/**

| File | Proves |
|---|---|
| patchsplit/0001-new.patch, patchsplit/0003-file-registry.patch (and the `upgrade/`, `newfile/`, `neg/` experiment scripts) | The patch split; apply / skip / regeneration; the two traps |
| s0-configure.log, s0-configure2.log, s0-build.log, s0-container.log, s0-metrics.log, s0-restart.log, s0_metrics_check.py | Draft builds and passes; restart_test 18/18; metrics end to end |
| docscheck/ (not kept: a copy of the repository with the draft applied) | test_docs fails on the 3 undocumented draft metrics; recorded in `reports/followup/fork-integration.md` (E5) |

**spillspec-evidence-unknowns/**

| File | Proves |
|---|---|
| keep_list.txt | Minimal keep list (~0.96 MB) |
| proto/build_and_run.sh, proto/run.log | Prototype rebuilt and re-run on today's tree: 0 mismatches; p50 0.95 µs; RSS +49.4 MiB after spill with the RAM arena |
| proto_erase/erase_timing.diff, proto_erase/run.log | The 3-4 ms maximum is a FlatHashMap rehash; restore max 39-139 µs without it |

**spillspec-critics/** (review of version 1)

| File | Proves |
|---|---|
| critic-performance-ops/sampler_cost.cpp, run700k.txt, run100k.txt | Draft sampler blocks 1.07-1.42 ms p50, max 3.59 ms per poll; `getMemoryObjectCounts` 0.04 ms |
| critic-implementability/unser.cpp, unser2.cpp; critic-tdlib-correctness/t_unser.cpp | `td::unserialize(PhotoSizeSource)` does not compile; the versioned parser does (re-checked in the revise run) |

**Do not keep:** io/data (4.7 GB), the compression `.bin` files, binaries and object files.

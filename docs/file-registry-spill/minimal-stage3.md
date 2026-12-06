# Stage 3 without index compression: savings and minimal implementation

Status: final version, label "revise". This document combines three analyses (savings-measured, design-tl-minimal, design-compact-minimal), a synthesis, and two critic rounds (critic-correctness, critic-numbers-effort). Every critic finding was checked against the code in src-pr3 (td bc9c263 + 0001 + 0002, plus the server) or against measurements. The fixes were applied to a production-shaped copy of FileManager.h, FileManager.cpp and Requests.cpp (`revise.diff`, E18), compiled with the TDLib warning flags, and run inside a real TDLib instance (E19). Nothing in the repository was modified.

It is meant to be stored next to the spec as `docs/file-registry-spill/minimal-stage3.md`. Paths under `evidence/` are relative to `docs/file-registry-spill/`. All other evidence is in the scratch directories listed in §12.

Every number is marked "measured" with an evidence id (E1…E27, §12) or "(est.)". "Encoder model" means the record size was measured from real nodes but the codec has no decoder, so losslessness was not tested. Only M's codec (E11, E19, E22) and design-compact's C1 codec (E13) were round-trip tested.

---

## 0. Short answers

### Q1: what saving does Stage 3 alone (no Stage 2) give?

Reference workload: 700,056 live nodes. The registry is 606.2 MiB today (measured, E24).

| Variant | Store cost per record | Registry at 95% cold | Saving | Evidence |
|---|---:|---:|---:|---|
| **Recommended M: exact TL dump, one malloc per cold node** | 145.9 B | **306.8 MiB** | **299.4 MiB (49.4%)** | measured E1; codec round-trip tested (E11, E19) |
| Best compact option: standalone C1 record, literal names | 105.3 B | 281.0 MiB | 325.2 MiB (53.6%) | measured E9 (encoder model) |
| The spec's C2+ codec in 4 KiB blocks, fresh packing | 68.2 B | 257.5 MiB | 348.7 MiB (57.5%) | measured E9 (encoder model) |

* **At 80% cold** the three variants leave 354.0 / 332.3 / 314.0 MiB (measured, E1, E9).
* **Stage 1a** removes another 21.9 MiB in every variant (measured, E3, E9).
* **What stays resident.** About 193 MiB of maps, FileIdInfo and slots remains in every variant (E24 component rows). That is why Stage 3 alone cannot get near the full plan's ≈94 MiB (est.).
* **Inside TDLib** the production-shaped M frees **453.5 B per cold file**: 67.0 MiB of the 155.9 MiB that 155,000 files occupy (measured, E19). The answers are identical with and without spilling.
* **Production** (about 800 MiB): M leaves **316-501 MiB** at 95% cold (est.). Where the unexplained 194 MiB lives decides that range more than the codec does.
* **RSS on glibc:**
  * At runtime RSS does not change. Measured in TDLib: +1.3 MiB during the spill against +1.2 MiB in the control run (E19).
  * After the restart that deployment needs anyway, the registry's share of RSS is about 297 MiB lower: 316.6 MiB against 613.5 MiB in an allocation emulation without verify (measured, E2).

### Q2: what is the minimal code?

| Part | Lines | Kind |
|---|---:|---|
| TDLib production | **548** (528 non-blank, 519 non-blank non-comment): FileManager.h +99, FileManager.cpp +442, Requests.cpp +7 | measured in `revise.diff` (E18). FileManager.cpp, Requests.cpp and Td.cpp compile with 0 warnings. Ran inside TDLib (E19) |
| Server | ≈22 | est. |
| Docs | ≈60-100 | est. |
| Tests | ≈1,350-1,500, including a ≈120-150-line multi-instance lag bench (T2-lite) | est. |
| **Total** | **≈2,000-2,150** | est. |

* **Against the full spec.** The spec plans 900-1,250 production lines for Stage 3 (≈1,400 by design-compact's component estimate) and ≈150 server lines. M is 44-61% of the spec's production code and ≈15% of its server code.
* **Tests do not shrink.** The codec, slot, driver and lag tests are needed in any design. M removes the block, chain and compaction tests, but its test total is about the size of the spec's ≈1,250-line estimate.
* **No known critical problem remains.** The 22 critic findings were resolved (§13). Four of the fixes change runtime behaviour, and each is measured:
  * **Wake-up storm.** 1,000 starved instances waking every second cost 1.35-1.60% of a core (E20, E27). The backoff cap is now 16 s with jitter: 0.16% (measured, E20).
  * **Latent crash.** `can_spill` could hit an UNREACHABLE for a non-web location of type None (measured abort, E22). A type guard makes such a node ineligible (measured, E22).
  * **Unbounded record time.** One spill took up to 4.1 ms (measured, E22). A 16 KiB record cap now bounds it.
  * **Guard elided by the compiler.** The fastbin guard written as a malloc/free pair through a plain pointer is removed by GCC 13 at -O3 (measured, E18 `elision_check.txt`). It must use a volatile thread-local, and it now runs inside the slice deadline.
* **Restore bursts are measured, not a defect.** A cold set of 120 stickers (240 files) adds 0.2-0.5 ms to one Td event; 400 stickers (800 files) add 1.0-1.4 ms (measured, E19). Watch scheduler-0 lag on the canary (§8).

---

## 1. Where the analyses and critics disagreed, and how it was settled

| Topic | Claims | Settled by | Result |
|---|---|---|---|
| Size of a "TL record" | savings-measured: 210.3 B chunk → 347.6 MiB. design-tl: 147 B → ≈307 MiB. design-compact: ≈176 B → ≈326 MiB (est.) | savings-measured used the prototype's `store_node`, which always writes download state and padding. design-tl's codec, with presence flags, was ported into the same harness (ss2) | **145.9 B chunk, 306.8 MiB at 95%** (measured, E1). The harness reproduces 347.6 and 281.0 MiB exactly (E6) |
| The spec's C2+ size (37-49 B) | Spec §1.3/§7.5.6 | `PhotoSizeSource::get_unique_name` produces `<id>_<type>.jpg` (PhotoSize.cpp:130-131). D-17 keeps remote_name literal | **As specified: 68.2 B, 257.5 MiB** (measured, E9). Even canonical names leave 243.4 MiB. The spec's ≈236 MiB needs ≈35-B records (`const35` gives 238.3, E9) |
| Production line counts | synthesis: ≈520 (499 measured + ≈22 est.). critic-numbers: 535-545 | The fixes were implemented and counted | **548 lines including blanks / 528 non-blank / 519 non-blank non-comment** (measured, E18). Net +42 over design-tl's 499 (+64 −22, E18 `revise_vs_minimal.diff`) |
| Budget registration and wake-up cost | synthesis: 1.58 µs per wake-up, so 1,000 bots ≈0.16%. critic-numbers: that is the dense row; the sparse case costs 1.09-1.35% | `evidence/critique-measurements/tick_out.txt` rows re-read; reruns with 1 s and 16 s periods | 1,000 actors at 1 s: **1.35-1.60%** of a core (measured, E27, E20). **The critic is right.** Fix: backoff cap 16 s with ≤25% jitter → 1,000 / 3,000 / 10,000 starved instances cost **0.16 / 0.22 / 0.52%** (measured on an idle scheduler, E20). Registration remains unnecessary |
| glibc fastbin stall | design-compact: 42-67 ms. synthesis: 141 ms; guard = per-instance held `malloc(4096)`. critic-numbers: per-instance memory; worst case of a quiet arena; guard outside the deadline | Guard variants measured (E7, E21); codegen checked (E18) | No guard: the first later `malloc(4096)` takes 121-141 ms in a harness with a quiet arena (measured, E7, E21). A 1024-B guard is useless (tcache serves it). **Final guard:** at the start of every slice, inside the deadline, `spill_probe = malloc(4096); free(spill_probe);` through a `TD_THREAD_LOCAL void *volatile`. Measured cost: 8.4 µs mean and 76.6 µs max per slice of ≈330 spills; later malloc 1.6 µs (E21). No per-instance memory. **Without `volatile`, GCC 13 -O3 removes the pair** (E18) |
| Overshoot carry (critic-correctness, optional) | Carry a slice's overshoot into the next window | Implemented and run in TDLib | **Rejected.** The pass starved: 4 of 31,000 nodes spilled at 30k, and 26,760 of 155,000 at 150k with none in the following 60 s (measured, E23). Slice time is wall-clock, so one-time costs and preemption become a debt that is repaid only on attempts, which back off to 16 s. Overshoot stays forgiven; the record cap and a clock check after every spill bound it |
| Eligibility condition 6 (request maps) | design-compact checks it; design-tl does not | FM.h:836-868: the maps are keyed by FileId. Every node access goes through `get_file_node_raw` (only caller `FileNodePtr::get_unsafe`, FM.cpp:570-573) | Not needed. A node referenced by a request restores on first access |
| Production shape run in TDLib | critics: only a side-table variant ran (E12) | FileManager.cpp, Td.cpp (which allocates the larger FileManager, 832 → 984 B) and Requests.cpp recompiled against the revised header and swapped into a copy of libtdcore.a | **Ran:** identical RESULT digests with and without spilling at 30k and 150k files; register_local nodes included; 0 verify failures in 670,001 spills and 515,001 restores; no leak at close (measured, E19) |
| Restore bursts | synthesis: 0.2-0.8 ms per 120-400 stickers. critics: 2-3 files per sticker | Measured in the driver: 240 and 800 `get_file_object` calls in one Td event, cold and hot | Cold 0.31-0.75 ms against hot 0.13-0.36 ms for 240 files; cold 1.54-2.17 ms against hot 0.53-0.82 ms for 800. The extra cost is **0.18-0.52 ms and 1.01-1.42 ms** (measured, E19) |
| Stage 1a cost | 140 / ≈60 / ≈20 lines | stages-1-2.diff | ≈140 lines for the pointer-stable draft (E15). The 20-line variant is safe only while no `FileIdInfo*` is held across `next_file_id` (spec §5.1) |

---

## 2. Q1: savings

### 2.1 Reference workload (glibc used heap; baseline 606.2 MiB)

Method: real FileNode objects are built as in fm_mem, and cold nodes are processed in ascending id. Each node is freed right after its record is committed. This is an emulation of the spill without verify (E8, E9).

| Variant (Stage 3 alone) | Record cost | 80% cold | 90% cold | 95% cold | 95% + Stage 1a | Evidence |
|---|---:|---:|---:|---:|---:|---|
| **M: TL dump, one malloc per record** | 145.9 B | 354.0 (−252.2, 41.6%) | 322.5 (−283.7) | **306.8 (−299.4, 49.4%)** | 284.8 (−321.4) | measured E1, E3 |
| M + id-prefixed remote_name (encoder model) | 132.9 B | 347.1 | 314.7 | 298.5 (−307.7) | ≈276.6 (est.) | measured E5 |
| **C1 standalone, literal names, one malloc each** (encoder model) | 105.3 B | 332.3 (−273.9) | 298.1 (−308.2) | **281.0 (−325.2, 53.6%)** | 259.1 (−347.1) | measured E9 |
| C1 + id-prefixed names (encoder model) | 88.2 B | 323.2 (−283.0) | 287.8 (−318.4) | 270.1 (−336.1, 55.4%) | ≈248.2 (est.) | measured E4 |
| **C2+ v1 in 4 KiB blocks**, fresh ascending packing (encoder model) | 68.2 B | 314.0 (−292.2) | 276.4 (−329.8) | **257.5 (−348.7, 57.5%)** | 235.5 (−370.7) | measured E9 |
| C2+ with canonical names (rejected by D-17) | 46.0 B | 302.1 | 263.0 | 243.4 (−362.8) | — | measured E9 |
| Prototype whole-node TL record (reference) | 210.3 B | 388.4 | 361.2 | 347.6 (−258.6) | 325.6 | measured E9 |

**Measured inside TDLib (production-shaped M, E19).** The driver population is mixed: FromUser, FromServer, `#url#`, local-only, and local merged into FromServer.
* 155,000 files occupy +155.9 MiB. Spilling all of them frees 67.0 MiB, i.e. 453.5 B per file, with records averaging 104.1 B.
* At 30k files: 491.4 B per file.
* The harness value for the reference population is 472.2 B per node (E1).

**Against the full plan (95% cold):**

| Codec | 1a+3 | 2+3 (est.) | 1a+2+3 (est.) |
|---|---:|---:|---:|
| C2+ | 235.5 (measured) | ≈115.5 | ≈94 |
| C1 literal | 259.1 (measured) | ≈139 | ≈117 |
| M | 284.8 (measured) | ≈165 | ≈143 |

* The 2+3 columns subtract the spec's −142 MiB for Stage 2. The spec's own range for 1a+2+3 is ≈72-110.
* Share of the full plan's ≈512 MiB that Stage 3 alone delivers: M 58%, C1 64%, C2+ blocks 68%.

**Notes:**
* The block numbers assume fresh packing.
  * With restores, dead records add 0 to +100% of the live record bytes until compaction runs (est.).
  * In fully shuffled order C2+ costs 96.8 B per record (measured, E9).
  * Per-record malloc has no dead bytes and does not depend on order.
* Choosing the oldest nodes instead of random ones changes nothing: 257.0 / 281.0 MiB (measured, E9).

**What a cold file still costs.** About 288.9 B stays resident (measured component rows, E9):

| Resident item | B |
|---|---:|
| Slot | 9.2 |
| FileIdInfo chunk plus pointer | ≈41 |
| Remote map node plus file_reference key copy | 208.0 |
| Local-map share | 30.3 |

| Variant | Record | Total per cold file |
|---|---:|---:|
| M | 145.9 | 434.8 |
| C1 literal | 105.3 | 394.2 |
| C2+ blocks | 68.2 | 357.1 |
| Hot file, for comparison | — | 907 |

The record is only 19-34% of a cold file's cost; the remote map entry is the largest item. That is why Stage 2, not a better codec, is the next big lever.

### 2.2 Production (800 MiB reported; 193.8 MiB unexplained)

Scaling method of savings-measured (E9 Table C) applied to the measured registries. All values (est.); each cell is the registry in MiB, with the saving in brackets.

| Variant, cold share | (ii) more nodes ×1.320 | (iii) 194 MiB untouched | (i-a) 194 MiB node-owned slack, freed | (i-b) 194 MiB literal strings carried in records |
|---|---|---|---|---|
| M, 95% | 405 (−395) | 501 (−299) | 316 (−484) | 482 (−318) |
| M, 80% | 467 (−333) | 548 (−252) | 393 (−407) | 532 (−268) |
| C1 literal, 95% | 371 (−429) | 475 (−325) | 291 (−509) | 456 (−344) |
| C1 id-prefix, 95% | 357 (−443) | 464 (−336) | 280 (−520) | 445 (−355) |
| C2+ blocks, 95% | 340 (−460) | 451 (−349) | 267 (−533) | 433 (−367) |
| C2+ blocks, 80% | 414 (−386) | 508 (−292) | 353 (−447) | 492 (−308) |

critic-numbers recomputed all cells within 1 MiB. What decides the outcome, in order:
1. Where the 194 MiB lives.
2. The idle and eligible share at T.
3. The real record size (file_reference, name and path lengths).
4. Whether 700,056 counts nodes or slots (`file_node` counts slots, Requests.cpp:3005).

### 2.3 RSS (the heap shrinks; when RSS drops)

**glibc while spilling at runtime.**
* **Measured inside TDLib** (E19, 150k files): RSS 249.8 → 251.1 MiB across the spill, against 249.7 → 250.9 MiB in the control run. At 30k: 71.6 → 71.6 MiB. **RSS neither falls nor rises.**
* The harness agrees: +0.0 MiB (measured, E1). Records are carved from the freed node holes, and later growth reuses the freed heap: 35k new hot nodes add +0.3 MiB (E1).
* The block store instead adds **+42.6 MiB** (measured, E9), because 4 KiB chunks do not fit the holes of at most ≈600 B between resident index allocations.
* Restoring everything after a full spill raised RSS by 5.5 MiB more than control at 150k, about 37 B per restored node (measured, E19). Real restores touch a small fraction of nodes.
* `malloc_trim(0)` takes 315-380 ms and returns 0.5-1.2 MiB (measured, E1, E3). Other threads stall 137-380 ms meanwhile (E24 `trimlock.txt`). **Never trim.**

**glibc after a restart.** Deployment needs a restart anyway: a new binary, and the flag is read at instance start (D-22). The registry then grows while old nodes spill, so RSS follows the smaller live heap. RSS plateau at 95% cold, newest 5% hot, in an allocation emulation without verify:

| Variant | RSS plateau |
|---|---:|
| M | 316.6 MiB |
| M + id-prefix | 308.0 MiB |
| C1 literal | 290.6 MiB |
| C1 id-prefix | 279.6 MiB |
| C2+ blocks | 267.4 MiB |
| Baseline | 613.5 MiB |

Measured, E2, E4, E5, E9. These are levels of the harness process; for production, read them as "the registry share of RSS is ≈297 MiB lower with M".
* Caveat: nothing spills until T after a restart, so RSS peaks at the heap reached at time T and stays at that level. If most nodes appear within the first T, the plateau is higher (est.).
* Verify temporaries are served by tcache (consol2 emulates them, E7). The T1-lite VmRSS record (§7) confirms the runtime part in TDLib.

**jemalloc.** It returns about 54% of the freed heap at runtime with `background_thread:true` (measured, E9 je_*). After a restart it gives no benefit over glibc (259.7 / 279.7 MiB). Not needed, and the Docker image is glibc-only.

**Memory limits.**
* The per-bot heap metric (HeapSampler) falls at once, by ≈450-490 B per spilled node (measured, E19). `--tdlib-restart-bot-memory-limit-mib` therefore sees the effect immediately.
* `--tdlib-restart-memory-limit-mib` (RSS) sees it only through the lower plateau after a restart.

---

## 3. Q2: recommended minimal design M

### 3.1 Overview

* **Record.** `uint32 length` followed by a TL dump of the node:
  * one int32 flags word: 13 presence bits, each depending only on its own member, plus the 10 node bools;
  * TDLib's own `store()` for the FullLocal, FullRemote and FullGenerate locations;
  * the remaining members as TL scalars at full width.

  Decoding uses TDLib's own `parse()` through `log_event::WithVersion<TlParser>` at `Version::Next - 1`, then `fetch_end`. Records larger than 16 KiB are not made.
* **Storage.** One `malloc` per record, pointed to by a tagged `FileNodeSlot` (bit 0 = 1).
* **Verify-on-spill.** Decode the malloc'ed bytes, re-dump the decoded node and compare byte for byte. The node is freed only on success.
* **Restore.** Only in `get_file_node_raw`: decode, construct, write members directly, free the record.
* **Spill.** Only in a new actor timer, `FileManager::timeout_expired`, under a thread-local 1% budget: 250 µs per 25 ms window. Starved instances back off up to 16 s with jitter.
* **Flag off.** When the option is empty at instance start, no timer is armed. The only remaining changes are a 4-B `last_access_` store on each node access and a tag test in `get_file_node_raw`.
* **No** blocks, compaction, chains, FromServer bit, Stage 0, census, generic statistics TL, `min_nodes`, stress option, budget registration or overshoot carry.

### 3.2 Components, code sites and line counts

All counts are measured in `revise.diff` (E18), lines added including blanks. Baseline line numbers refer to src-pr3.

| # | Component | Code site | Lines |
|---|---|---|---:|
| 1 | `uint32 last_access_` in FileNode's 4-B tail padding (sizeof stays 464; offset 460, critic-correctness `layout2.cpp`) | FM.h:197-198 | 2 |
| 2 | Guarded static_asserts (RV-13/SYN-4 guard `__GLIBCXX__ && (x86_64 \|\| aarch64) && _GLIBCXX_USE_CXX11_ABI && !_GLIBCXX_DEBUG`) for FileNode 464, FullRemoteFileLocation 112, PhotoSizeSource 40, DcId 8, FullLocalFileLocation 48 and FullGenerateFileLocation 72. The build confirms the sizes | FM.cpp anonymous namespace | 6 (of the 18 below) |
| 3 | `FileNodeSlot` (empty / `FileNode*` / record\|1; zeroing `noexcept` move; the destructor frees a record or deletes a node; `operator=(unique_ptr)`, `operator=(nullptr)` without a CHECK, `operator->`), plus the `file_nodes_` type | FM.h after FileNode; FM.h:900 | 59 + 1 |
| 4 | `ColdState`: epoch, fixed epoch length, cursor, retry delay, owner scheduler, per-pass hot / idle-ineligible gauges, counters, scratch. 11 declarations, `void timeout_expired() final;`, 2 includes | FM.h | 21 + 12 + 2 |
| 5 | Test seam (D-19): `friend class FileManagerTestAccess;` in FileNode and FileManager | FM.h | 2 |
| 6 | Constants (max epoch 60 s, retry cap 16 s, record cap 16 KiB), budget thread-locals, volatile probe, the static_asserts of row 2, 2 includes | FM.cpp | 18 + 2 |
| 7 | `init_actor`: read `xfile_spill_delay` once. If it is >0: epoch = clamp(delay/16, 1 s, 60 s), fixed for the instance; store the owner scheduler; arm the first tick at a random phase in the first epoch | FM.cpp:1322-1332 | 7 |
| 8 | Codec as static FileManager members: `can_spill_file_node` 32 (with the file-type guard), store 88, encode 18 (with the cap), record data 5, decode 129, verify 16 | new in FM.cpp | 288 |
| 9 | Runtime: `timeout_expired` 26, `run_spill_slice` 49 (guard, backoff with jitter, per-spill clock check, pass gauges), `spill_file_node` 20, `restore_file_node` 12 (owner CHECK), `get_file_node_raw` +6, blank separators ≈14 | FM.cpp plus 2682-2694 | ≈127 |
| 10 | Metrics: `add_count` for `file_node_cold`, `file_node_cold_bytes`, `file_node_hot`, `file_node_idle_ineligible`, `file_node_spills`, `file_node_restores` and `file_node_spill_verify_failures` | Requests.cpp:3003 (0001) | 7 |
| | **TDLib total** | | **548** |
| 11 | Server option `--tdlib-file-spill-delay-seconds`: | | ≈22 (est.) |
| | • field next to `message_unload_delay_` | ClientParameters.h:121-122 | +2 |
| | • flag | telegram-bot-api.cpp:271-275 | +5 |
| | • range check (0, or 600-2,592,000) | telegram-bot-api.cpp:385-388 | +4 |
| | • **always** send `setOption("xfile_spill_delay", integer or empty)`, copying the `message_unload_delay` block | Client.cpp:9776-9786 | +11 |
| 12 | Docs: README flag row; METRICS.md: 7 type rows and an edit of the `file_node` row (":117 never deleted" no longer holds); RESTARTS.md paragraph; VERIFICATION.md table row and section; td-patches/README with explicit per-patch file lists | — | ≈60-100 (est.) |
| 13 | Tests (§7) | — | ≈1,350-1,500 (est.) |

Other facts:
* **Users of `file_nodes_`.** The creation sites FM.cpp:1664, 1708, 1795, 1850 and 1938, the merge site 2442 and FM.cpp:4769-4771 compile unchanged. Verified by both critics: these, plus 1337, 2693, 5434 and Requests.cpp:3005, are the only users.
* **No TL or server metric code.** The server copies every name/value pair (Client.cpp:6858-6864) and exports it as `tgbotapi_bot_tdlib_objects{type=…}` (BotMetrics.cpp:323-326).
* **Fixed per-instance memory.** sizeof(FileManager) grows from 832 to 984 B (+152 B, measured, E18), plus the verify scratch string (≈200 B typical, ≤16 KiB). The probe is per thread and freed at once. So no break-even concern remains (D-08).
* **Patch layout (FI-1, D-02, D-24).** Move 0001's `friend class Requests` hunk from FM.h into a new 0003, so that 0003 alone owns FM.h and FM.cpp. Requests.cpp stays in 0001 (+7 lines there). Add no new files (D-03).

### 3.3 Why "decode, re-dump, compare bytes" is an acceptable verify

Let D be the dump and P the decoder. Verify accepts only if all three hold:
* P succeeds;
* P consumes every byte (`fetch_end`, and the re-dump length equals the record length);
* D(P(r)) == r.

Why that is enough:
* **D is injective on the eligible set E.**
  * Each written member is a full-width TL scalar or TDLib's complete location `store()`.
  * Each presence bit is `member != default` for that member alone.
  * `can_spill` forces every unwritten member to its default, and the decoder constructs exactly those defaults.
  * TDLib's `store()` writes every field of every location variant, with two exceptions, and `can_spill` pins both: `DcId::is_external_` (pinned for non-web; never set on web locations) and Legacy sources (whose store is UNREACHABLE). Verified by critic-correctness.
* **A decoder that drops or mis-assigns a written member is caught,** because the re-dump then differs.
* **The idempotence trap is confined to members D does not write** (D∘P∘D = D for a lossy encoder). Its guards:
  * `can_spill`;
  * the mutation test: 37/37 written members change the dump and round-trip; 20/20 must-be-default members block the spill (measured, E11);
  * the layout test;
  * the static_asserts on FileNode **and on the location types** (row 2). A new transient field in a PhotoSizeSource alternative or in FullGenerateFileLocation would otherwise slip past sizeof(FileNode);
  * the rebase checklist, which now names the `store()`/`parse()` bodies of these classes and the rule "a web dc is never external".
* **Eligibility is load-bearing** (measured, E11, E22). Forced ineligible nodes give:
  * "verify passes, oracle differs" for I03 (external dc), I04 (Partial local), I10 (FileId remote part) and E07b (web with an external dc, unreachable today);
  * SIGABRT for I01 (Legacy source).
* **No independent oracle is needed for M:** the TL dump has no value-dependent modes. A compact codec must keep design-compact's oracle (≈60 lines).

**What restore guarantees (F1).**
* Restore is deterministic. A record that verified at spill decodes to the same node unless its bytes changed.
* The `LOG_CHECK` on a decode failure fires only on structural corruption.
* Most corruption is silent, as it would be for a hot node: of 1,056 single-bit flips of a 132-B record, 927 decoded, and 868 of those are exact dumps of a different node; 261 were rejected; 0 crashed (measured, E11 line 62).
* If detection is wanted later, a CRC32C in the length word costs ≈10 lines and ≈50 ns per spill or restore (est.). It is not part of M.

### 3.4 Eligibility (`can_spill_file_node`, 32 lines, measured)

Ineligible if any of these holds:
* `upload_id_`, `download_id_` or `generate_id_` ≠ 0;
* a Partial remote or Partial local location;
* an encryption key that is non-empty or of type secret/secure (RV-12);
* `pmc_id_` set;
* `upload_pause_` set (D-10);
* any of the five transfer priorities ≠ 0 (SE1);
* `is_download_started_`, `generate_was_update_` or either `*_was_update_file_reference_` set;
* any FileId with a remote part;
* a non-web external dc;
* **a non-web remote location whose file type is ≥ `FileType::Size`** (None or Size). `is_photo()` would reach the UNREACHABLE in `get_file_type_class` (FileType.cpp:249). This is unreachable in today's TDLib, but the sweep visits every idle node, so it must not crash. E14 was an abort before the guard and is INELIGIBLE after it (measured, E22);
* a photo source of type Legacy or StickerSetThumbnail (D-20). Legacy is mandatory: `store(Legacy)` is UNREACHABLE (PhotoSizeSource.hpp:19-22).

The record-size cap (16 KiB) works like an eligibility rule. The length is computed before malloc. A node over the cap is re-stamped, so it is retried only after T, and it is counted in `file_node_idle_ineligible`.
* Without the cap, measured (E22):
  * a node with 100,000 file ids spilled in 2.31 ms and restored in 1.48 ms;
  * a `#url#` node with a 1 MiB URL spilled in 4.14 ms. `register_url` has no length limit (FM.cpp:3994-4004).
* With the cap, one record costs ≤ ≈70-90 µs (est., interpolated from the 4 KB / 40 KB measurements).
* No population node comes near the cap: the maximum is ≈271 B (E11).

Handled exactly rather than excluded:
* **"#" file reference:** a presence bit, then `delete_file_reference(Slice())` after parse (FileLocation.hpp parse turns "#" into ""; FileLocation.h:331-337 recreates it). The persistent file_id is equal (measured, E11; web E01 in E22).
* **FullLegacy:** TDLib's parse calls `get_file_type` only for Thumbnail sources. L06 passes (E11).

**Bot gate**, re-evaluated at every epoch tick: `file_db_ == nullptr && !keep_exact_remote_location()`.
* `USE_MESSAGE_DATABASE = false` (Client.h:125); TdDb never enables the file database for the bot API (TdDb.cpp:620-632).
* `file_db_` is set only when the file database is used (FM.cpp:1311-1313).
* `keep_exact_remote_location()` is `!is_bot()` (Td.cpp:1126-1128). `is_bot()` can become true only after login, which is why the gate is re-checked at every tick.

### 3.5 Runtime: epochs, passes, budget, guard

**Epoch.**
* Options are processed before the managers are created (Td.cpp:862-873, "we need to process td_api::setOption before managers … are created"). So `init_actor` reads `xfile_spill_delay` once.
* If the delay is ≤0, no timer is armed. Otherwise the epoch length is clamp(delay/16, 1 s, 60 s), fixed for the instance's lifetime. With a fixed length, `last_access_` stamps are never compared across different epoch lengths.
* The first tick falls at a random point of the first epoch, so instances started together do not tick together.
* Each tick does `access_epoch++`, re-reads the option under the bot gate (delay_epochs = ceil(min(delay, 30 d) / epoch) ≥ 1), and starts a pass if none is running.
* T = 1 s works for tests without a compile flag: E19 used delay = 1.

**Slices** walk the slots with a cursor.
* A hot node with `last_access_ == 0` is stamped, so the five creation sites need no edit (deviation from ST-1, §5).
* An idle node that passes `can_spill` and the cap is encoded, verified and committed with `slot.set_cold(record)`, which deletes the node at once. The transient peak is +0.0 MiB (measured, E9).
* The clock is checked after every spilled record (RV-34) and every 64 scanned slots.
* On a verify failure the record is freed, the node is re-stamped, a counter is incremented and `LOG(ERROR)` is written for the first 10 failures.
* At the end of a full pass, `file_node_hot` and `file_node_idle_ineligible` are published.
* Cost of a pass over 700k slots: 11.5-11.9 ms when all are hot and 4.4-4.6 ms at 95% cold, i.e. ≤0.02% of a core per 60-s epoch (measured, E26).

**Budget.** Two `TD_THREAD_LOCAL` doubles give 250 µs per 25 ms window, shared by every FileManager on the thread. All Td clients run on scheduler 0 (Client.cpp:8979-8980).
* An instance that finds the budget used up doubles its retry delay from 25 ms up to 16 s, times 1.00-1.25 jitter.
* Wake-up cost is at most N/16 per second: 0.16% of a core for 1,000 starved instances, 0.22% for 3,000 and 0.52% for 10,000 (measured on an idle scheduler, E20). With the old 1 s cap it was 1.35-1.60% for 1,000 (E27, E20).
* One instance holds the windows until its pass ends. The handover gap to the next starved instance averages ≈16-20 s / N (est.). This changes the drain order and adds the handover gaps, not CPU.
* A slice's overshoot is forgiven at the next window (§1: the carry starved the pass). The bound is 250 µs + one record (≤16 KiB, ≤≈90 µs est.) + ≤63 slot scans.

**Throughput.** 9,704-9,738 nodes/s at 1% inside TDLib with the final code (measured, E19). The initial drain of 665k nodes takes ≈68 s (est.).

**Fastbin guard (mandatory; glibc).** At the start of every slice that has budget, before the loop and inside the deadline:

```cpp
spill_probe = std::malloc(4096);  // TD_THREAD_LOCAL void *volatile spill_probe
std::free(spill_probe);
```

* Why: spills free small strings and vectors into tcache and fastbins, and nothing in a slice makes a large-bin request. With no guard, the first later `malloc(4096)` after a 700k drain took 121-141 ms on a quiet arena (measured, E7, E21). In TDLib, any >1032-B malloc on the arena also consolidates, so the real stall grows with the time since the last such allocation. 141 ms is a harness worst case.
* Request > 1032 B: a 1024-B guard is served by tcache and leaves a 132.9 ms stall (E7). On glibc ≤2.41, tcache cannot serve more than 1032 B even with `glibc.malloc.tcache_max` (MAX_TCACHE_SIZE in glibc's malloc.c; not measured here). The production image is debian bookworm (glibc 2.36; Dockerfile:19). A future glibc with a configurable large tcache would need a re-check (§10).
* `volatile` is required: with a plain thread-local pointer GCC 13 -O3 removes the pair (E18 `elision_check.txt`).
* Measured cost (E21): 8.4 µs mean and 76.6 µs max per slice of ≈330 spills. It is counted inside the 250 µs budget, and nothing is held per instance or per thread.
* The restore path is not guarded. Restores are sparse, and TDLib's own large allocations consolidate.

**Restore.** In `get_file_node_raw`:
* `CHECK(Scheduler::instance() == cold_.owner)` (TH-1);
* decode, then `LOG_CHECK(node)` (F1), then `slot = std::move(node)`, which frees the record;
* stamp `last_access_` on every access;
* O(1), with no container growth (I8).

Measured standalone (E11): p50 856 ns, p99 1.86 µs, p99.9 16.5 µs, max 55 µs. Inside TDLib (E19): 0.9-2.2 µs extra per restored file in bursts of 240 and 800.

**Close.** `~FileManager` is unchanged: it moves `file_nodes_` to the GC scheduler (FM.cpp:1334-1337), and the slot destructors free the records there. Measured (E19), heap after destroying the instance against control:
* 150k: +21.85 vs +21.84 MiB, with 155,000 records (17.7 MB) live at close;
* 30k: +6.15 vs +6.08 MiB, with 11,009 records live.

No leak. HeapSampler charges a free to the allocation owner on any thread.

### 3.6 Proof available (all measured)

**Codec** (E11, E22):
* all 22 rt.cpp cases and 10 typical bot nodes round-trip exactly (oracle equal);
* 700,056 population nodes verified, oracle equal on a 100,008-node sample;
* decoder robustness: 132 truncations and 1,056 bit flips, 0 crashes;
* critic-correctness's 18 edge cases (E01-E16, E07b, E11a/b) behave as expected, including E14 after the guard;
* 0 unexpected results.

**Production shape inside TDLib** (E18, E19):
* `revise.diff` compiles with the TDLib warning flags and 0 warnings for FileManager.cpp, Requests.cpp and Td.cpp. Td.cpp allocates 0x3d8 = 984 B for FileManager, which matches the new sizeof.
* The driver covers FromUser (10 location kinds including FullLegacy, web, dialog photos and set thumbnails), FromServer, `#url#`, 1,000/5,000 local-only nodes and 1,000/5,000 local nodes merged into FromServer nodes for real files, spill and restore cycles, the register_remote hit path (0 changed ids), merges into cold nodes, bursts, and close with cold nodes.
* SPILL=1 and SPILL=0 print identical RESULT digests at 30k and 150k.
* 0 verify failures in 670,001 spills and 515,001 restores.
* The other objects come from build-pr3 (a hybrid build, EU-2/SYN-8): FileNode's layout is unchanged and only Td.cpp allocates a FileManager.

### 3.7 Totals compared with the full spec

| Part | M | Full spec (Stage 3 only) | M as share |
|---|---:|---:|---:|
| Production | 548 measured (519 non-blank non-comment) | 900-1,250 (design-compact component estimate ≈1,400, E13) | 44-61% (39% of ≈1,400) |
| Server | ≈22 | ≈150 | ≈15% |
| Tests | ≈1,350-1,500 | ≈1,250 | ≈108-120% |
| Docs | ≈60-100 | — | — |
| **Total** | **≈2,000-2,150** | — | — |

The spec's test figure covers fewer items than its own test table (T3-T10 and the patch-ownership test, §9). The savings in M are in production code and failure modes, not in test volume.

---

## 4. Code size against saved MiB

Each step is incremental over M. Savings are on the reference workload at 95% cold (80% in brackets).

| Step | Extra lines | Extra saving | MiB per 100 lines |
|---|---:|---:|---:|
| **M (TL dump)** | 548 (measured) | 299.4 (252.2) | ≈55 |
| + id-prefixed remote_name in the TL dump (needs an owner decision on D-17; encoder side only, so far) | ≈+25 (est.: encode, decode, test) | +8.3 (+6.9), measured size (E5) | ≈33 |
| + Stage 1a (StableChunkedVector draft; not index compression) | ≈+140, or ≈+20 for a fragile variant | +21.9, measured (E3) | ≈16 |
| Replace the TL codec with compact C1, literal names | ≈+240-290 non-blank non-comment (est.: 520-574 codec lines incl. oracle, E13, minus 288) | +25.8 (+21.7), measured size (E9) | ≈9-11 |
| … plus id-prefixed names | +6 | +10.9 (+9.1), measured size (E4) | — |
| C2+ blocks with compaction instead of C1 | ≈+500 (est., E13) | +23.5 fresh (+18.3); ≈0-14 in steady state under churn (est., E13); +42.6 MiB of RSS at runtime on glibc | ≈2-5 |
| Stage 2 (not requested) | ≈340 (est., stages-1-2.diff) | ≈+142 (est.) | ≈40 |

**Reading:**
* M delivers 86% of the full C2+ codec's Stage-3-alone saving (299.4 of 348.7 MiB) for 39-61% of its production code.
* The compact codec is worth 25.8-36.7 MiB (4-6% of the registry) for ≈50% more TDLib code, and that code is the riskiest part: hand-written location kinds and validation before any TDLib call (RV-8).
* Stage 1a gives nearly the same MiB with fewer, simpler lines.

---

## 5. Dropped from the full spec, and why that is safe

| Dropped | Spec items no longer applicable | Why it is safe |
|---|---|---|
| Stage 0: sampler, census, idle thresholds, generic statistics TL, accumulated metric families | S0-1…15, D-04, D-15, D-18, D-25, RV-19, RV-20, RV-22, RV-29, RV-31, RV-32, RV-35, RV-37, EU-5, FI-4, FI-8, FI-10, FI-21, FI-22, P8, CP-15 (partly) | It only measures. M's fixed cost is 152 B per FileManager, so the idle share sizes the gain but is not a go/no-go gate. The canary measures the same quantities (§8). Dropping the sampler also removes its 1.1-3.6 ms poll block (RV-31) |
| Cold store: 4 KiB slotted blocks, chains, compaction, block lists, free lists, generation asserts | D2, D7 (blocks part), N6, RV-1 (node-id and base_node_id part), RV-2, RV-3, RV-4, RV-5, RV-6, RV-25, RV-26, D-16, D-21, D-26, P1/CP-14, EU-3/SYN-3, I3, I4, I11, I12 | Each record is owned by exactly one slot; restore and destruction free it. glibc reuses the holes, so there are no dead bytes and no order dependence. Runtime RSS +0.0 (E1, E19) against +42.6 MiB for blocks (E9). Restore is O(1) |
| Hand-written C2+ location kinds, dialog tags, kind-7 fallback | COV2, COV3, SYN-5, RV-8, RV-21, RV-28, SPEC-1/D-05 | TDLib's own `store`/`parse` handle every PhotoSizeSource kind, and parse range-checks file types and source/type combinations (FileLocation.hpp) |
| Independent per-member oracle | part of D1/D-06 | The record is itself an exact serialization (§3.3). It must come back with a compact codec |
| FromServer slot bit | N10, RV-1 (FromServer part) | The register_remote hit path restores (≈1-2 µs). Measured: 0 changed ids on 50,000 cold hit-path calls (E19) |
| Active-count budget registration, and SYN-6's re-arm scaling | N12, RV-11, SYN-6, I10 | **Deviation from SYN-6:** replaced by a 16 s backoff cap with ≤25% jitter and a random first-epoch phase. Measured wake-up cost: 0.16% of a core per 1,000 starved instances (E20). Nothing to release at close |
| `min_nodes`, stress mode, 50% test budget | D-08, D-13, RV-17, SYN-7, P4, CP-13 | No open block or table to amortize (fixed cost 152 B). Tests use delay = 1 s, which sets a 1 s epoch at runtime (E19) |
| Ineligibility gauges by reason, `spill_rejected_`, `too_big`/`no_memory` events | D-23, RV-33 | One `file_node_idle_ineligible` gauge per pass. Over-cap, malloc-NULL and verify-failure nodes are re-stamped and retried after T |
| Restore-burst gauge and time counters | P5 (gauge part) | Use `tgbotapi_scheduler_max_lag_seconds{scheduler="0"}` against a control shard (ClientManagerMetrics.cpp:141). Bursts were measured in T1-lite (E19). Add the ≈8-line gauge only if lag regresses |
| Stat-port kill switch | D-22 (optional) | Rollback = restart without the flag. The option is always sent, so td.binlog is reset |
| Overshoot carry (critic-correctness optional suggestion) | — | Measured to starve the pass (E23). Forgiveness plus the record cap and the per-spill clock check bound a slice instead |
| Sweep must not stamp | **Deviation from ST-1** | M stamps nodes whose `last_access_` is 0 (never accessed since creation), so the creation sites need no edit. This can only delay a first spill by one epoch; there is no sampler to disturb |
| Tests T9 and T10 | P9/CP-2 (T10), T9 | T9 (`verify_memory_accuracy.py offline` with the flag) is vacuous: offline bots have ≈0 file nodes. T10 (jemalloc) is not applicable: the image is glibc-only and M's RSS path is glibc (§2.3). The other spec tests are kept or adapted (§7) |
| CRC of records | — | Not in the spec either (F1). Optional, ≈10 lines (§3.3) |
| Stages 1a and 2 | IDX-1…10, D3 | Not part of this request; optional later (§4) |

---

## 6. What must be kept (spec §11 ids)

* **D1 / D-06 / I13.** Verify-on-spill from the exact malloc'ed bytes: decode status, exact consumed length, byte-equal re-dump. Always on, no option.
* **D4, N8.** The slot destructor frees what it owns; zeroing `noexcept` move for WaitFreeVector growth.
* **D5.** Restore = constructor plus direct member writes; never setters.
* **N1, N2, N3, SE3.** Exact `file_ids_` order, `expected_size_`, all 37 stored members including `pmc_changed_flag_`, `info_changed_flag_` and `need_load_from_pmc_`.
* **N4.** "#" carried by a presence bit, plus `delete_file_reference(Slice())`.
* **N5.** Partial locations are ineligible.
* **N7.** Nothing carried over from the prototype: no static map, no arena, no `#define private public`.
* **N13 / D-10, SE1.** `upload_pause_` and the five transfer priorities make a node ineligible; the main priority is carried.
* **RV-10 / D-20.** Legacy and StickerSetThumbnail sources are ineligible.
* **RV-12, §7.6 conditions 5 and 7.** Encryption key, external dc and FileId remote parts are ineligible. Without them, loss is silent (measured, E11).
* **New: file-type guard.** A non-web location with a type ≥ Size is ineligible (E22).
* **D7 (cap part).** A 16 KiB record cap, counted as idle-ineligible.
* **GT-1.** The bot gate, re-checked at every tick.
* **F1.** `LOG_CHECK` on a restore decode failure; only structural corruption reaches it. Canary per shard.
* **I1, I2, I9, TH-1.** Eviction only in `timeout_expired`, delivered from the scheduler loop. No `FileNode*` stored across events. Owner-scheduler CHECK in restore.
* **I8.** No growth on the restore path.
* **P2 / D-07.** 1% per-thread budget without registration; a 16 s backoff cap with jitter; a random first-epoch phase.
* **P3, RV-34.** One pass per epoch, continued in slices. The clock is checked after every spilled record and every 64 slots.
* **P6 / FI-5 / FI-6 / RV-27.** The server always sends the option (value or empty) and validates its range. FileManager clamps to [1 s, 30 d] and fixes the epoch length at `init_actor`.
* **RV-7.** Versioned parser plus `fetch_end`.
* **RV-13 / SYN-4.** Guarded static_asserts for FileNode and for the stored location types.
* **RV-15 / D-19.** `FileManagerTestAccess` friends; no `#define private public` in the tree.
* **RV-16 / D-24 / FI-1 / FI-3 / D-03.** 0003 owns FM.h and FM.cpp; explicit file lists; patch-ownership test; no new files.
* **RV-23.** Mutation and layout tests, plus a rebase checklist that also names the location store/parse bodies and "a web dc is never external" (E07b stays as a documented expected-lossy test).
* **RV-38 / D-22.** Rollback by restart.
* **SE4 / FI-12.** Plain malloc inside FileManager's own timeout, so HeapSampler charges the bot.
* **CP-16 / RV-36 / P9.** RSS caveats documented.
* **New: fastbin guard.** `malloc(4096)` + `free` through a `TD_THREAD_LOCAL void *volatile` at the start of every slice, inside the deadline.

---

## 7. Tests (≈1,350-1,500 lines, est.)

1. **`file-spill-test`**, a new EXCLUDE_FROM_ALL target added to run_all.sh (pattern of CMakeLists.txt:172-187 and test/run_all.sh:18-19). ≈600 lines for the codec part, ≈50 for slot tests and ≈40 for the `FileManagerTestAccess` definition. It covers:
   * the 22 rt.cpp cases, 10 typical bot nodes and critic-correctness's E01-E16. E14 must be ineligible and must not crash; E07b is a documented expected-lossy case;
   * the ineligible cases I01-I10, with forced cases run in a child process;
   * the mutation test (37 written, 20 must-be-default members) and the layout test (contiguous offsets ending at 464);
   * decoder robustness: truncations and bit flips must never crash;
   * slot tests: a move across a WaitFreeVector chunk boundary (32,758 elements), destruction with cold slots;
   * a 700k population verify;
   * the record cap: a 100k-file-id node and a 1 MiB URL stay hot.
2. **T1-lite driver**, ≈480 lines from `driver_rev.cpp` (454 lines, E19).
   * 30k files with delay = 1 s; FromUser, FromServer, `#url#`, register_local for real files (local-only and merged), the hit path, merges into cold nodes, bursts, close with cold nodes.
   * Assertions: identical digests with spilling on and off, 0 verify failures, `spills > 0`, heap after close equal to control within 1 MiB, the **VmRSS gate** (after-spill RSS ≤ before + `cold_bytes` × 1.1 + 8 MiB; spec T1 step 8), and the recorded burst timings of 240 and 800 files.
3. **One ASan/LSan run** of items 1 and 2 before enabling. Not in run_all.sh; it needs a separate build.
4. **T2-lite lag bench**, ≈120-150 lines as a mode of T1-lite. Before the canary:
   * 1,000 instances with small registries plus a few with 300k nodes on one thread;
   * a probe actor with a 5 ms timer;
   * gates: p99 lag +0.5 ms and p99.9 +1 ms against flag off, and a wake-up share consistent with E20.
5. **restart_test:**
   * T4 `options`: range checks for the new flag, +3;
   * T5 `resources`: the 7 new types present at 0, ≈10;
   * T3: an environment variable that adds the flag to every scenario, as a smoke test of option handling and regressions, ≈10.
6. **T6-lite `file_spill`** through the Bot API, ≈60. Open question (spec §12.4): whether a pending send keeps the node busy. If no Bot API request creates idle nodes offline, T6 shrinks to option round trip and restart-with-cold-nodes, and in-server spilling is covered by T1-lite and the canary.
7. **T7** `latency_ab.py` with the flag (a run, no code). **T8** `test_docker.py` env mapping (+5). **Patch-ownership test** (≈30). CMake and run_all.sh wiring (≈10).
8. **Re-measure the fastbin guard and the bursts on the production Docker image** (glibc 2.36) during T1-lite.

**Merge gate:** items 1, 2, 5, 6 and 7 pass.
**Enable gate:** items 3, 4 and 8, then the canary (§8).

---

## 8. Observability and gating without Stage 0

**Minimal metrics** (per instance, through `getMemoryObjectCounts`):

| Metric | Use |
|---|---|
| `file_node_cold` | cold count |
| `file_node_cold_bytes` | record size = `cold_bytes / cold` |
| `file_node_hot` (last full pass) | cold share = `cold / (cold + hot)`. `file_node` counts slots and cannot be used (D-11) |
| `file_node_idle_ineligible` (last full pass) | whether eligibility or the cap is too strict on real data |
| `file_node_spills` | |
| `file_node_restores` | restore rate R(T) |
| `file_node_spill_verify_failures` | alert on any value > 0 |

Existing metrics used alongside:
* `tgbotapi_scheduler_max_lag_seconds{scheduler="0"}`;
* `tgbotapi_bot_memory_bytes{part="tdlib"}`;
* process RSS;
* `tgbotapi_bot_instance_uptime_seconds`.

The counters reset at instance restart and are exported as gauges; compute deltas per instance.

**Choosing T.**
* Lower bound: 600 s (server range).
* Upper bound: well below the median instance uptime (≈ uptime / 4, est.), because nothing spills before T after an instance starts. Check `--tdlib-restart-interval-seconds` and memory restarts.
* Start the canary at **T = 6 h** (est.). Lower T to 1-3 h if restores stay low and lag is unchanged; raise it if restores/s or lag grow.

**Go/no-go.** The gates are safety and the predicted effect:
* `verify_failures` = 0, and no `LOG_CHECK` or crash;
* scheduler-0 p99 max-lag not worse than the control shard by more than 0.5 ms. Cold sticker sets add 0.2-0.5 ms per 120 stickers (E19), so they show in p99.9 and max before p99;
* restores/s × ≈2 µs ≪ 1% of scheduler 0;
* per-bot tdlib heap falls by ≈450-490 B × `file_node_cold` (E19);
* the RSS plateau after restart is below the control shard.

**Rollout:**
1. Merge with the flag off. No timer is armed; the only change is a 4-B store on each node access.
2. Run §7, including the ASan run and T2-lite.
3. Enable on one canary shard with `--tdlib-file-spill-delay-seconds=21600` and restart it.
4. Observe for 3-7 days.
5. Roll out shard by shard.

**Rollback:** remove the flag and restart. The server sends an empty option, which also resets the persisted td.binlog value. Instances read the option at start, so no per-bot rollback exists.

---

## 9. Upgrade path to full compression

**Records live only in RAM:**
* the spill runs only when `file_db_ == nullptr` (bots);
* no code path serializes `file_nodes_` slots to td.binlog or a database;
* at close the slot destructors free all records;
* a restarted instance rebuilds its registry from scratch (spec §8.6).

**Consequences.**
* A codec change ships as a new binary and starts with an empty registry: no migration, and no version field is needed now.
* Parsing at `Version::Next - 1` is safe, because the same binary writes and reads every record.

**Keeping the upgrade cheap.** Keep the codec behind `encode_cold_file_node` / `decode_cold_file_node` / `verify_cold_file_node` and the slot contract (record pointer \| 1). A compact C1 codec then replaces ≈288 lines without touching the slot, runtime, options, metrics or server. If it needs a TL fallback for exotic nodes, it adds its own 1-byte kind tag.

**Recommended order:**
1. M.
2. Optionally Stage 1a (−21.9 MiB).
3. Stage 2 (≈−142 MiB est.), the largest remaining lever.
4. Compact C1 if records still matter (−25.8 to −36.7 MiB).
5. C2+ blocks only after Stage 2, and only if the canary shows block-friendly order. That gives at most a further 12-23 MiB, so it is probably never worth it.

---

## 10. Risks

1. **Record size is known only on synthetic content.** 145.9 B per chunk in the harness (E1) and 104-114 B in the driver (E19). Real file_reference, name and path lengths may differ. In scenario (i-b) the records carry long strings, and only the malloc overhead is saved.
2. **The idle share at T is unknown.** 252-299 MiB saved on the reference at 80-95% cold; production 316-501 MiB left at 95%.
3. **Restore bursts.**
   * Measured in TDLib: +0.18-0.52 ms for 240 files and +1.01-1.42 ms for 800 files in one event (E19).
   * Telegram sets hold up to 120 regular stickers or 200 custom emoji, i.e. 240-400 files plus premium animations: ≈+0.2-0.9 ms (est.).
   * One earlier run (log not kept) showed a single 4.6 ms outlier for 800 files.
   * Watch scheduler-0 lag; raise T if bursts are frequent.
4. **A restore decode failure is fatal** (`LOG_CHECK`, F1), and only structural corruption reaches it. Other corruption is silent, as for hot nodes (§3.3).
5. **New upstream members** of FileNode or of the stored location types must be added to the dump or to `can_spill`. Guards: the static_asserts, the layout and mutation tests, and the rebase checklist. They are not automatic for in-padding changes.
6. **glibc RSS falls only after a restart,** and the plateau is the heap at time T. Restoring most nodes after a full spill costs ≈37 B of RSS per restored node (E19).
7. **The fastbin guard depends on glibc details.**
   * The request must exceed tcache_max: 1032 B on glibc ≤2.41 even with tunables. A newer glibc with a configured large tcache could disable it silently; re-check on rebase.
   * `volatile` is required (E18).
8. **Not yet tested:**
   * an ASan/LSan build;
   * T2-lite (multi-instance lag), now an enable gate;
   * download and upload nodes with live transfers (offline driver);
   * the Docker image's glibc 2.36;
   * a clean, non-hybrid build (E19 swapped three objects into build-pr3).
9. **Fairness.** One instance drains at a time. Handover gaps average ≈16-20 s / N (est.). Wake-ups cost ≤ N/16 per second (0.16% per 1,000, measured idle, E20).
10. **Nodes re-touched periodically.** If TDLib internals re-touch nodes (for example FileReferenceManager or message unload), R(T) is high and the cold share low. Only the canary can show this.

---

## 11. Open questions

1. **Owner decision on D-17:** id-prefixed remote_name, which is lossless and self-verifying. +8.3 MiB with the TL dump (≈+25 lines; so far only the encoder exists), +10.9 MiB with C1.
2. **Stage 1a now?** −21.9 MiB for about 140 lines.
3. **Canary shard and starting T** (6 h proposed).
4. **Does 700,056 in production count nodes or slots, and where does the 194 MiB live?** One heap profile settles it, or the canary's `file_node_hot`, `file_node_cold` and `cold_bytes`.
5. **Can T6 create idle file nodes through the Bot API offline?** (spec §12.4)
6. **Upgrade to the compact codec later?** Only if the canary shows that records are a large share of the remaining heap.

---

## 12. Evidence

| Id | Path | Content |
|---|---|---|
| E1 | `evidence/minimal-stage3/synthesis/runs/malloc_tlmin_0.95.txt` (and `malloc_tlmin_0.90.txt`, `malloc_tlmin_0.80.txt`, `malloc_tlmin_0.95_recheck.txt` there) | M on the savings harness |
| E2 | `evidence/minimal-stage3/synthesis/runs/progressive_malloc_tlmin_0.05.txt` | RSS plateau after restart, M (emulation) |
| E3 | `evidence/minimal-stage3/synthesis/runs/s1a_malloc_tlmin_0.95.txt` | M + Stage 1a |
| E4 | `evidence/minimal-stage3/synthesis/runs/malloc_c1idp_0.95.txt` (and `_0.90`, `_0.80`, `progressive_malloc_c1idp_0.05.txt`) | C1 with id-prefixed names (encoder model) |
| E5 | `evidence/minimal-stage3/synthesis/runs/malloc_tlidp_0.95.txt` (and `_0.90`, `_0.80`, `progressive_malloc_tlidp_0.05.txt`) | TL dump with id-prefixed names (encoder model) |
| E6 | `evidence/minimal-stage3/synthesis/runs/malloc_tl_0.95_sanity.txt`, `evidence/minimal-stage3/synthesis/runs/malloc_c1lit_0.95_sanity.txt` | ss2 reproduces savings-measured |
| E7 | `evidence/minimal-stage3/synthesis/consol2_out.txt` (source `consol2.cpp` there) | fastbin stall, held guard sizes |
| E8 | `evidence/minimal-stage3/synthesis/ss2.cpp`, `cold_codec_idp.inc`, `run_synth.sh` | savings harness |
| E9 | `evidence/minimal-stage3/savings-measured/runs/tables.md`, plus `malloc_*`, `block_*`, `s1a_*`, `progressive_*`, `je_*`, `stats_*` there | savings matrix |
| E10 | `evidence/minimal-stage3/design-tl-minimal/minimal.diff`, `cold_codec.inc` | design-tl code (base of E18) |
| E11 | `evidence/minimal-stage3/design-tl-minimal/runs/rt_min_700k.txt` | crafted, mutation, robustness (line 62), population, timings |
| E12 | `evidence/minimal-stage3/design-tl-minimal/runs/driver_spill{1,0}_{30k,150k}.txt` | earlier in-TDLib run of the side-table variant; superseded by E19 |
| E13 | `evidence/minimal-stage3/design-compact-minimal/` (`pop_mixed.txt`, `pop_media.txt`, `mcodec_tdstyle.h`, `skeleton_option1.cpp.txt`, `frag_8days.txt`, `frag_8days_compact.txt`, `c2plus_model.txt`, `timing_mixed_run5.txt`) | compact codec, skeleton, churn model |
| E14 | `evidence/critique-measurements/tick_out.txt` | timer wake-up cost (100 actors at 0.1 s = 1.09%; 1,000 at 0.1 s = 1.57%) |
| E15 | `evidence/spillspec-index-stages-1-2/stages-1-2.diff` | Stage 1a draft |
| E16 | `README.md` | spec: §1.3, §1.4, §2, §7, §8, §9, §11, §13 |
| E17 | `$SCRATCH/src-pr3/` (td/td/telegram/files/FileManager.{h,cpp}, FileLocation.{h,hpp}, FileType.h, Td.cpp, Requests.cpp; telegram-bot-api/Client.cpp, BotMetrics.cpp, ClientParameters.h, ClientManagerMetrics.cpp; Dockerfile; VERIFICATION.md; METRICS.md) | code sites |
| E18 | `evidence/minimal-stage3/revise/revise.diff`, (full overlay copies of the patched files not kept; apply `revise.diff` to a clean tree instead), `apply_revise.py`, `line_counts.txt`, `revise_vs_minimal.diff`, `build_prod.log`, `build_requests.log`, `build_td.log` (all empty = 0 warnings), `elision_check.txt`, `build_and_run.sh` | final production-shaped TDLib change, line counts, codegen check |
| E19 | `evidence/minimal-stage3/revise/runs/driver_rev_spill{1,0}_{30k,150k}.txt` (source `driver_rev.cpp`) | production shape in TDLib: digests, drain, heap, VmRSS, bursts, close |
| E20 | `evidence/minimal-stage3/revise/tick_out.txt` (source `tick.cpp`) | wake-up cost at 16 s and 1 s periods |
| E21 | `evidence/minimal-stage3/revise/consol3_out.txt` (source `consol3.cpp`) | guard freed at once vs held, 64 KiB variant |
| E22 | `evidence/minimal-stage3/revise/edge/edge_out.txt` (with the type guard); `evidence/minimal-stage3/critic-correctness/edge_out.txt` (E14 abort before the guard, big-node timings), `layout2.cpp` there | edge cases, record-size timings, location sizes |
| E23 | `evidence/minimal-stage3/revise/runs/rejected_carry/` | overshoot carry starves the pass |
| E24 | `evidence/memory/runs/default.txt`, `evidence/memory/runs/trimlock.txt` | baseline registry and components; trim stalls |
| E25 | `evidence/reports/spill/research_compression.md`, `evidence/reports/spill/research_feasibility.md` | record-size research; 240-360 restores per 120-sticker set |
| E26 | `evidence/minimal-stage3/critic-numbers/scan_out.txt` | pass cost over 700k slots |
| E27 | `evidence/minimal-stage3/critic-numbers/tick_out.txt` | rerun: 1,000 actors at 1 s = 1.35% |

---

## 13. Revision log: critic findings and decisions

| Finding | Decision | What changed |
|---|---|---|
| CC1 latent UNREACHABLE in `can_spill` (E14) | fixed | Type guard; E14 now ineligible (E22) |
| CC2 no record cap; overshoot forgiven | fixed (cap); carry rejected | 16 KiB cap. Carry measured to starve the pass (E23) |
| CC3 no location sizeof guards | fixed | 3 guarded static_asserts covering 5 types; the build confirms the sizes |
| CC4 web external dc (latent) | fixed in the docs | Rebase checklist item; E07b expected-lossy test |
| CC5 / CN10 bursts count one node per sticker | fixed | Measured in TDLib (E19) |
| CC6 bit-flip wording overstated | fixed | F1 reworded; CRC optional |
| CC7 epoch = delay/16 not effective as costed | fixed | Read at `init_actor`, fixed per instance, random phase; delay = 1 runs without a compile flag (E19) |
| CC8 / CN11 production shape not run | fixed | Production shape ran in TDLib (E19) |
| CC9 CHECK in `operator=(nullptr)` | fixed | Dropped |
| CC10 undocumented ST-1, RV-34, SYN-6 deviations | fixed | RV-34 now compliant; ST-1 and SYN-6 listed in §5; jitter added |
| CC11 guard depends on tcache_max; restore unguarded | partly | glibc ≤2.41 caps tcache at 1032 B even with tunables (source); 4096 kept; Docker re-measure planned; restore path noted |
| CN1 wake-up cost 8x too low | fixed | 16 s cap with jitter: 0.16% per 1,000 (E20) |
| CN2 tests under-estimated, silent drops | fixed | ≈1,350-1,500; every spec test mapped (§5, §7) |
| CN3 per-instance probe | fixed | Thread-local volatile probe, freed at once; non-volatile is elided (E18) |
| CN4 141 ms wording; block bound | fixed | "Quiet-arena worst case"; guard moved inside the deadline |
| CN5 docs omit VERIFICATION.md | fixed | ≈60-100 doc lines |
| CN6 line counts inconsistent | fixed | Real diff: 548 / 528 / 519 |
| CN7 id-prefix and other codecs are encoder-only | fixed | Labelled "encoder model"; +25 lines |
| CN8 arithmetic slips | fixed | +10.9 (+9.1); 19-34%; canonical 243.4 MiB |
| CN9 RSS figures from emulation | fixed | Labelled; VmRSS measured in TDLib (E19); T1-lite RSS gate |


# Evidence base and open questions for the FileNode RAM spill (label: evidence-unknowns)

All paths are absolute. Line numbers in the TDLib tree refer to $SCRATCH/src-pr3/td. "(est.)" marks an estimate. Every measurement I ran used the bench lock: two driver runs at 18:05:50-18:06:34 UTC, then an erase-timing experiment. I changed nothing in src-pr3, build-pr3 or /home/user/telegram-bot-api. My files are in $SCRATCH/spillspec/evidence-unknowns; I deleted the binaries and copied libraries afterwards, and 1.1 MB remains.

## 0. Bottom line

* **The reports survived, and the numbers they cite are in the evidence files.** That covers the spill design, both critiques, the five research labels, the arch design, disk.md and the arch critiques. Everything under spill/ is intact. The evidence directory takes 6 GB, mostly regenerable data; the part worth keeping is about 0.96 MB (§4).
* **The mechanism evidence still holds on today's tree.**
  * The prototype targets the same TDLib: src-pr3 FileManager.cpp is byte-identical to the base the prototype used.
  * prototype.diff applies cleanly with `patch --dry-run`. make_patched.py regenerates a FileManager_spill.cpp byte-identical to the Dec 4 file.
  * I rebuilt it against today's build-pr3 libraries and reran the 300k driver. Both backends report: 0 mismatches, 0 changed ids, 0 changed objects, clean close.
* **No open question needs production data before the code can be written.** What blocks implementation:
  * Spec decisions:
    * a record codec that covers every location kind (compact.h is a codec for synthetic records only);
    * the D1-D7 fixes from the TDLib critique;
    * a sweep budget per thread (S1);
    * the option plumbing.
  * Two environment problems I found: src-pr3 and build-pr3 are not the clean baseline the task assumes (§1).
* **Production data is needed for these:**
  * enabling the spill and choosing T and min_nodes;
  * quoting any saving: 606→72 MiB is a composite estimate, and where the 194 MiB lives is unknown;
  * choosing the allocator: on glibc the saving shows as slower growth, not lower RSS.
* **The Stage 0 draft collects most of that data, but not all of it.** It has no burst histogram, no file_reference length distribution and no FileReferenceManager bytes (§3).

## 1. State of the sources (new findings)

**1. src-pr3 is not a clean baseline.**
* The TDLib side is clean: 0001 and 0002 are applied, and the draft p0003 and p0001-new-parts are not (reverse dry-run fails; no `fileRegistry` in td_api.tl or Requests.cpp).
* But src-pr3/telegram-bot-api/{Client.cpp, Client.h, BotMetrics.cpp, BotMetrics.h} is exactly repo HEAD plus $SCRATCH/s0-patchgen/server.diff:
  * a reverse dry-run of server.diff succeeds;
  * repo HEAD plus server.diff is byte-identical to src-pr3.
* So server-side file:line citations in the reports match the clean repo, not src-pr3. Example: message_unload_delay is at repo Client.cpp:9784 but at src-pr3 Client.cpp:9841, a shift of +57 lines.

**2. build-pr3 is a hybrid binary.**

| Part | Built | Has the draft? |
|---|---|---|
| libtdcore.a (Requests.cpp.o, FileManager.cpp.o) | Dec 6 17:09-17:12 | no: 0 `getFileRegistryStatistics` symbols |
| libtdapi.a | Dec 5 00:01 | yes: 10 symbols |
| server objects Client.cpp.o, BotMetrics.cpp.o | Dec 5 00:01 | yes |

* The linked telegram-bot-api contains `getFileRegistryStatistics` and `tgbotapi_bot_file_registry_bytes` strings.
* The server therefore sends a request that today's TDLib core never answers:
  * the generated `downcast_call` returns false for unknown ids (td_api.hpp:17567-17568);
  * `Requests::run_request` ignores that result (Requests.cpp:1913).
* Tests that use build-pr3/telegram-bot-api now exercise this hybrid. To fix: restore the four server files from the repo, then rebuild all targets, so that tdapi and the server objects are rebuilt too.

**3. The draft diffs are relative to pristine TDLib bc9c263, not to src-pr3.**
* The s0-patchgen git repo has a commit named "pristine", 9a2db3b.
* p0003.diff applies to src-pr3, with a 2-line offset in FileManager.h caused by 0001's friend hunk.
* p0001-new-parts.diff does not apply incrementally: the Requests.cpp hunks are "previously applied", and td_api.tl needs fuzz 2. It replaces the corresponding parts of 0001 and is not an addition to it.
* With the draft header, `sizeof(FileNode) == 464` still holds (my static_assert compile).

**4. TDLib identity.**
* The repo pins the submodule at `bc9c263e2bfee06aaab41e82db51a103376030bc` (git ls-tree), and src-pr3/td/CMakeLists.txt:3 says 1.8.67.
* src-pr3 FileManager.cpp has md5 0556263e…, identical to the feasibility label's tdlib-git/v1.8.67 copy. FileManager.h differs only by 0001's `friend class Requests`.
* src-pr3/td has no .git, so I could not hash-verify the tree as bc9c263. The evidence is consistent with it.

## 2. Number-by-number audit

Classes:
* **M**: measured.
* **M-syn**: measured, but on synthetic content. Treat it as an estimate for production.
* **E**: estimate or arithmetic on assumptions.
* **P**: needs production data.

| Number | Claimed in | Evidence (checked) | What the file really says | Class |
|---|---|---|---|---|
| 618 B per node (node plus owned heap, default mix); range 602-703 | spill design §1-2 | $SCRATCH/spill/memory/runs/default.txt:16 | 618.1 B per node: 480 B node chunk, 48 B fref, 42.3 B rname, 15.8 B path, 32 B ids. Real FileNode objects and real map types (fm_mem), synthetic content | M-syn |
| 818 B per node | user, via research_feasibility.md | research_feasibility.md "Numbers": "818 B (546 MiB / 700,056); arithmetic on the given production snapshot" | User-reported; the counting method is unknown. If 700,056 came from 0001's `file_node` counter, it counts slots, not live nodes. It matches the 816.7 B/node "allocated inside FileManager code" (default.txt:29) within 0.14%, but that is only a hypothesis about how the profile attributed memory | P |
| ~194 MiB (290 B per node) unexplained | spill crit_perf §1.3 | arithmetic: 800 − 606.2 (default.txt:26) | Where it lives decides 82/96/266 MiB of registry after Stages 1-3 (est.) | P |
| 606.2 MiB registry | spill design §2 | default.txt:26 (measured used-heap delta 606.2 MiB; component sum 605.6) | correct | M-syn |
| 35.2 B per C2 record | spill design §3.3, §3.6 | $SCRATCH/spill/compression/runs/bench2_c2_mixed_seq.md row 1 (raw 33.1 + 2.0 block header = 35.2) | See the inputs below | M-syn, effectively E |
| Restore p50/p99 | spill design §3.6, §3.8 | see the table below | see the table below | M for the parts; E for C2 inside TDLib |
| Spill CPU 0.9-1.7 µs per node | spill design §3.5 | run_300k_final.txt (0.267 s RAM, 0.442 s file), run_300k.txt (0.263 / 0.366 / 0.387 s), run_300k_rss.txt (0.512 s); my rerun 0.251-0.378 s | See the scope note below | M (TL record); E (design format) |
| Registry 606 → ~72 MiB | spill design §0, §4; arch design §3 | see the components below | spill crit_perf re-derives 80-110 MiB at 95% cold (est.). The arch design still repeats 72 | E |
| R(T) | spill design §3.13 ("R ≈ 7.7/s") | none | 7.7/s is 665k nodes / 86,400 s, under the assumption that each node is touched once a day. There is no measurement at all | P |
| Sweep cost | spill design §3.5 | see the items below | Per-instance budget → S1 per-thread token bucket (arch design §3) | M (microbench) / E |
| glibc RSS behaviour | spill design §0, §3.14 | see the items below | Production fragmentation is unknown | M-syn |
| jemalloc RSS "215-319 MiB at once" | spill design §0, §1, §3.14 | see the items below | The design's wording is wrong for default jemalloc | M-syn; config-dependent |
| sizeof(FileNode) 464, 4 B tail padding | spill design §1 | feasibility/sizes/results.txt; latency/bench/scan_run1.txt; my static_assert with the draft header | correct | M |
| td-patch 0001 counters wrong | spill design §1 | Requests.cpp:3005-3006, Td.cpp:1126-1128 | Re-measured in my rerun (§3) | M |

**Inputs behind 35.2 B per C2 record:**
* The file_reference is 29 bytes, marked "ESTIMATE" in compression/gen.cpp:40-50.
* The structure of media ids is marked "ESTIMATE" in gen.cpp:33.
* 54.5% of records share their remote identity with the previous record (budget_mixed.md); that comes from 4-5 photo sizes per photo, adjacent in registration order.
* The "mixed" population contains 19.6% ProfilePhoto records. The memory model behind 618 B has none.
* Variants:

  | Variant | B per record |
  |---|---:|
  | media-only population | 38.7 |
  | 10% / 30% of records out of order (crit_perf partial_*.md) | 39.2 / 46.9 |
  | fully shuffled | 63.4 |

* Treat it as 35-64 B per record until a production census exists.

**Restore latency parts:**

| Part | Value | Source | Class |
|---|---|---|---|
| C2 decode only | warm p50 0.67 / p99 1.39 µs; cold 0.85 / 2.41 µs | bench2_c2_mixed_seq.md | M |
| Restore inside TDLib, TL record (151 B), RAM backend | p50 1.01 / p99 2.13 µs | run_300k_final.txt | M |
| same, my rerun | 0.95 / 1.99 µs | $SCRATCH/spillspec/evidence-unknowns/proto/run.log | M |
| same, my two runs with the side-map erase excluded | 0.81 / 1.79 and 0.98 / 2.00 µs | $SCRATCH/spillspec/evidence-unknowns/proto_erase/run.log | M |
| p99.9 (parse and build) | 15-16 µs | latency/bench/run1.txt | M |
| C2 plus FileNode construction inside TDLib | 1-2.5 µs | not measured | E |

The ms-scale maximum (3.0-3.9 ms in every prototype run) is an artifact of the prototype (§3).

**Spill CPU scope:** the measured figure is TL encoding into a string arena or a file, with no verify step. C2 encode plus block assembly costs 241-264 ns per record on its own (compression/runs/encspeed_mixed.txt). Verify-on-spill by serialize-compare, which D1 requires, was not measured; with it, spilling costs 2-4 µs per node (est.).

**Registry components (606 → ~72 MiB):**
* Stage 1: −21.9 − 32.0 MiB (default.txt components).
* Stage 2: −127.1 MiB of maps, +17.0 MiB of FpIndex at 22.1-22.4 B per key (design/idx_bench_run2.txt and run3.txt; 806,063 document keys, 29 B file_reference).
* Stage 3: −392.0 MiB freed (default.txt:66), plus 22.3 MiB of C2 records (est.).
* The result is linear in the cold share: each percentage point costs 3.9 MiB.

**Sweep cost items:**
* A full scan of 700k nodes in allocation order costs 6.0-7.7 ms (latency/bench/scan_run1.txt). This is a microbenchmark, not TDLib.
* With scattered nodes it costs about 49 ms (est., crit_perf).
* A scan of 4096 sampled nodes costs 0.27-0.32 ms (M).
* The access stamp costs 9 ns (microbenchmark).
* Empty 100 ms actor timers cost 1.09-1.15% of a core for 100 actors (critique-performance-ops/tick_out.txt).

**glibc RSS items** (all on synthetic heaps):
* Freeing 392 MiB moved RSS by +0.0 MiB (default.txt:66).
* malloc_trim returned 2.3 MiB in 282 ms (default.txt:69).
* The trim stall was 136.9 ms at 700k blocks and 380.2 ms at 2M (memory/runs/trimlock.txt). The design writes "147-390 ms".
* Inline FileIdInfo plus trim returned 397.8 MiB without interleaved allocations, but only 56.4 / 100.0 MiB with them (default*.txt:81).
* In the TDLib prototype, trim returned 49-61 MiB of 148 MiB freed (run_300k_final.txt; my rerun: 453.1 → 403.9 MiB).

**jemalloc items:**
* With MALLOC_CONF=dirty_decay_ms:0,muzzy_decay_ms:0: −226.9 MiB (random selection) and −331.2 MiB (oldest first) (memory/runs/jemalloc_*.txt:66; research_memory.md:56).
* The default configuration returned −0.0 MiB (critique-performance-ops/je_default.txt:66).
* With background_thread:true, RSS fell from 428 to 205 MiB within 10 s, also when idle (decay_out.txt).

## 3. Prototype check (task item 2)

* **Same version.** prototype.diff's base is src-pr3/td/td/telegram/files/FileManager.cpp. Its content is unchanged today; only the mtime moved to Dec 6 17:08.
* **Applies cleanly.**
  * `patch --dry-run` on a copy: rc 0.
  * make_patched.py on today's FileManager.{h,cpp}: byte-identical to the Dec 4 FileManager_spill.cpp, and identical diff body.
  * The diff also applies to TDLib 1.8.71 (feasibility/upstream-1.8.71) with offsets of 1-25 lines. bc9c263→1.8.71 changes 91 lines of FileManager.cpp, which confirms the reports' figure.
* **Rebuild and rerun** ($SCRATCH/spillspec/evidence-unknowns/proto/build_and_run.sh, output in run.log there):
  * Compile FileManager_spill.cpp with the build-pr3 compile_commands flags, replace FileManager.cpp.o in a copy of libtdcore.a, and link driver.cpp with spill/memory/flags.sh.
  * Create a fresh database with build-pr3/restart-test-fake-auth.
  * Run `TD_SPILL_BACKEND={ram,file} DRIVER_SHUFFLE=1 TD_SPILL_DROP_CACHE=1 taskset -c 2 ./driver <db> 300000`.
  * Build plus both runs took 44 s.

| Backend | Spill (300k) | Mismatches after restore | Merges (150k) | Final check | Restore p50 / p99 / max |
|---|---|---|---|---|---|
| ram | 0.337 s | 0 | 0 changed ids, 0 changed objects | 0 mismatches, closed | 954 ns / 1,993 ns / 3.03 ms |
| file | 0.378 s | 0 | 0 / 0 | 0 mismatches, closed | 1,283 ns / 49.2 µs / 3.19 ms |

* **The rerun also confirms the 0001 counter bugs on today's code:**
  * `file_node` = 450,001 for 300,000 live nodes after 150k merges (it counts slots);
  * `remote_file_location` = 0 with 300,000 remote files.
* **The 3-4 ms restore maximum is a prototype artifact.**
  * The prototype times `state.spilled.erase(it)` inside the restore. That FlatHashMap erase runs `try_shrink` → `resize`, a full rehash (tdutils/td/utils/FlatHashTable.h:466-470).
  * The experiment (proto_erase/erase_timing.diff, two RAM runs) timed the erase separately:
    * erase max 3.1 and 3.3 ms, with 3 erases above 100 µs per run;
    * restore max without the erase: 39 µs and 139 µs, plus one 644 µs outlier during the merge phase.
  * The design's tagged-slot locator has no side map. But the design must state that the restore path does no O(n) work (no rehash or shrink of a block table or free list).
  * The feasibility label attributed the 3.93 ms max to device reads; the RAM backend shows the same maximum.
* **Coverage limits, unchanged** (crit_tdlib §4): only FromUser getRemoteFile, 4 types, one photo source. The run did not exercise:
  * the FromServer path;
  * register_local merges;
  * generate nodes;
  * profile photos, sticker-set thumbnails and web files;
  * non-default flags;
  * the C2 codec, verify-on-spill or compaction.

  So the rerun validates the hook on today's tree, not the production record format.

## 4. Open questions: what blocks what

**These block implementation. They are decisions or code-reading, not data:**
1. **Record format coverage.** compact.h and rec.h model 5 remote kinds and 3 of 10 PhotoSizeSource types, with no FileNode state fields.
   * Decide: C2 fast path plus a TL fallback that reuses FileLocation.hpp serializers (the prototype's store_node and parse_node in spill_proto.inc already cover every field), or never-spill for the uncovered kinds.
   * Cap the record size (D7).
   * Add `static_assert`s on FileType::Size (28) and on sizeof(FileNode).
2. **Sweep scheduling.**
   * A thread_local token bucket of ≤1 ms per 100 ms, shared by the instances on the thread (S1).
   * One pass per epoch minute rather than continuous scanning.
   * Instances below min_nodes arm no timer.
   * Merge this with the draft's 60 s epoch timer, since FileManager has no timeout_expired in the baseline.
3. **Options.**
   * Custom options need the `x` prefix (OptionManager.cpp:1081-1102) and persist in td.binlog. The server must reset them when its flag is absent (repo Client.cpp:9776-9786 pattern).
   * Use separate options for "off" and "stress".
   * FileManager re-reads them each tick.
4. **Integration with the S0 draft.**
   * In the draft, register_remote calls `find_file_node(other_id)->remote_.full_source`. A cold slot would make that a null dereference, so Stage 3 must read the locator's FromServer bit instead.
   * `operator bool` must return true for cold slots without restoring.
   * The sampler and the sweep must read slots directly, so they neither stamp nor restore.
5. **D1-D7 fixes** (all specified in crit_tdlib):
   * verify by `td::serialize`, never `operator==`;
   * a record is live only when the slot equals its exact locator;
   * a custom slot type whose destructor frees only untagged pointers;
   * restore assigns every member directly, not through setters;
   * no references kept into FpIndex entries (Stage 2);
   * a record-size cap.

**These block enabling, tuning or quoting savings. They need production data, collected by the S0 draft once merged:**
* Idle share at T, the go/no-go: `sum(tgbotapi_bot_idle_file_nodes{idle_ge="6h"}) / sum(tgbotapi_bot_tdlib_objects{type="file_node"})`, with the same ratio per bot. Go needs ≥0.9 for ≥7 days.
* R(T):
  * `sum(rate(tgbotapi_bot_idle_file_node_accesses_total{idle_ge="6h"}[1h]))`, also for 1h, 1d and 7d, plus `max_over_time` over 7 days.
  * The draft counts the first access after an idle period ≥ threshold, so the counter is exactly the restore count for T = threshold.
  * For the RAM tier, even 1,000/s costs only 0.1-0.2% of scheduler 0 (est.), so this tunes T and does not gate.
* The 194 MiB:
  * compare `sum by (bot) (tgbotapi_bot_file_registry_bytes)` and its `part` split with the user's 800 MiB and with `tgbotapi_bot_memory_bytes{part="tdlib"}`;
  * `tgbotapi_bot_tdlib_objects{type="file_node"}` against `{type="file_node_slot"}`;
  * FileReferenceManager size from the existing `tgbotapi_bot_tdlib_objects{type=~"file_reference_node|file_source|message_file_source"}`. The draft does not estimate their bytes.
  * One heap profile with allocation stacks (jemalloc prof or heaptrack) on a copy of a big bot.
* Record size:
  * `tgbotapi_bot_file_registry_bytes{part="file_references"} / tgbotapi_bot_tdlib_objects{type="file_node"}` gives only the mean heap chunk. Strings of 15 bytes or less count as 0.
  * A length histogram from the 4096-node sample needs a small addition to the draft.
  * Or measure `cold_records / file_node_cold` on the canary.
* Uptime against T: `quantile(0.5, tgbotapi_bot_instance_uptime_seconds)` and `increase(tgbotapi_tdlib_restarts_total[1d])`.
* min_nodes: the share of nodes held by small bots, `sum(tgbotapi_bot_tdlib_objects{type="file_node"} < 20000) / sum(tgbotapi_bot_tdlib_objects{type="file_node"})`.
* RSS on the canary: `tgbotapi_process_resident_memory_bytes`, `tgbotapi_heap_bytes` and their difference, on glibc and on jemalloc with `MALLOC_CONF=background_thread:true`. Watch D21 (memory-limit overshoot under decay).
* Scheduler 0 on the canary: `histogram_quantile(0.99, sum by (le) (rate(tgbotapi_scheduler_lag_seconds_bucket{scheduler="0"}[5m])))` and `max_over_time(tgbotapi_scheduler_max_lag_seconds{scheduler="0"}[1d])`.

**Offline experiments to run before the canary:**
* The driver with the real record (C2 plus fallback), verify-on-spill and compaction. Measure spill µs per node and restore p50/p99/max inside TDLib.
* An acceptance driver: a registry of ≥700k nodes with FromServer nodes, register_local merges, generate nodes, profile photos and sticker-set thumbnails; a cold 120-sticker getStickerSet with max blocking per event recorded; a delay-0 stress run under latency_ab; N≥10 large instances to test the per-thread budget.
* A close of an instance holding cold nodes (D4).

**Burst size per event** is not in the draft. For the RAM tier, 400 restores × 1-2.5 µs = 0.4-1.0 ms (est.). The offline acceptance test covers it. It mattered only for the rejected disk tier.

## 5. Minimal evidence set worth keeping (~963 KB total; listed in $SCRATCH/spillspec/evidence-unknowns/keep_list.txt)

**Reports:**

| File | Bytes |
|---|---:|
| $SCRATCH/spill/results/design.md | 37,858 |
| $SCRATCH/spill/results/crit_tdlib.md | 15,275 |
| $SCRATCH/spill/results/crit_perf.md | 23,047 |
| $SCRATCH/spill/results/research_feasibility.md | 19,685 |
| $SCRATCH/spill/results/research_memory.md | 19,874 |
| $SCRATCH/spill/results/research_compression.md | 22,150 |
| $SCRATCH/spill/results/research_io.md | 24,613 |
| $SCRATCH/spill/results/research_latency.md | 26,580 |
| $SCRATCH/spill/results/design.json | 45,735 |
| $SCRATCH/spill/results/critique_tdlib-correctness.json | 23,273 |
| $SCRATCH/spill/results/critique_performance-ops.json | 32,578 |
| $SCRATCH/arch/results/design.md | 40,795 |
| $SCRATCH/arch/results/disk.md | 21,836 |
| $SCRATCH/arch/results/crit_ops.md | 19,260 |
| $SCRATCH/arch/results/crit_perf.md | 7,199 |

The three JSON files duplicate the .md files and can be dropped.

**Prototype and feasibility:**

| File | Bytes |
|---|---:|
| $SCRATCH/spill/feasibility/proto/prototype.diff | 17,929 |
| $SCRATCH/spill/feasibility/proto/spill_proto.inc | 13,696 |
| $SCRATCH/spill/feasibility/proto/make_patched.py | 2,883 |
| $SCRATCH/spill/feasibility/proto/driver.cpp | 11,640 |
| $SCRATCH/spill/feasibility/proto/run_300k_final.txt | 3,157 |
| $SCRATCH/spill/feasibility/proto/run_300k.txt | 2,764 |
| $SCRATCH/spill/feasibility/proto/run_300k_rss.txt | 294 |
| $SCRATCH/spill/feasibility/proto/run_300k_file_shuffled.txt | 1,432 |
| $SCRATCH/spill/feasibility/callers_outside_files.txt | 953 |
| $SCRATCH/spill/feasibility/churn-FileManager.cpp.diff | 8,925 |
| $SCRATCH/spill/feasibility/churn-FileManager.h.diff | 2,457 |
| $SCRATCH/spill/feasibility/bench/results.txt | 2,342 |
| $SCRATCH/spill/feasibility/bench/node_bench.cpp | 15,183 |
| $SCRATCH/spill/feasibility/bench/index_bench.cpp | 1,844 |
| $SCRATCH/spill/feasibility/sizes/results.txt | 1,758 |
| $SCRATCH/spill/feasibility/sizes/sizes.cpp | 2,313 |
| $SCRATCH/spill/feasibility/sizes/sizes2.cpp | 3,759 |

**Memory model:**

| File or directory | Bytes |
|---|---:|
| $SCRATCH/spill/memory/fm_mem.cpp | 60,454 |
| $SCRATCH/spill/memory/flags.sh | 1,272 |
| $SCRATCH/spill/memory/trimlock.cpp | 2,202 |
| $SCRATCH/spill/memory/offsets.cpp | 2,301 |
| $SCRATCH/spill/memory/runs (whole directory) | 96,168 |

**Compression:**

| File or directory | Bytes |
|---|---:|
| $SCRATCH/spill/compression/compact.h | 13,318 |
| $SCRATCH/spill/compression/rec.h | 5,590 |
| $SCRATCH/spill/compression/gen.cpp | 14,128 |
| $SCRATCH/spill/compression/bench.cpp | 35,276 |
| $SCRATCH/spill/compression/bench2.cpp | 35,663 |
| $SCRATCH/spill/compression/encspeed.cpp | 1,164 |
| $SCRATCH/spill/compression/tdser.cpp | 6,990 |
| $SCRATCH/spill/compression/flags.sh | 952 |
| $SCRATCH/spill/compression/run_bench.sh | 636 |
| $SCRATCH/spill/compression/run_bench2.sh | 519 |
| $SCRATCH/spill/compression/run_bench3.sh | 782 |
| $SCRATCH/spill/compression/runs (whole directory) | 54,816 |

The 1.2 GB of fields_*.bin and tl_*.bin can be regenerated with `gen <out> 800000 <seed 1|2|3> mixed|media|randid`; research_compression.md says the md5 sums of regenerated files match.

**FpIndex benchmark and latency microbenchmarks:**

| File | Bytes |
|---|---:|
| $SCRATCH/spill/design/idx_bench.cpp | 7,363 |
| $SCRATCH/spill/design/idx_bench_run2.txt | 2,553 |
| $SCRATCH/spill/design/idx_bench_run3.txt | 1,984 |
| $SCRATCH/spill/latency/ab/summary.md | 1,814 |
| $SCRATCH/spill/latency/bench/restore_bench.cpp | 12,112 |
| $SCRATCH/spill/latency/bench/scan_bench.cpp | 6,402 |
| $SCRATCH/spill/latency/bench/run1.txt | 1,309 |
| $SCRATCH/spill/latency/bench/scan_run1.txt | 636 |

**Critique measurements:**

| File | Bytes |
|---|---:|
| $SCRATCH/spill/critique-performance-ops/bench2p.cpp | 36,460 |
| $SCRATCH/spill/critique-performance-ops/decay.cpp | 1,489 |
| $SCRATCH/spill/critique-performance-ops/decay_out.txt | 898 |
| $SCRATCH/spill/critique-performance-ops/je_default.txt | 8,755 |
| $SCRATCH/spill/critique-performance-ops/je_decay0.txt | 8,755 |
| $SCRATCH/spill/critique-performance-ops/partial_0.1.md | 3,697 |
| $SCRATCH/spill/critique-performance-ops/partial_0.3.md | 3,695 |
| $SCRATCH/spill/critique-performance-ops/tick.cpp | 1,697 |
| $SCRATCH/spill/critique-performance-ops/tick_out.txt | 207 |
| $SCRATCH/spill/critique-tdlib-correctness/eqcheck.cpp | 3,445 |
| $SCRATCH/spill/critique-tdlib-correctness/eqcheck.txt | 1,124 |

**Stage 0 draft:**

| File | Bytes |
|---|---:|
| $SCRATCH/s0-patchgen/p0003.diff | 18,553 (+219/−3 lines) |
| $SCRATCH/s0-patchgen/p0001-new-parts.diff | 7,668 |
| $SCRATCH/s0-patchgen/server.diff | 10,741 |

**My rerun:**

| File | Bytes |
|---|---:|
| $SCRATCH/spillspec/evidence-unknowns/proto/build_and_run.sh | 1,614 |
| $SCRATCH/spillspec/evidence-unknowns/proto/run.log | 9,318 |
| $SCRATCH/spillspec/evidence-unknowns/proto_erase/erase_timing.diff | 2,085 |
| $SCRATCH/spillspec/evidence-unknowns/proto_erase/run.log | 3,560 |

**Optional, for the rejected disk tier only:** latency/ab/*.txt, io/res/*.txt, the io sources and latency/fio/*.txt, about 87 KB in total.

**Do not keep:** io/data (4.7 GB), the compression .bin files, the binaries and the .o files.

## 6. Contradictions between reports, code and evidence

1. **jemalloc.** The spill design says "returned 215-319 MiB at once" (§0, §1, §3.14) without naming the configuration.
   * Those runs used decay 0 (research_memory.md:56).
   * Default jemalloc returned 0 at once (je_default.txt:66).
   * The arch design's S7 ("try jemalloc on the canary") repeats this without a configuration. It should say `background_thread:true` (decay_out.txt) and account for arch crit_ops D21.
2. **"malloc_trim returned 398 MiB"** (spill design §3.11) holds only after every stage and without interleaved allocations. With interleaving it returned 56.4 / 100.0 MiB (default_noise.txt:81, default_oldest_noise.txt:81).
3. **The arch design still uses "606 → about 72 MiB"** (§3 "Changes to the architecture plan"). The spill crit_perf re-derived 80-110 MiB at 95% cold, and 727-911 MiB of heap depending on where the 194 MiB lives. The arch design's own §4.3 uses 78 B per cold file, the critique's figure, while the spill design uses 76 B.
4. **The 72 MiB composite combines two different synthetic populations.**
   * The memory model behind 618 B per node has 0 profile photos.
   * The compression "mixed" set behind 35.2 B per record has 19.6% ProfilePhoto and 54.5% of records sharing identity with their predecessor.
   * The media-only set gives 38.7 B per record.
5. **Spill design §3.4 says "all six priorities are 0".** `main_file_id_priority_` is 1 for every remote node (FileManager.cpp:1795-1799 passes `static_cast<int8>(1)`; FileManager.h:169-176). The prototype's `is_idle` already checks only the five transfer priorities (spill_proto.inc), so the design text is wrong and the prototype is right.
6. **"pmc_changed_flag_ is never cleared for bots"** (spill design §3.4, research_feasibility) is wrong per crit_tdlib (FileManager.cpp:2579-2586).
7. **"HeapSampler attributes slabs exactly"** (spill design §3.7) is wrong: the attribution is a sampled, unbiased estimate (METRICS.md memory accounting).
8. **"1 ms × 100/s fails"** (spill design §1) is INCONCLUSIVE on p99: +1.070 ms, CI [+0.118, +1.298] (latency/ab/summary.md). This is relevant to the disk tier only.
9. **The prototype's 3-4 ms restore maximum** was attributed to device reads (research_feasibility). It comes from the side-map rehash; the RAM backend shows the same maximum (§3).
10. **The task text says the S0 diffs are "against the src-pr3 baseline and NOT applied there".**
    * server.diff is applied in src-pr3/telegram-bot-api.
    * p0003 and p0001-new-parts are against pristine TDLib.
    * build-pr3 is a hybrid (§1).
11. **Minor discrepancies:**
    * The spill design says "154 get_file_view( call sites"; callers_outside_files.txt says 138. My grep counts 142 textual uses outside files/ and 157 in all of td/telegram.
    * The arch design cites FileManager.cpp:559-563 for the CHECK; it is 560-564, with the CHECK at 562.
    * The spill design's "147-390 ms" trim stall: trimlock.txt says 136.9 / 380.2 ms.
    * Stage 0 was estimated at 80-120 lines; the draft is +219 lines (p0003) + 62 (0001 parts) + 111 (server).
12. **The arch crit_perf defect 20 is valid.** The arch design costs the spill as restores only (≈10 µs/s). The sweep and compaction take up to 1% of each TDLib thread under S1.

## 7. Not verified

* That src-pr3/td is bit-identical to bc9c263. There is no .git; content, version and the pin are consistent.
* Production figures: 800 MiB, 546 MiB, 700,056 nodes, the 95% idle share and the allocator in use.
* C2 restore and verify-on-spill cost inside TDLib.
* The behaviour of the build-pr3 hybrid binary at runtime; I inferred it from the code and did not run it.
* The arch design's disk and multi-process measurements. They were outside this task, beyond the numbers the spill depends on.

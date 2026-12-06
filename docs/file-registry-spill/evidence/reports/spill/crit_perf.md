# Critique of the design from a performance and operations angle

Label: critique-performance-ops. Evidence directory: `$SCRATCH/spill/critique-performance-ops/`. I did not write REPORT.md because the harness refuses report files from subagents, so this text is the report. Source paths are relative to `src-pr3/` unless they say otherwise. "(est.)" marks an estimate; every other number is a code reference, a measurement by the research labels (cited by file), or one of my own measurements (§8).

## 0. Verdict

The core direction holds up under this lens: shrink the indexes, keep cold nodes as compact records in RAM, and keep the disk off the hot path. My own checks confirm the stage arithmetic. Seven things still need to change before the design is quoted or built:

1. **The headline forecast is not established.**
   * "Registry ≈72-78 MiB, heap ≈720 MiB if the 800 MiB is right" comes from a model that explains only 606 of the 800 MiB.
   * Where the missing 194 MiB (290 B per node) lives decides the result: 82, 96 or 266 MiB of registry, i.e. a heap of 727-911 MiB (est., §1.3).
   * The result also depends linearly on the cold share: each percentage point of nodes that stays hot costs 3.9 MiB.
2. **The RSS evidence is cherry-picked, and the jemalloc result depends on a non-default setting.**
   * The "malloc_trim returned 398 MiB" figure needs every stage, plus trim, plus a heap with no other objects interleaved. With interleaving the same run returned 56-100 MiB.
   * Under jemalloc's default configuration the spill returned 0 MiB at once (my run). An idle process never got it back; the memory came back only once background_thread was enabled or after about 15-20 s of allocation activity.
3. **The spill budget is per instance, not per process.**
   * Each large instance may take 1 ms of every 100 ms. Ten instances spilling at once are the measured "1 ms × 100/s" configuration: p99 +1.07 ms against an allowance of 0.5 ms (verdict INCONCLUSIVE).
   * How often the sweep scans is not specified. If it scans continuously, that load is permanent.
4. **The design overstates the latency-gate verdicts, and the disk guard measures the wrong quantity.**
   * "1 ms × 100/s fails" is in fact INCONCLUSIVE.
   * Share of blocked time does not predict harm. 87 µs × 1000/s blocked 8.8% of scheduler 0 and was INCONCLUSIVE on p99 (point estimate +0.06 ms). 10 ms × 1/s blocked only 1.12% and FAILED p99.9.
   * A guard set at 1% of wall time admits configurations that failed the gate.
5. **Stage 4 (the disk tier) should be deleted, not gated.**
   * It saves at most about 22 MiB per 665k records.
   * Its page cache is charged to the container's cgroup until reclaim, so container memory may not fall at all.
   * Under memory pressure, evicted pages turn into synchronous device reads on scheduler 0.
   * Read errors kill every bot in the process.
   * It shares a file system with td.binlog, whose write errors are fatal (tddb/td/db/binlog/Binlog.cpp:416, 431-438).
   * Its tmpfs check is bypassed by overlayfs (measured), and O_TMPFILE needs kernel 6.10 or later on overlayfs.
6. **Rollout and rollback are under-specified.**
   * Stages 1-2 have no runtime switch, and an FpIndex equality bug sends the wrong file to users.
   * The new TDLib options persist in td.binlog.
   * The new counters reset at every graceful restart, which breaks the fork's metric semantics.
   * The acceptance test (latency_ab.py, offline bots with tiny registries) cannot exercise restores of a 700k-node registry.
7. **The restart benefit is overstated.**
   * The design says memory restarts become "8.5x rarer".
   * Under the user's own snapshot, if all memory grows with the number of files, the gain is about 2x (est.).

---

## 1. The memory savings, re-derived

### 1.1 Stage arithmetic (reference workload, memory/runs/default.txt)

| Step | Design | Re-derived from the measured components | OK? |
|---|---:|---|---|
| Stage 1 | -53.9 | FileIdInfo chunks 21.9 + key copies of `file_reference_` 32.0. The 8 B inline FileIdInfo replaces the 8 B `unique_ptr` slot (FileManager.h:830-834; `file_info_` is dead under `STORE_FILE_INFO = false`, FileManager.h:651) | yes |
| Stage 2 | -110.1 | remote map nodes 106.8 + local index 20.3 = 127.1, minus FpIndex 806,063 keys × 22.1-22.4 B = 17.0-17.2 (design/idx_bench_run2/3.txt) | yes |
| Stage 3 | -369.7 | -392.0 nodes freed (measured) + 22.3 of C2 records (35.2 B × 665,053) | the record part is optimistic (§1.2) |
| Residual | 72.5 | hot nodes 20.6 + slots and FileIdInfo 11.6 + FpIndex 17.0 + C2 22.3 = 71.5 | yes |

Per file: cold ≈ 78.2 B and hot ≈ 660.9 B, counting 1.023 FileIds and 1.15 slots and keys per node. The design's "hot = 618 + 31 B" leaves out FileIdInfo.

### 1.2 What the stage table leaves out (Stage 3)

* **Order of records in the store.**
  * C2's 35.2 B/rec assumes records are stored in registration order.
  * The design appends re-spilled nodes (restored, then cold again) and compacted records to the open block, which breaks that order.
  * I measured it with a copy of bench2 that moves a fraction of the records out of order:

    | Records out of order | C2 4 KiB B/rec |
    |---|---:|
    | 0% (design) | 35.2 |
    | 10% | 39.2 |
    | 30% | 46.9 |
    | 100% (compression label) | 63.4 |

  * For 665k records that is 22.3 / 24.9 / 29.7 / 40.2 MiB.
* **Compaction slack.**
  * Compaction starts at 50% live, so the store can hold up to 2x its live bytes: ≤59.5 MiB at 46.9 B/rec (est., worst case).
  * The design's "garbage is small" holds only if few cold nodes are restored. Nothing measures that before Stage 0.
* **Cold share.** The design assumes 95% cold. Registry by cold share (est., linear):

  | Cold share | Registry |
  |---|---:|
  | 95% | 72.5 MiB |
  | 90% | 92.0 MiB |
  | 80% | 130.9 MiB |
  | 50% | 247.6 MiB |

* **Combined (est.).** On the reference workload the registry lands at 80-110 MiB at 95% cold, not 72.5 MiB.

### 1.3 The 800 MiB baseline: the forecast depends on where the unexplained 194 MiB lives

* The model gives 606.2 MiB, against the user's 800 MiB: 193.8 MiB, or 290 B per node, is unexplained.
* The user's "546 MiB of FileNodes" is 817.8 B/node. That is within 0.14% of the 816.7 B/node that FileManager code itself allocates (node, index nodes, key copies, FileIdInfo; memory/runs/default.txt line 29). The production profile may therefore have attributed memory by allocation site.

| Where the 194 MiB lives (hypothesis) | Registry after Stages 1-3 (est.) | Whole heap (est.) |
|---|---:|---:|
| (i) bigger nodes (strings), freed by spilling | 82 | 727 |
| (ii) about 925k live nodes, per-node cost as modelled | 96 | 741 |
| (iii) structures the model does not contain, untouched by any stage | 266 | 911 |
| design's claim | 72-78 | ≈720 |
| user's forecast (spill only) | 297 | 943 |

Under (iii) the design beats the user's forecast by only about 30 MiB. Stage 0 has to locate the 194 MiB before any savings are quoted. Until then the headline should be the range 727-911 MiB, not 720.

### 1.4 RSS: what the evidence actually shows

* **glibc, today's layout.** Freeing 392 MiB moved RSS by +0.0 MiB; malloc_trim returned 2.3 MiB in 282 ms (default.txt lines 64-69).
* **The design's "malloc_trim returned 398 MiB" (cited in §3.11 Stage 1).** That is default.txt line 81. It is measured after the spill, after destroying the maps, after inlining FileIdInfo, plus a trim, on a heap with no other objects interleaved. With interleaving (`--noise`), the same final step returned **56.4 MiB** (random selection) and **100.0 MiB** (oldest first) (default_noise.txt:81, default_oldest_noise.txt:81). In production every bot's objects share scheduler 0's arena, so the interleaved case is the relevant one. Stage 1 alone returns no RSS.
* **jemalloc: my measurement, same fm_mem workload.**

  | Configuration | RSS right after the spill |
  |---|---|
  | `dirty_decay_ms:0,muzzy_decay_ms:0` | -226.9 MiB |
  | default | -0.0 MiB |

  Total CPU was the same in both: user 3.68 s, sys 0.79 / 0.80 s.
* **jemalloc over time: synthetic test, 700k × 464 B, 95% freed.**

  | Configuration | RSS after the free |
  |---|---|
  | default, idle | stays at 428 MiB for 30 s |
  | default, with light allocation activity | 294 MiB at 20 s |
  | `background_thread:true` | 328 MiB at 5 s, 205 MiB at 10 s, also when idle |

  * In production the purging in the default mode happens on the allocating thread, i.e. on scheduler 0.
  * Recommended setting: `MALLOC_CONF=background_thread:true`, not decay 0.
* **Slab size (est.).** 64 KiB slabs cannot reuse the 480 B holes that freed nodes leave in glibc. Blocks of 4 KiB fit coalesced holes more often.

### 1.5 Restarts and growth

* The design says memory-triggered restarts become rarer "by about that ratio" (908/107 = 8.5x).
* That holds only if the registry is the only thing that grows. The user's registry is 800 of 1,445 MiB (55%).
* If all of the heap grows with the number of files, the gain is 1,445 / (645 + 75) ≈ 2.0x (est.).
* Media objects, users and chats are never freed (RESTARTS.md "Why memory grows"), so they become the main source of growth.
* The cold residue (~78 B per file) also grows without bound. At 10M files it reaches about 745 MiB (est.).

---

## 2. Latency and CPU on scheduler 0

### 2.1 Restores from RAM

* Measured pieces: C2 decode cold p50 0.85 / p99 2.41 µs; restore inside TDLib with the TL record p50 1.01 / p99 2.13 µs.
* A full C2 restore inside TDLib was not measured.
* A cold 400-node getStickerSet costs 0.34-0.40 ms at p50 and 0.85-0.96 ms at p99 (est.). That is at the design's own 1 ms per-event limit, so it needs an acceptance test.

### 2.2 The gate verdicts are overstated (latency/ab/*.txt, the tool's own verdict lines)

| Configuration | Share of scheduler 0 blocked | Design says | Tool's verdict |
|---|---:|---|---|
| 1 ms × 10/s | 1.14% | passes | p99 PASS (+0.17, CI [0.075, 0.445]); p99.9 INCONCLUSIVE |
| 1 ms × 100/s | 11.05% | fails | p99 **INCONCLUSIVE** (+1.07, CI [0.118, 1.298]) |
| 2 ms × 20/s | 4.36% | fails | p99 FAIL (+1.39, CI [1.309, 1.506]) |
| 10 ms × 1/s | 1.12% | fails | p99.9 FAIL (+5.72); p99 INCONCLUSIVE |
| 87 µs × 1000/s | 8.81% | — | p99 INCONCLUSIVE (+0.06, CI [-0.136, +0.691]) |
| 400-read burst at about 1.1/s | 2.73% | fails | p99.9 FAIL (+29.3), stalled probes FAIL (+1.83%) |

* p99.9 is INCONCLUSIVE in almost every run with 6 rounds.
* The per-event 1 ms rule is supported by point estimates and the latency label's model, not by gate PASS results.

### 2.3 The spill sweep

* **The budget is per instance.**
  * §3.5 gives each FileManager its own 100 ms timer with ≤1 ms of work. All instances run on scheduler 0 (docs/architecture/README.md:80).
  * With N large instances spilling at once, the load is 1 ms × 10N/s, i.e. N% of scheduler 0. N=10 equals the 1 ms × 100/s configuration above (p99 point estimate +1.07 ms against an allowance of 0.5).
  * When spills happen at once: every instance starts with the process, and nodes registered in the same burst become eligible in the same minute, T later.
* **How often the sweep scans is undefined.**
  * A full pass costs 6-7.7 ms when nodes sit in allocation order, and about 49 ms when they are scattered (latency/bench/scan_run1.txt; the second figure is an estimate).
  * If passes run back to back, each instance takes 1% of scheduler 0 forever.
  * With cold slots tagged, a pass reads 806k slots plus 35k hot nodes: about 4 ms (est.). One pass per epoch minute would cost about 0.007%.
* **Timer cost.**
  * I measured empty 100 ms TDLib actor timers on one scheduler thread (tick_out.txt):

    | Actors | Share of one core | Per tick |
    |---|---:|---:|
    | 100 | 1.09-1.15% | 11.0-11.6 µs (wake-ups dominate) |
    | 1000 | 1.57-1.69% | 1.58-1.70 µs |

  * The design does not say whether instances below `min_nodes` arm the timer.
* **`min_nodes = 20000` is per instance.**
  * The small bots it exempts may hold most of the registry: 500 bots × 15k nodes would be about 6.5 GiB at 908 B per node (est.).
  * The reason given ("small bots pay nothing") is not quantified. The fixed cost per instance is one block or slab plus a timer.

### 2.4 Per-disk table and disk guard (§3.8, §3.12)

* **The table mixes two sources.**
  * Its latency column uses vendor QD1 figures: NVMe 45 µs, SATA 77 µs.
  * Its capacity columns use the latency label's ranges of 80-150 and 150-500 µs.
  * At 45 µs the limits are 222/s and 22 per event; the table says 140-220/s and 7-14. At 77 µs they are 130/s and 13; the table says 67-130/s and 2-6.
  * The averages are not the binding limit anyway. The tails are: p99.99 33.4 ms under writes, and one stall of ≥1.7 s.
* **`disk_budget_percent` = 1% of wall time over 60 s cannot enforce the gate.**
  * 10 ms × 1/s (1.12%) FAILED p99.9. A 400-read burst at 2.73% FAILED. 87 µs × 1000/s at 8.8% was INCONCLUSIVE on p99 (point estimate +0.06 ms).
  * Harm follows blocking per event, not the time share.
  * After the guard trips, blocks already on disk are promoted "as memory allows", i.e. read synchronously on next access, so stalls continue.

### 2.5 Compression CPU

I agree with "no codec, no adaptation":
* Encode costs ≤1 µs per record.
* An optional LZ4 per block costs about 6.8 µs to compress a 4 KiB block (602 MB/s) and 2.67 µs cold to decompress per restore (compression/runs/bench2_c2_mixed_seq.md).
* Codecs that adapt to CPU load or disk type would make behaviour non-reproducible for no measurable gain.

---

## 3. Disk tier (Stage 4): operations

| Issue | Evidence |
|---|---|
| The saving may be zero at container level | ≤22.3 MiB per 665k records (5,715 blocks of 4 KiB). Page cache of the spill file is charged to the memory cgroup (io: 512 MiB written gave memory.usage 526 MiB). A small, recently written file stays cached until pressure, so container memory does not fall until reclaim |
| Memory pressure turns into stalls | Under pressure the cached pages are evicted first, and every miss becomes a synchronous pread on scheduler 0, exactly while the container is short of memory |
| The fork's limits cannot see it | `--tdlib-restart-memory-limit-mib` compares RSS (ClientManager.cpp:373), which excludes unmapped page cache; HeapSampler counts heap only. So the fork's restart logic and the cgroup disagree |
| Disk full kills the process | TDLib aborts on binlog write or sync errors: `r_written.ensure()` and `LOG_IF(FATAL, ...) "Failed to flush binlog"` (tddb/td/db/binlog/Binlog.cpp:431-438), "Failed to sync binlog" (:416, :672). A spill file in `--dir` competes with td.binlog for space |
| Preallocation is oversized | `fallocate` in 64 MiB steps per instance, while one instance needs ≤23 MiB: N × 64 MiB, invisible to `du` (io: O_TMPFILE "showed only in df") and to `tgbotapi_bot_storage_bytes` |
| Kubernetes ephemeral-storage limits | A `du`-style walk cannot see an unlinked file; quota-based accounting would see it. Kubelet behaviour depends on its configuration (not verified here) |
| The tmpfs check is bypassable (measured) | `statfs` on an overlay whose upper directory is on tmpfs returns 0x794c7630 (overlay), not 0x01021994 (tmpfs), and O_TMPFILE succeeds there (fsck_out.txt). The file would live in RAM as shmem |
| overlayfs needs a recent kernel | O_TMPFILE works on overlay on this 6.18 kernel (measured). Overlayfs gained tmpfile support in the 6.10 merge window ([overlayfs pull for 6.10](https://lkml.iu.edu/hypermail/linux/kernel/2405.2/05667.html)), so older host kernels likely refuse it (not verified). The Docker image's `TELEGRAM_TEMP_DIR=/tmp/telegram-bot-api` is on the container layer (Dockerfile) |
| Read errors | Fatal by construction (FileManager.cpp:560-564): one EIO takes every bot in the process down, to save ≤22 MiB per large bot |
| I/O on the GC scheduler | Scheduler 2 also runs `malloc_trim`, which stalls 147-390 ms (memory/runs/trimlock.txt), plus container destruction and temp-file unlinks (README.md:105). fdatasync tails (p99.9 6.1 ms per 1 MiB batch; io) would delay it |
| `RWF_NOWAIT` (measured) | Returns EAGAIN for a cold page on ext4 and EOPNOTSUPP on overlay and tmpfs. It could count misses before they block on ext4, but it cannot avoid them: the accessor cannot fail |

Conclusion: drop Stage 4. If it is ever revisited, it needs:
* a dedicated local ext4 or XFS volume, with an allowlist of `statfs` magics (not a tmpfs denylist);
* a free-space reserve check and a process-wide size cap;
* a dedicated I/O thread;
* a guard on blocking per event;
* asynchronous promotion of all disk blocks back to RAM when the guard trips.

---

## 4. Interplay with graceful restarts and memory limits

* **The RSS trigger restarts by heap.**
  * When RSS exceeds `--tdlib-restart-memory-limit-mib`, the server restarts the bot with the most accounted heap (ClientManager.cpp:371-379).
  * On glibc, spilling lowers accounted heap but not RSS, so the trigger keeps choosing victims by heap and freeing little RSS. The rate is bounded by cooldown and min uptime.
  * The problem exists today (RESTARTS.md "heap fragmentation"); spilling widens the gap.
  * On glibc the per-bot heap limit is the meaningful one. With jemalloc plus background_thread, RSS follows the heap.
* **T against instance uptime.**
  * Nothing spills before T after an instance starts.
  * With `--tdlib-restart-interval-seconds` or restarts shorter than T (first guess 21600 s), spilling never runs.
  * `idle_ratio` captures this implicitly; the forecast should use `tgbotapi_bot_instance_uptime_seconds`.
* **Accounting.**
  * HeapSampler attribution of slabs is unbiased but statistical (σ ≈ √(T·mem), METRICS.md:212-214), not "exact" (§3.7).
  * Slabs that are never freed back to malloc stay charged to the bot after a mass restore.
* **Positive side effect (est.).** Destroying an instance on scheduler 2 (FileManager.cpp:1334-1337) frees far fewer allocations with a cold store (7.38 allocations per node today, default.txt:27). That should shorten restart teardown and contention for the main arena lock.

---

## 5. Configuration, rollout and rollback

* **Options persist in td.binlog.**
  * Custom TDLib options need the `x` prefix (OptionManager.cpp:1081-1102), or else a patch to OptionManager.cpp, which is a file outside the planned td-patch 0003.
  * `x` options are stored persistently. The server must reset them to empty when its flag is absent, exactly as it does for `message_unload_delay` (Client.cpp:9776-9786).
  * FileManager has to re-read them each tick; there is no change callback.
* **The off switch is ambiguous.** `delay=0` means "off" in §3.16 but also names the stress mode. Use separate options.
* **No runtime switch for Stages 1-2.**
  * An FpIndex fingerprint over the wrong set of fields merges different files: the bot sends the wrong media. That is user-visible and irreversible, even though FileIds are ephemeral and a graceful restart clears the state.
  * The planned "differential test in debug builds" never sees production key distributions.
* **Canary granularity.** Spill options apply process-wide. Per-bot enablement would limit correctness risk; CPU risk on scheduler 0 stays shared.
* **Rollback of Stage 3.**
  * Turning it off leaves records cold, which is fine.
  * Full rollback for a bot is option off plus `?restart=<bot_id>` (RESTARTS.md). Today that needs a runtime toggle that does not exist.
* **Acceptance tests are too small.**
  * latency_ab.py uses "two offline test bots", with a load of getMe/getWebhookInfo/getChatMember/getFile (test/verify/latency_ab.py:10-17).
  * A delay-0 stress run there restores almost nothing.
  * Required: a registry of ≥700k nodes (feasibility driver with fake auth); a load heavy in files (getFile on old file_ids, sending by file_id, a cold 120-sticker getStickerSet); and N≥10 large instances to test the global budget.
* **Metric semantics.**
  * Changing `tdlib_objects{type="file_node"}` from slots to live nodes silently shifts existing dashboards by 13%.
  * New TDLib-side counters reset at every graceful restart, and once-a-minute polling loses the last minute. The fork guarantees "Metrics of a bot are kept by ClientManager, so they aren't reset by graceful restarts" (METRICS.md:33-34), so ClientManager must accumulate the deltas.

## 6. Monitoring gaps

The design's list is good. It lacks:
* scheduler-0 time spent in spill and compaction, process-wide and per bot;
* the maximum blocking per event (per minute) for restores. `restore_seconds_total` gives only the mean, while the rule is per event;
* bytes of slabs free versus held;
* the share of the C2 store out of order (`cold_dead` covers only dead records);
* alert rules: `spill_verify_failures_total > 0`; `tgbotapi_scheduler_max_lag_seconds{scheduler="0"}` regression; maximum restore per event > 0.5 ms.

The statistics poll is already spread over its period (ClientManager.cpp:216-228), so the 0.3 ms of sampling per instance does not burst.

## 7. Verified as correct

* The per-component memory numbers and the stage sums (§1.1).
* RAM-tier restore costs.
* No malloc_trim in the sweep (147-390 ms stalls).
* No codec, and no adaptation to CPU or disk.
* The eligibility rules and the "restore never evicts" invariant (not re-checked here; outside this lens).
* The counter bugs in td-patch 0001 (lines 200-201).
* Graceful restarts remain the backstop.

## 8. My measurements (commands run in the evidence directory)

| Check | Command | Output |
|---|---|---|
| jemalloc, default vs decay 0 | `LD_PRELOAD=libjemalloc.so.2 [MALLOC_CONF=dirty_decay_ms:0,muzzy_decay_ms:0] taskset -c 2 ../memory/fm_mem --no-blobs` | default: RSS 605.9 → 621.0, "delta free spilled nodes RSS -0.0 MiB". Decay 0: 605.9 → 390.8, -226.9 MiB. user 3.68 / 3.68 s, sys 0.79 / 0.80 s (je_default.txt, je_decay0.txt) |
| jemalloc release over time | `./decay idle\|active` with and without `MALLOC_CONF=background_thread:true` | default idle: 428.1 MiB for 30 s. Default active: 294.2 MiB at 20 s. background_thread: 205 MiB at 10 s, idle or active (decay_out.txt) |
| C2 with records out of order | `taskset -c 3 ./bench2p fields_mixed.bin tl_rel_mixed.bin tl_abs_mixed.bin 100000 c2 partial:F 0` | 4 KiB stored: F=0.1 → 39.2 B/rec, F=0.3 → 46.9 B/rec (partial_0.1.md, partial_0.3.md); baseline 35.2, shuffled 63.4 |
| File-system probe | `./fsck <ext4> <tmpfs> <overlay on tmpfs> <overlay on ext4> /dev/shm` | Overlay on tmpfs: f_type 0x794c7630, O_TMPFILE ok. RWF_NOWAIT: EAGAIN on cold ext4, EOPNOTSUPP on overlay and tmpfs (fsck_out.txt) |
| Actor timer cost | `taskset -c 1 ./tick N 0.1` | 100 actors 1.09-1.15% of a core (11.0-11.6 µs/tick); 1000 actors 1.57-1.69% (1.58-1.70 µs/tick) (tick_out.txt) |
| Gate verdicts | `grep PASS\|FAIL\|INCONCLUSIVE latency/ab/*.txt` | table in §2.2 |
| Arithmetic | python, in the session | §1.2-1.5 and §2.3 figures |

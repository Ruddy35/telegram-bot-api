I measured that isolation fixes the latency objection to a disk tier for cold FileNodes, but not the payoff objection. Process isolation also limits crash damage; thread isolation does not.

# Disk tier for cold FileNodes when each bot (or a small group of bots) has its own TDLib thread or process

Label: disk. All files are in `$SCRATCH/arch/disk/` (written E below). Nothing in /home/user/telegram-bot-api was modified. "(est.)" marks an estimate. Every latency number and the page-cache test were measured under the bench lock (§6). Model and payoff numbers are arithmetic.

## 0. Verdict

* **Isolation removes the main latency objection, for local SSDs only.**
  * A disk read on a TDLib thread delays only the TDLib-bound requests of the bots on that thread.
  * Measured: a bot in another process saw no change. A bot on another TDLib thread of the same process (TDLib-groups prototype) also saw no change.
  * Bot-API-only requests (getMe) of the stalled bot itself saw no change either.
* **The stalled bot pays the full duration D of each blocking event.**
  * Its own requests that arrive during an event wait for the rest of it. The model `extra(q) = D·(1-(1-q)/ρ)` matched the measurements within 1-3 ms for bursts.
  * Under isolation ρ is only that bot's own blocked share, so the per-event duration D becomes the binding number.
* **Proposed per-bot gate:** D ≤ 10 ms per event and ρ ≤ 1% per TDLib thread.
  * 10 ms is below one round trip to the nearest Telegram DC (≈12 ms average reported near Amsterdam, §1.3).
  * The status-quo gate (p99 +0.5 ms, p99.9 +1 ms for all bots) is no longer needed, because a stall hits only the bot that caused it.
* **Per disk under this gate:**
  * Local NVMe and SATA SSD pass, provided bursts use packed blocks or a batched prefetch.
  * Serial 400-read bursts fail: 32 ms on NVMe and 80 ms on SATA were measured.
  * Network disks (io2, gp3) pass only for rare single reads. Bursts are bound by their IOPS caps.
  * HDD fails: 12 ms per read, and seconds per burst.
* **Crash damage: only processes limit it.** A read error stays fatal.
  * `FileNodePtr::get` CHECKs (td/telegram/files/FileManager.cpp:559-563).
  * TDLib builds with `-fno-exceptions` (td/CMake/TdSetUpCompiler.cmake:53), so a failed restore cannot unwind.
  * A failed read therefore kills the whole process: all bots for status quo or M threads, N/K bots for K processes, one bot for one bot per process.
* **The payoff is still small.**
  * The disk tier moves only the compact record (35.2 B per cold file): 32 MiB per 1M files of one bot at 95% cold (est.).
  * That is 9-16% of the remaining memory per file once media objects are counted.
  * It makes memory-limit restarts only 1.10-1.19x rarer.
  * Graceful restarts already release everything (registry, media, users), delaying the bot's requests by ≤0.52 s (VERIFICATION.md:34).
  * Saving 1 GiB in one bot instance needs ≥32M cold files (est.).
* **Decision: still do not build the disk tier.**
  * Build Stages 1-3: inline FileIdInfo, the fingerprint index and the compact RAM tier.
  * Use isolation to make each bot's RAM-tier budget its own.
  * Revisit the disk tier only for single-bot processes on local NVMe or SATA SSD, with ≥30M cold files per instance, where restarts are not acceptable. §5 is the minimal safe design for that case.

## 1. Latency budget, re-derived

### 1.1 What isolation changes

* **Status quo.**
  * Every Td runs on scheduler 0 (telegram-bot-api/Client.cpp:8979-8980). The blocked share of that thread is the sum over all bots, and one bot's burst or device tail freezes every bot.
  * Example (model.txt, est.): 100 bots, each with 1 NVMe read/s and one serial 400-read burst per 10 min. The thread is blocked 1.33% of the time, and every bot gets p99.9 +26 ms.
* **K=10 processes.** The same load gives ρ = 0.13% per thread and p99.9 +0.03 ms.
* **One bot per thread or process.** ρ = 0.013% and p99.9 +0. Only the bot's own requests that coincide with its own burst wait up to 32 ms.
* **With a batched prefetch.** Even the status quo would see p99.9 +0.07 ms in this example (est.). Isolation still matters for device tails, read errors and unbatched code paths.

### 1.2 What the stalled bot itself sees (measured, §2)

Model: `P(extra > x) = ρ·(1-x/D)`; a bounded stall at quantile q adds `D·(1-(1-q)/ρ)` when ρ > 1-q.

| Run | D | ρ | Bot A p99, measured / model | Bot A p99.9, measured / model |
|---|---:|---:|---|---|
| NVMe 400-read serial burst at 1/s | 32 ms | 3.0% | 23.81 / 22.8-23.0 ms | 32.8-33.3 / 34.1 ms |
| 1 ms × 400 at 0.1/s | 400 ms | 2.7% | 256 / 254 ms | 389 / 388 ms |
| HDD 12 ms × 1/s | 12 ms | 0.9-1.2% | 3.55-3.90 / 1.5-3.1 ms | 12.7-13.3 / 13.9-14.2 ms |

* At high ρ, stalls cluster and the model becomes a lower bound: HDD 12 ms × 10/s measured p99.9 33.8 ms against 15.1 ms.
* The maximum always equals D plus the baseline, so the stalled bot's worst request is delayed by the whole event.

### 1.3 Compared with the latency the bot already has

* **Requests answered locally by TDLib** (offline, measured): getChatMember p50 1.3 ms, p99 1.5-1.7 ms, p99.9 3.2-4.6 ms on the main thread. On a TDLib-group thread: p50 0.2 ms, p99 0.4-0.5 ms.
  * Side observation: the main-thread figures include up to ~1 ms of wake-up delay in the first 600 s (docs/architecture/README.md:103, "spins at about 1 kHz").
* **Requests that go to Telegram** (we cannot measure them offline):
  * Bot API calls average about 12 ms when hosted near Amsterdam; pings from outside Europe are 150-200 ms ([dev.to, Modr8](https://dev.to/imthedeveloper/optimising-your-telegram-bot-response-times-1a64)).
  * Telegram DCs: DC2/DC4 in Amsterdam, DC1/DC3 in Miami, DC5 in Singapore ([Pyrogram docs](https://docs.pyrogram.org/faq/what-are-the-ip-addresses-of-telegram-data-centers); not confirmed by Telegram).
  * Amsterdam to Miami is about 7,100 km, so the fiber round trip is at least 71 ms (est.).
  * So a bot's Telegram-bound requests take about 10-30 ms near its DC, and 100-250 ms for far DCs or far servers (est.).
* **Hence the gate.**
  * D ≤ 10 ms adds at most one round trip of the nearest DC to a Telegram-bound request. It turns a ~1 ms local answer into ≤11 ms.
  * ρ ≤ 1% keeps the bot's own p99 unchanged.
  * A looser 30 ms limit would admit single HDD reads at ≤0.8/s and serial NVMe bursts of ≤400 reads. It would not admit SATA, network-disk or HDD bursts.

## 2. Measurements (all under the bench lock)

### 2.1 Setup

* Two server processes per run, each a build-pr3 Release binary with `E/stall2.so` preloaded.
* **Process S** has bots A and A2. The injector blocks its main thread, i.e. scheduler 0, where all Td run.
* **Process C** has bot B and no stalls.
* **Mode mt** runs one process of the TDLib-groups prototype with `--tdlib-threads=2` and `TBA_TDLIB_GROUP_POLICY=hash`.
  * A and A2 are in group 0 (main thread, stalled); B is in group 1 (its own TDLib thread). The log confirmed "Assign TDLib group 1 to 136817688".
  * The binary is a snapshot of arch/multithread/bin, at E/mtbin.
* **Load.** Per bot, two open-loop generators (E/lg, copied from arch/baseline/lg.c) with separate connection pools:
  * getMe (Bot API only), 300/s;
  * getChatMember (TDLib-bound), 300/s.
  * Latency is measured from the scheduled time. Each run is 30 s plus 3 s of warm-up.
* **Stall model.** E/stall2.c uses Poisson events (periodic for the 400-read bursts). Each read is emulated by an exact sleep-plus-spin of L µs. The measured max event matched D (for example 32.06 ms for 400 × 80 µs).
* **Columns.** "cm" is getChatMember and "me" is getMe; latencies are in ms.

### 2.2 Results

| Run | D ms | Blocked | A cm p99 / p99.9 / max | A2 (same thread) p99 / p99.9 | B (other process or thread) p99 / p99.9 | A me p99 |
|---|---:|---:|---|---|---|---:|
| none (3 runs) | - | - | 1.50-1.74 / 3.20-4.61 / 5-16 | 0.79-1.62 / 3.10-3.94 | 1.55-1.84 / 3.42-4.86 | 0.27-0.30 |
| NVMe 80 µs × 100/s (repeat) | 0.08 | 0.82% | 1.79 / 3.74 / 5.9 | 1.74 / 3.62 | 1.79 / 3.81 | 0.38 |
| NVMe 80 µs × 1000/s | 0.08 | 8.1% | 0.79 / 3.42 / 8.6 | 1.57 / 3.20 | 1.58 / 3.55 | 0.33 |
| NVMe 4-read burst at 1/s (repeat) | 0.32 | 0.04% | 1.60 / 3.23 / 8.2 | 1.63 / 3.65 | 1.60 / 3.58 | 0.31 |
| NVMe 400 serial at 1/s (2 runs) | 32 | 3.0% | 23.81 / 32.8-33.3 / 33 | 23.0-23.8 / 32.8-33.3 | 1.79-1.82 / 3.68-3.78 | 0.33-0.40 |
| NVMe 400 batched, modelled as 0.88 ms at 1/s (clean run) | 0.88 | 0.08% | 2.18 / 5.12 / 9.7 | 2.11 / 5.25 | 2.50 / 4.86 | 0.51 |
| SATA 200 µs × 100/s | 0.2 | 2.1% | 1.65 / 3.65 / 7.5 | 1.70 / 3.65 | 1.70 / 4.93 | 0.35 |
| SATA 500 µs × 10/s | 0.5 | 0.55% | 1.90 / 4.61 / 8.1 | 1.71 / 5.12 | 1.90 / 10.88 (machine noise) | 0.33 |
| SATA 400 serial at 0.2/s | 80 | 1.1% | 24.06 / 77.8 / 83 | 23.55 / 76.8 | 1.50 / 3.58 | 0.30 |
| SATA 400 batched, modelled as 4.64 ms at 1/s | 4.64 | 0.44% | 2.27 / 5.76 / 13.6 | 2.98 / 6.53 | 1.97 / 4.54 | 0.41 |
| Network 1 ms × 10/s (2 runs) | 1 | 1.0% | 1.90-2.34 / 2.98-6.02 / 8-19 | 2.05-2.14 / 3.58-6.34 | 1.55-1.90 / 3.55-4.42 | 0.32-0.33 |
| Network 1 ms × 100/s | 1 | 10.3% | 3.20 / 6.91 / 20 | 3.17 / 8.70 | 1.65 / 3.71 | 0.35 |
| Network 2 ms × 4 at 1/s | 8 | 0.8% | 2.94 / 8.32 / 9.3 | 2.43 / 8.70 | 2.18 / 4.99 | 0.28 |
| Network 1 ms × 400 at 0.1/s | 400 | 2.7% | 256 / 389 / 401 | 258 / 393 | 1.62 / 3.55 | 0.37 |
| HDD 12 ms × 1/s (2 runs) | 12 | 0.9-1.2% | 3.55-3.90 / 12.7-13.3 / 15-25 | 3.58-4.80 / 12.9-13.1 | 1.58-1.86 / 3.33-4.35 | 0.31-0.36 |
| HDD 12 ms × 10/s | 12 | 11.6% | 17.15 / 33.8 / 49 | 16.90 / 34.3 | 1.57 / 2.66 | 0.29 |
| HDD 12 ms × 4 at 1/s | 48 | 4.5% | 42.5 / 86.0 / 97 | 43.0 / 87.0 | 1.71 / 3.55 | 0.31 |
| HDD 12 ms × 400 at 1/15 s | 4800 | ~29% | 4522 / 4784 / 4800 | 4522 / 4784 | 1.66 / 38.4 (CPU surge) | 0.30 |
| mt: no stall | - | - | 1.38 / 3.90 | 1.73 / 3.65 | 0.52 / 2.27 (other thread) | 0.33 |
| mt: HDD 12 ms × 1/s | 12 | 1.1% | 4.35 / 13.06 | 4.80 / 13.31 | 0.45 / 2.50 | 0.32 |
| mt: NVMe 400 serial at 1/s | 32 | 3.05% | 22.53 / 32.26 | 23.81 / 33.28 | 0.42 / 2.53 | 0.31 |
| mt: HDD 12 ms × 4 at 1/s | 48 | 4.0% | 38.91 / 49.15 | 37.38 / 49.15 | 0.46 / 2.62 | 0.35 |
| mt: network 1 ms × 100/s | 1 | 10.1% | 3.26 / 6.91 | 3.20 / 5.63 | 0.48 / 2.69 | 0.38 |

How to read the table:
* **A2 equals A.** This is the status quo: every bot on the stalled TDLib thread is hit equally.
* **B is flat**, whether it is in another process or on another TDLib thread of the same process.
* **getMe of the stalled bot is flat.** The Bot API layer runs on scheduler 4.
* **Noise.** Four runs were disturbed machine-wide, and B was disturbed in the same run: NVMe 4-read burst (first run), NVMe batched (two of three runs), and SATA 500 µs. The first NVMe 100/s run showed p99.9 17.7 ms in S, including on getMe, and its repeat was clean. Other agents share the 4 vCPUs.
* **Long freezes leak through the CPU.** In the 4.8 s HDD run, B's p99.9 rose to 38 ms (getMe too). After each freeze, A's backlog of about 1,400 queued requests (est.) was answered at once on a 4-vCPU machine. Isolating the TDLib thread does not isolate the CPU.

Full table: E/results_table.txt. Model against measurement: E/model_vs_measured.txt. Raw data: E/s1.jsonl, s2.jsonl, s3.jsonl.

### 2.3 Page cache charge (cgroup v1 memory controller)

`E/pagecache.sh` writes and reads 128 MiB in a child cgroup (E/pagecache.txt):

| Step | Cgroup usage |
|---|---|
| buffered write | +131 MiB (cache 128 MiB) |
| fdatasync + POSIX_FADV_DONTNEED | 0 |
| O_DIRECT write | 0 |
| O_DIRECT read | 0 |
| buffered read | +128 MiB |

### 2.4 Batched-prefetch inputs (earlier io evidence, this VM)

Measured by the io label, `spill/io/res/rr4k_direct_*` (fio):

| Mode | IOPS | Mean |
|---|---:|---:|
| QD1 | 25,789 | 38 µs |
| io_uring QD16 | 163,817 | 94 µs |
| io_uring QD64 | 251,242 | 252 µs |

* 400 reads therefore take about 15 ms serially, against about 1.6-2.4 ms batched (est.).
* For other disks I assumed: NVMe 500k IOPS → 0.88 ms; SATA 90k → 4.6 ms; io2 at 16k provisioned IOPS → 25.5 ms; gp3 at 3000 IOPS → 134 ms; HDD 180 IOPS → 2.2 s (all est.).
* AWS sources: gp3 has a 3,000 IOPS baseline and single-digit ms latency; io2 Block Express averages under 500 µs for 16 KiB I/O ([EBS general purpose](https://docs.aws.amazon.com/ebs/latest/userguide/general-purpose.html), [EBS provisioned IOPS](https://docs.aws.amazon.com/ebs/latest/userguide/provisioned-iops.html)).

## 3. Decision tables

### 3.1 Who is affected (code plus measurement)

| Architecture | Who a disk stall freezes | Stall rate on the thread | Who a read error kills (fatal CHECK, no exceptions) | Page cache accounting |
|---|---|---|---|---|
| Status quo: 1 process, every Td on scheduler 0 | all N bots | sum over N bots | all N bots | shared |
| K processes with `--filter` (telegram-bot-api.cpp:254; ClientManager.cpp:87-89) | N/K bots | sum over N/K | N/K bots (arch/multiprocess/kill9.json: only the killed shard's bots got 502, all 15 pending updates survived) | per process if each has its own cgroup |
| M TDLib thread groups in one process (prototype) | N/M bots (measured: other group flat) | sum over N/M | **all N bots** | shared |
| One bot per thread, one process | 1 bot | own | **all N bots** | shared |
| One bot per process | 1 bot | own | 1 bot | per bot |

### 3.2 Is a synchronous disk tier acceptable?

The gate is D ≤ 10 ms per event and ρ ≤ 1% per thread. The shared device's IOPS still bound the sum over all bots.

| Disk | Single read | Packed burst (4 reads) | 400 scattered, serial / batched | Status quo | K processes | M threads | 1 bot per process |
|---|---|---|---|---|---|---|---|
| Local NVMe (45-80 µs) | OK at any realistic rate (≤125/s per bot at 1%) | 0.3 ms OK (measured flat) | 32 ms FAIL (measured) / 0.9 ms OK | No: bursts and tails hit all bots; a crash kills all | Only with batched prefetch and small N/K | Latency OK with prefetch; no, because a crash kills all | **Acceptable** with packed blocks plus batched prefetch |
| SATA SSD (77-500 µs) | OK up to 20-50/s per bot | 0.8-2 ms OK | 31-200 ms FAIL (80 ms measured) / 4.6 ms OK (measured +1-2.5 ms p99.9) | No | Prefetch required | No (crash) | **Acceptable** with prefetch |
| io2 (<0.5 ms) | OK up to 20/s | 2 ms OK | 200 ms / 7-25 ms, depending on provisioned IOPS: borderline | No | No | No | Only for rare single reads; bursts need ≥64k IOPS |
| gp3 (~1 ms, 3000 IOPS) | OK up to 10/s | 4 ms OK | 400 ms / ≥134 ms FAIL | No | No | No | **No** |
| HDD (10-12 ms) | 12 ms > 10 ms: FAIL (passes a 30 ms gate at ≤0.8/s) | 48 ms FAIL (measured) | 4.8 s / 2.2 s FAIL (measured) | No | No | No | **No** |

* **Async prefetch is needed wherever a burst can exceed about 100 serial reads on NVMe or about 40 on SATA.**
* **Prefetch hook sites:**
  * the loop in `StickersManager::get_sticker_set_object` (StickersManager.cpp:2391-2410);
  * `getCustomEmojiStickers` (up to 200 ids);
  * `Td::run_request` (Td.cpp:299) for persistent file ids in requests.
* **Updates are not covered.** Updates that carry old files still restore synchronously, one read each.

## 4. Payoff (est.; model.txt)

Per-file inputs:
* hot file 660.9 B;
* cold file in RAM 78.1 B: 8 B × 1.023 FileIdInfo + 8 B × 1.15 slots + 35.2 B C2 record + 22.1 B × 1.15 index + 0.14 B block table;
* cold file with the disk tier 42.9 B;
* today 908.1 B per file;
* 95% of files cold.

| Files per bot instance | Today | RAM tier (Stages 1-3) | + disk tier | Disk tier saves | Share of per-file total incl. media 100-250 B |
|---|---:|---:|---:|---:|---|
| 1M | 866 MiB | 102 MiB | 70 MiB | 32 MiB | 9.4-16.1% |
| 10M | 8.46 GiB | 1023 MiB | 704 MiB | 319 MiB | 9.4-16.1% |
| 100M | 84.6 GiB | 9.99 GiB | 6.87 GiB | 3.11 GiB | 9.4-16.1% |

* **Media objects stay.** Media objects outside FileManager (48-312 B each plus strings; spill/memory/runs/sizes2.txt) are never freed except by a restart.
* **Restarts become only slightly rarer.** Memory-limit restarts become 1.10x rarer at 250 B of media per file, and 1.19x at 100 B.
* **Worst-case variants (est.):**
  * records stored out of order (39-47 B per record), plus up to 2x compaction slack, raise the saving to about 70 B per cold file;
  * a lower cold share lowers it.
* **Graceful restarts release far more.**
  * A restart releases the whole registry, the media objects, users and chats. At 10M files that is about 1.0 GiB of registry with the RAM tier, plus about 1-2.5 GiB of media (est.).
  * It costs ≤0.52 s of delay for one bot (RESTARTS.md:55).
* **Fixed overhead of a process.** In the one-bot-per-process layout, each process costs RSS 16.2 MiB / PSS 7.5-10.6 MiB with no bots (arch/multiprocess/idle_cost.out, another agent's measurement). That equals the disk tier's saving at only about 0.25-0.5M cold files.
* **Break-even.** The disk tier is worth its new failure class only where all of the following hold (est.):
  * a single bot instance holds ≥30M cold files (≥1 GiB saved);
  * restarts are not allowed;
  * the bot runs alone in a process on local NVMe or SATA SSD.

## 5. Minimal safe disk-tier design under isolation (if ever built)

1. **Only for single-bot processes, or very small K, on top of Stage 3.**
   * Gate on `!file_db_ && !keep_exact_remote_location()`.
   * Refuse in multi-bot processes: a read error is a process crash.
2. **File system and file.**
   * One file per TDLib instance: `O_TMPFILE|O_RDWR|O_CLOEXEC`. It is freed automatically on a crash or a restart.
   * Allowlist `statfs` magics: ext4 0xEF53 and XFS 0x58465342.
   * Refuse tmpfs, overlay (0x794c7630, which hides a tmpfs upper layer), NFS and FUSE.
   * Use a dedicated volume, not the file system of `--dir`.
3. **Page cache.**
   * Use `O_DIRECT` for writes and reads, with 4 KiB-aligned slabs (posix_memalign).
   * Promotion on read makes cached pages pure duplicates, and O_DIRECT charges 0 to the cgroup (measured, §2.3).
   * Fallback when O_DIRECT is unavailable: buffered I/O with `POSIX_FADV_RANDOM`, then `fdatasync` + `POSIX_FADV_DONTNEED` per batch (measured: back to 0).
   * Never mmap the file.
4. **Layout.**
   * The disk block is the RAM-tier 4 KiB block, copied as is.
   * Header: format, CRC32C, instance id, block number and epoch, so a misdirected or stale read is detected.
   * A free-slot bitmap. Punch holes only after the write is acknowledged (critique D6).
5. **Writes, off the TDLib thread.**
   * An I/O actor runs on the instance's own GC scheduler, or on a dedicated I/O thread.
   * Never on another bot's TDLib thread: Global.cpp:30-34 derives the GC scheduler as own + 2, clamped. The prototype gives each group its own +1..+3.
   * Batches of ≥256 KiB-1 MiB with pwritev and one fdatasync per batch, used only to surface errors.
   * Free the RAM copy only after the acknowledgement. At most 8 MiB in flight.
   * Separate read and write fds; the I/O actor closes its fd after draining.
6. **Free space and ENOSPC.**
   * td.binlog write and sync errors are fatal (tddb/td/db/binlog/Binlog.cpp:415, 431, 437), so the spill file must never eat its space.
   * Grow with `fallocate` in 8 MiB steps, after a `statvfs` reserve check of max(2 GiB, 10%) (est.).
   * Cap the file per process.
   * On ENOSPC or EIO while writing: keep the RAM copy, stop demotion and count it.
7. **Reads.**
   * Single block: a synchronous 4 KiB pread, a CRC check, then promotion of the whole block to RAM.
   * Bursts: `FileManager::prefetch(file_ids)` collects the distinct cold blocks and reads them in parallel (io_uring or preadv2 on a small pool, QD up to 32), then promotes them. It blocks once, for about max(L) instead of n·L.
8. **Read errors.**
   * Retry EINTR and EAGAIN. Retry EIO or a CRC mismatch once.
   * Then LOG(FATAL). The supervisor restarts the process; td.binlog and tqueue.binlog keep the bot's state.
   * There is no non-fatal path: 34 CHECKs assume a remote location (crit_tdlib.md §5).
9. **Guard and backoff.**
   * Per thread: blocked share ≤1% over 60 s, and a per-minute maximum of blocked time per event (alert above 10 ms).
   * When the guard trips: stop demotion, and promote asynchronously (the I/O thread reads, the TDLib thread swaps pointers). Never mass-promote synchronously.
   * Probe device latency at start and periodically; disable the tier if read p99 > 1 ms.
10. **Metrics per bot.** Disk blocks and bytes, reads, read-latency histogram, maximum blocked time per event, prefetch batches, errors, ENOSPC events.
11. **Zero-code alternative, as an experiment only.** Under one bot per process, a per-bot cgroup with swap (vm.page-cluster=0) and `MADV_PAGEOUT` of cold slabs.
    * Same latency and blast-radius profile; a swap read error raises SIGBUS.
    * Node swap support in containers is opt-in (not verified here).

## 6. Commands (evidence directory E)

* **Build:**
  * `gcc -O2 -o lg lg.c -lm`
  * `gcc -O2 -fPIC -shared -o stall2.so stall2.c -lm -lpthread`
* **Session 1, under the lock (20:37:38-20:46:01 UTC):** `cd E && flock -w 7200 .../arch/bench.lock bash -c "python3 run.py s1.json s1.jsonl 30 300 > s1.log 2>&1"`
* **Session 2, under the lock (20:46:50-20:54:03 UTC):** the same command with s2.json, which includes the mt runs.
* **Session 3, under the lock (21:02:51-21:05:08 UTC):** `python3 run.py s3.json s3.jsonl 30 300; ./pagecache.sh > pagecache.txt`.
* **Tables:**
  * `python3 table.py s1.jsonl s2.jsonl s3.jsonl > results_table.txt`
  * `python3 compare.py s1.jsonl s2.jsonl s3.jsonl > model_vs_measured.txt`
  * `python3 model.py > model.txt` (arithmetic only).
* **Cleanup:** every server was stopped, and the work directories were removed by run.py. The only large file kept is E/mtbin, the 45 MB prototype snapshot used in the mt runs.
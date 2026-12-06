
# TDLib groups: running TDLib instances on several threads in one process (label: multithread)

Evidence directory: $SCRATCH/arch/multithread/
Nothing in /home/user/telegram-bot-api was changed.

## 0. Short answer

* **Yes, it works.** The server can run TDLib instances on M "TDLib groups" (threads) inside one process. It needs only a server-side change. No TDLib patch is needed. The prototype adds 149 lines and removes 3, in 4 files. The repository's restart and docker tests pass with M=1 and with M=3. For M=3 one test constant had to change from 12 schedulers to 20.
* **What it gives:**
  * TDLib CPU scales with M when TDLib is the bottleneck. Heavy-TDLib load: about 8.5k rps with M=1, 17.6k with M=2 (2.07x), 18.9k with M=3. M=3 is limited by the 3 server cores.
  * Isolation: a stall or a CPU hog in one group's TDLib thread delays only that group's bots.
  * Each group can have its own watchdog. Restarts could later run in parallel, one per group.
* **What it does not give:** more throughput for ordinary offline request load. Scheduler 4 is a single thread (HTTP, JSON, all Client actors). It saturates first in every offline mix, here and in the baseline agent's runs.
  * More groups even cost scheduler 4 about +2.6 us per request (M=2) and +4.6 us (M=3) on this VM. Light-mix capacity drops from about 30k to about 27-28k rps at M=3.
* **Scheduler 4 is much harder to split.** Client sharding is about 1000-2000 lines and 4-8 weeks (est.), and touches Client.cpp. HTTP I/O offload is about 200-400 lines (est.).
* **Disk.** Groups shrink the blast radius of a synchronous disk read to 1/M of the bots. The bots in the stalled group still see the whole stall. So synchronous FileNode restores on a TDLib thread still fail the fork's per-request latency gate for those bots. A disk tier needs asynchronous restores inside TDLib. Earlier work estimated the saving at only about 22 MiB per 665k records.

## 1. TDLib side

**How TDLib lays out its own groups.** td/telegram/Client.cpp:352-427 (in src-pr3/td):
* MultiImpl uses ADDITIONAL_THREAD_COUNT = 3 (line 354).
* Each MultiImpl owns its own `ConcurrentScheduler(3, 0)` (line 357). Its Td runs on scheduler 0, on a dedicated thread that calls run_main (lines 366-369).
* MultiTd creates each Td with `create_actor` on that scheduler (lines 243-251). td::ClientActor does the same (ClientActor.cpp:21).

**MultiImplPool.** Client.cpp:429-477:
* It creates `clamp(hardware_concurrency, 8, 20) * 5 / 4` MultiImpls (line 436). On this 4-vCPU VM that is 10 groups, i.e. about 50 threads.
* It checks that the thread count stays below 128 (line 441).
* All groups share one NetQueryStats (line 443).
* So Td instances on many threads, with one shared NetQueryStats, is TDLib's normal configuration.

**Global derives helper schedulers.** td/telegram/Global.cpp:29-35 sets the database, GC and slow-network schedulers to `min(own + 1/2/3, sched_count - 1)`.
* sched_count is the number of outbound queues the scheduler got at init (tdactor/.../Scheduler.cpp:231).
* ConcurrentScheduler.cpp:33-55 adds one extra scheduler for foreign threads (IOCP and send_closure from other threads). Only that extra scheduler knows its own id. Normal schedulers see `sched_count = N`.
* No thread runs the extra scheduler (start(), lines 85-102). The send guard uses it (ConcurrentScheduler.h:44-46).
* So `sched_count - 1` is the last real scheduler. A group placed at the end gets exactly its own +1..+3.
* For bots, the main MTProto sessions run on the database scheduler (Global.h:672-674 `get_main_session_scheduler_id`). With groups, MTProto work spreads over the groups' database threads too.

**Other scheduler ids inside TDLib.** All come from G() (NetQueryDispatcher.cpp:243-260, Session.cpp:203, FileManager.cpp:1323-1330, ConnectionCreator.cpp:253-272).
* The checks in NetQueryCreator.cpp:27,68 and OptionManager.cpp:56,390 compare with the Td's own scheduler. They work on any id.
* No hard-coded scheduler 0 was found.

**Process-global mutable state** (grep of static data in td/telegram, mtproto, tdnet, tddb, tdactor, tdutils). All of it is safe across threads:
* **Mutex-protected:** LanguagePackManager (LanguagePackManager.h:106-109, mutex at :108); CountryInfoManager (CountryInfoManager.h:86-93).
* **Atomic or locked list:** NetQueryStats (NetQueryStats.h:44 atomic counter, :46 TsList with a mutex); GenAuthKeyActor::actor_count_ (Session.cpp:151); FileManager::internal_load_id_ (FileManager.h:910); ExitGuard.
* **Immutable after thread-safe static init:** PublicRsaKeySharedMain (PublicRsaKeySharedMain.cpp:22,37); DhCache (DhCache.h:21-22, stateless, reads the pmc of the current context); DialogFilter icon maps (DialogFilter.cpp:901).
* **Thread-local:** Scheduler::context_ and scheduler_ (Scheduler.cpp:38-39); Random::secure_bytes buffer (Random.cpp:35-38); BufferAllocator TLS (buffer.cpp:24,66); StackAllocator 1 MiB TLS (StackAllocator.cpp:17,71).
* **OpenSSL:** 3.0.13. init_openssl_threads does nothing for OpenSSL >= 1.1 (crypto.cpp:1189-1199).
* **Logging:** AsyncFileLog, MemoryLog and CombinedLog are already used from 12 threads.
* **Thread limit:** ThreadLocalStorage has a 128-thread limit (ThreadLocalStorage.h:44). That allows about 25 groups (est.).

**How the server differs from MultiImplPool:**
1. It uses one ConcurrentScheduler for all groups. MultiImpl uses one per group. This is harmless: Td actors only talk to their own schedulers.
2. Group 0 shares helper schedulers 1-3 with server work (GC on 2, slow-net 3). This is the same as today.
3. Synchronous TDLib static calls (`td::ClientActor::execute`, Client.cpp:9735-9736) already run on scheduler 4 while Td runs on scheduler 0.
4. The server never touches Td objects directly: no `td_client_.get_actor_unsafe()`. It uses only send_closure and TdCallback.

## 2. Server code that assumes "all Td on scheduler 0"

Paths are relative to /home/user/telegram-bot-api.

| Place | What | Needed change |
|---|---|---|
| telegram-bot-api/ClientParameters.h:56-103 | Fixed ids; get_thread_count() = 12 (:101-102) | Append groups of 4 schedulers (Td, db, gc, slow-net) after id 11. get_thread_count = 12 + 4(M-1). Group g>=1 Td at 12 + 4(g-1). Done in the prototype |
| telegram-bot-api/Client.cpp:8979-8980 | Td created on scheduler 0 | Create on the group's scheduler. Assign the group on scheduler 4 and release it in ~Client. Done |
| telegram-bot-api.cpp:635 | ConcurrentScheduler(get_thread_count() - 1) | Unchanged: it follows get_thread_count |
| telegram-bot-api.cpp:675-680, 687, 743-746 | Watchdog watches only the main thread. The main loop kicks it only after 600 s. The loop passes a past timeout for 600 s (baseline finding: scheduler 0 sleeps up to 1 ms in poll, Scheduler.cpp:512-514) | Add a Watchdog per group with `sched.get_scheduler_thread_id(id)`, kicked by an actor on the group thread. Done (TdlibGroupWatchdogKicker). Group threads do not have the 600-s artifact |
| telegram-bot-api.cpp:360-362, 463-477 | --main-thread-affinity pins only the main thread | Optional per-group affinity via thread::set_affinity_mask(get_scheduler_thread_id(id), mask) |
| telegram-bot-api.cpp:638-641 | Bot API GetHostByNameActor front on scheduler 0 (webhook DNS) | None. It stays on group 0 |
| ClientManagerMetrics.cpp:62-66, 79, 244-261 | CpuSampler per scheduler 0..thread_count-1; per-scheduler CPU and lag series | Unchanged, it scales by itself. With M=3 there are 20 `scheduler` series. Add a group label or a mapping metric; update METRICS.md:174-177, 246 ("scheduler 0 runs all TDLib instances") |
| test/restart/restart_test.py:738 | Asserts exactly 12 lag histograms | Use the expected thread count |
| CpuSampler / BotMetrics CPU attribution (Client.cpp:8964-8973 check_context, BotMetrics.cpp:51,137) | Attribution by context pointer | Works for any thread. Verified: the CPU sum check of the resources scenario passed with M=3 |
| HeapSampler (HeapSampler.cpp:248-258 per-thread counters, 4096 slots) | Attribution by context | Works. Found a quirk: the 1 MiB StackAllocator TLS buffer is charged to the first bot that uses it on a new thread. With M=3 the memory scenario failed (bot 2 +1.16 MB). Fixed in the prototype by allocating it at startup in the unattributed context (then bot 2 +0.1 MB, PASS) |
| ClientManager.cpp:216-228, 296, 409, 454; RESTARTS.md:64 | One restart at a time, to spare "the thread of TDLib instances" | Can become one restart per group. Restart cost then stalls only that group |
| ClientManager.cpp:232-236 | malloc_trim(0) on scheduler 2 = group 0's GC thread | Works for all arenas. Takes longer with more arenas. Consider a dedicated scheduler |
| ClientParameters.h:56-59 comment ("same scheduler as for file GC in Td") | True only for group 0 | Comment or doc fix |
| docs/architecture/README.md "Threads and schedulers", 08-fork-infra.md:346-354, METRICS.md:174 | Thread map | Docs |

## 3. Prototype

* **Diff:** $SCRATCH/arch/multithread/variant.diff (sources in src/telegram-bot-api, original copies in orig/).
* **Size:** ClientParameters.h +37/-1, Client.h +1, Client.cpp +58/-2, telegram-bot-api.cpp +68. About 25 of these lines are test-only knobs.
* **Option:** `--tdlib-threads=M` (1..16).
* **Assignment policy:** least-loaded by number of bots. `TBA_TDLIB_GROUP_POLICY=hash` uses crc32(token) % M instead. The prototype logs "Assign TDLib group g to <bot>" at WARNING level.
* **Thread names:** tba-s<id>[-g<group>].
* **Group watchdogs:** one per group, kicked from the group thread after 600 s.
* **StackAllocator warm-up** on every scheduler.
* **Test knob:** TBA_TEST_TD_SPIN_US. Every TDLib answer to a bot whose token contains "SPIN" busy-spins that long on its TDLib thread. This emulates TDLib-heavy work.
* **Build:** `flock ... bench.lock ./build.sh` in the evidence dir. It recompiles 9 server TUs with the build-pr3 compile_commands flags and links against the build-pr3 static libs.

**Tests.** Run under the lock with `./run_tests.sh` and `./run_tests2.sh`; logs in run_tests.log and run_tests2.log.
* **M=1:** test/restart/restart_test.py, all 19 scenarios PASS (the repository test, unchanged). test/test_docker.py PASS.
* **M=3** (wrapper adds --tdlib-threads=3; least-loaded puts the 2 test bots into groups 0 and 1):
  * First run: 17 scenarios passed. Two failed:
    * `resources`: the restart_test.py:738 constant 12.
    * `memory`: the StackAllocator attribution quirk.
  * After the warm-up fix, a copy of the test with the expected scheduler count 20 passes all 19 scenarios (test/restart/restart_test.py in the evidence dir, EXPECTED_SCHEDULERS=20). test_docker PASS.
* **Not run:** test/run_all.sh as a whole. It rebuilds with cmake inside a build dir. Its other parts (container-test, heap-sampler-test, test_tools.py, test_docs.py) do not use the server binary.
* **Functional check** of groups and thread placement (not under the lock): `python3 func_test.py 3 6`.
  * Loading only group-1 bots moved CPU to tba-s12-g1 (0.19 s of 2 s).
  * Loading only group-2 bots moved CPU to tba-s16-g2.

## 4. Measurements

All were run under the bench lock.

**Setup.**
* Three long-lived servers: `python3 mt_bench.py start mt<M> <M> --light 12 --heavy 12 --spin-us 100`. Server pinned to CPUs 0-2, load generator lg (open loop, keep-alive) on CPU 3.
* 12 light and 12 heavy offline bots. Bot k of each kind is in group k % M; this was checked in the log.
* Measured after more than 615 s of uptime, so the main-loop artifact of the first 600 s is gone.
* Mix: getChatMember + getFile, both answered by TDLib.
* Thread CPU is read from /proc per thread name. Kernel softirq time (loopback TCP) is not in the thread numbers.

### 4.1 Throughput

Command: `flock -w 7200 .../bench.lock ./run_tput.sh mt<M> T<M>`, which runs `python3 mt_bench.py run mt<M> light 10000,20000,25000,30000 --duration 15 --warmup 3` and `... heavy 4000,7000,8500,10000,13000,16000,19000,22000`. Raw data: tput.jsonl, tput_table.txt.

**Heavy (TDLib-bound, +100 us per answer):**

| M | Max achieved (overload) | Highest rate with p99 < 10 ms | TDLib thread CPU at max | Scheduler 4 CPU |
|---|---|---|---|---|
| 1 | 8466-8604 rps | 7000 (p99 3.7 ms) | s0 96-97% | 36-38% |
| 2 | 17547-17624 rps (2.07x) | 16000 (p99 6.9 ms) | 2 x 91-93% | about 49% |
| 3 | 18831-18937 rps (2.2x) | 13000 (p99 3.5 ms); 16000 has p99 12.2 ms | 3 x about 62% | about 50% |

At M=3 the process uses 251% of thread CPU plus softirq, so the 3 server cores are the limit, not the TDLib threads.

**Light (real offline TDLib work), scheduler 4 is the bottleneck in every M:**

| Rate | M=1 | M=2 | M=3 |
|---|---|---|---|
| 25k: s4 CPU | 83.7% | 90.2% | 95.3% |
| 25k: s4 us per request | 33.5 | 36.1 | 38.1 |
| 25k: p99 | 13.95 ms | 11.65 ms | 126.98 ms |
| 30k: achieved / p99 | 29991 / 63 ms | 30283 / 209 ms | 27773 (overload) / 1655 ms |
| 20k: s4 CPU | 75.0% | 80.4% | 81.0% |

TDLib CPU at 25k: M=1 s0 37.7%; M=2 18.4% + 12.5%; M=3 12.0% + 8.7% + 8.8%.

Likely cause of the extra scheduler-4 cost (not profiled): a cross-thread send writes the receiver's eventfd only when the receiver sleeps (td/tdutils/td/utils/MpscPollableQueue.h:57-65). With M lightly loaded TDLib threads, they sleep more often, so scheduler 4 pays more eventfd writes. The baseline profile shows eventfd writes (EventFdLinux::release) are already 34.4% of scheduler-4 busy samples (arch/baseline/prof-tdlib-s4.txt).

### 4.2 Isolation

Command: `flock ... ./run_iso_c.sh mt<M> <M> C<M>` with CONN=512, i.e. `python3 mt_bench.py run mt<M> light 5000 --duration 20 --warmup 3 --connections 512 --stall "<thread> <sleep|spin> <rate/s> <us> <burst>"`. The stall injector is stall/stall_thread.so, LD_PRELOAD, controlled at run time through a file. It sends tgkill to the named thread. Raw data: iso.jsonl and iso_table.txt, labels C1/C2/C3.

Latency per group, p99 / p99.9 in ms:

| Case | M=1 (all bots) | M=2 stalled group | M=2 other group | M=3 stalled group | M=3 other groups |
|---|---|---|---|---|---|
| none | 0.26 / 2.5 | 0.20 / 1.3 | 0.20 / 1.5 | 0.27 / 2.1 | 0.25-0.26 / 1.7 |
| 10 ms sleep x 10/s | 10.75 / 21.5 | 10.9 / 23.6 | 0.48 / 7.3 | 13.8 / 29.2 | 0.26-0.27 / 2.7-4.7 |
| burst 400 x 80 us sleep, 1/s (about 60 ms measured) | 80.9 / 172 | 53-60 / 109-118 | 0.29-1.06 / 4.9-8.1 | 51-52 / 60 | 0.30-0.66 / 2.7-8.1 |
| CPU hog: 5 ms spin x 100/s | 56.3 / 75.8 | 50.7-59.4 / 86-121 | 1.8-3.2 / 6.1-43.5 | 45-48 / 67-79 | 1.5-1.7 / 5.3-9.9 |
| 300 ms sleep every 2 s, at 1000 rps | (not run) | 270 / 307 | 0.59 / 4.2 | 250 / 287 | 0.45-0.52 / 1.9-2.8 |

* In the 300-ms case, only TdlibGroupWatchdog1 fired, with a stack backtrace of the stalled thread (run_all_bench.log, run_iso_conn.log).
* The CPU hog leaks a little into other groups when cores are oversubscribed. Per-group affinity would help.
* **Discarded runs** (kept in iso.jsonl for reference):
  * I* runs used 128 connections in one lg. A 60-ms stall of one group used up all connections, so the other groups' requests waited inside the load generator.
  * S* runs used one lg per group on one CPU. The lg processes delayed each other.
  * The I2-none run showed p99 90 ms in both groups. Cause unknown; a machine-level disturbance is likely (est.).

### 4.3 Idle cost and memory

* **Idle CPU** after 615 s: M=1 0.97%, M=2 1.30%, M=3 1.60% of one core (`flock ... python3 idle_cpu.py`, 30 s window).
* **RSS** with 24 started bots: 57.4 / 62.6 / 67.1 MiB at idle (not under the lock, /proc read). After the sweeps: 61.3 / 66.4 / 70.9 MiB.
* **glibc arena heaps** (64-MiB-aligned anonymous mappings): 12 / 16 / 20, i.e. one per scheduler thread.

## 5. Scheduler 4

**What lives there** (docs/architecture/README.md thread map; telegram-bot-api.cpp:644-673):
* ClientManager, all Client actors, WebhookActors, BotStatActors (embedded in ClientInfo).
* Both HttpServers and TcpListeners; every HttpConnection and HttpStatConnection; HttpInboundConnection until migration. HttpServer.h:69-73 creates every connection on the current scheduler.

**Single-threaded shared structures:**
* SharedData::query_list_ (ClientParameters.h:36; Query.cpp:62-67, Query.h:134-140; dumped in ClientManager.cpp:862-869).
* tqueue_ (ClientParameters.h:38). Used in Client.cpp:8859, 8892-8896, 10441-10442, 18010-18044, 18839; WebhookActor; ClientManager GC and stats; loaded in ClientManager.cpp:700-736.
* event_buffer_ (ClientParameters.h:43).
* BotMetrics.
* The CPU context map (BotMetrics.cpp:51,137).
* webhook_db_ (ClientParameters.h:37) is already thread-safe. BinlogKeyValue takes an RwMutex in every method (td/tddb/td/db/BinlogKeyValue.h:138-242).

**Synchronous cross-actor reads that are safe only because everything is on scheduler 4:**
* ClientManager.cpp:316, 357, 635, 667, 888 (`client_.get_actor_unsafe()`).
* ClientManagerMetrics.cpp:311.
* Client.cpp:8690, 9005 (`stat_actor_.get_actor_unsafe()`).

**Sharding requirements:**
* **A. HTTP I/O offload** (est. 200-400 lines, 1-2 weeks, low-medium risk). Change HttpServer.h, HttpConnection, Query and ClientParameters.
  * Create HttpInboundConnection and HttpConnection on N I/O schedulers, round-robin.
  * Make query_list_ mutex-protected or per thread.
  * Gain (est.): it moves socket read/write off scheduler 4 (baseline profile: sendmsg 36%, read 13% of scheduler-4 busy samples). It adds 2 cross-thread hops per request, which cost eventfd writes on this VM. Net gain is uncertain (est. 1.3-1.8x scheduler-4 headroom).
* **B. Client sharding** by tqueue_id hash onto K client schedulers (est. 1000-2000 lines, 4-8 weeks, medium-high merge risk).
  * Clients of one tqueue_id must share a shard.
  * Needed: per-shard TQueue sharing the ConcurrentBinlog, with startup replay routed by queue id (or a locked TQueue facade); per-shard event_buffer_; a locked or per-shard query list; a locked or per-shard CPU context map.
  * BotMetrics counters must become atomic, or /metrics and /stats must render each shard asynchronously.
  * The 8 get_actor_unsafe sites must become messages or snapshots.
  * ClientManager stays a router hop on scheduler 4.
  * It touches Client.cpp, which upstream rewrites every Bot API release.
* **Cheaper first step:** batch the per-request `destroy_on_scheduler(2, ...)` of Query buffers (Query.h:139). It is 21.4% inclusive of scheduler-4 busy samples in the baseline profile, mostly eventfd writes (est. 15-20% less scheduler-4 CPU, small change).

**Which thread saturates first** (reasoning; the baseline agent measures it):
* Offline, scheduler 4 saturates first in every mix. Baseline: tdlib mix s4 87-96% vs s0 26-34%. Here: light 30k, s4 92% vs s0 33%.
* Per request, s4 costs 30-55 us and s0 9-30 us.
* With real traffic, TDLib also processes incoming updates. Check production `rate(tgbotapi_thread_cpu_seconds_total{scheduler="0"}[1m])` against scheduler="4".
* TDLib groups help only where scheduler 0 is the busy one.

## 6. Memory

**glibc arenas.**
* glibc 2.39. The default arena_max is 8 x cores = 32 here.
* Each allocating thread gets its own arena until that limit. Measured: one heap per scheduler thread, 12/16/20 for M=1/2/3.
* TDLib objects of group g live in the arenas of that group's threads. Freed memory is reused only through those arenas, so fragmentation is kept per arena. Expect RSS overhead to grow with M under real load (not measured with real bots). Measured offline: about +4.5-5 MiB RSS per extra group.
* GLIBC_TUNABLES=glibc.malloc.arena_max=N can cap the arena count.

**malloc_trim.**
* malloc_trim(0) (ClientManager.cpp:232-236) walks all arenas, so it still frees memory of every group.
* It takes longer with more arenas and runs on group 0's GC thread. Consider a dedicated scheduler.

**The fork's memory accounting.**
* Live bytes per context are independent of arenas (thread-local counters).
* `process_resident_memory_bytes - heap_bytes` (allocator overhead) will grow.
* Per-thread lazy caches are attributed to the first bot on a thread. See the StackAllocator fix.

**jemalloc.**
* libjemalloc2 5.3.0 is installed. The fork's heap-sampler-test passes under jemalloc (earlier run_all logs, e.g. scratchpad/run_all-final2.log:125-228).
* jemalloc has per-CPU arenas and decay-based purging, so no malloc_trim is needed. --malloc-trim is glibc-only (RESTARTS.md:76).
* It is a good fit for more threads. The server itself was not measured with jemalloc here.

## 7. Effort and upstream-merge risk

**TDLib groups for production** (server-only, no td patch): about 350-500 lines and 1-2 weeks with tests (est.).

| Change | Files | Lines (est.) | Merge risk |
|---|---|---|---|
| Group layout and option | ClientParameters.h, telegram-bot-api.cpp | about 50 | low (fork-owned code) |
| Td on the group's scheduler | Client.cpp:8979-8980, Client.h | 5-10 | low (one call in an upstream function) |
| Sticky assignment in ClientManager (least-loaded by measured per-bot TDLib CPU), passed to the Client constructor | ClientManager, Client | 80-150 | low-medium |
| Group watchdogs, thread names, StackAllocator warm-up | telegram-bot-api.cpp | about 50 | low |
| Per-group affinity | telegram-bot-api.cpp | 20-30 | low |
| Group metric and docs | ClientManagerMetrics.cpp, METRICS.md, README, docs/architecture | about 30 plus docs | low |
| Optional parallel restarts per group | ClientManager.cpp, RESTARTS.md | 40-80 | low |
| Tests | restart_test.py:738 and a new M>1 scenario | 40-80 | none |

**Optional td patch:** about 20 lines (Global.cpp:29-35 reading explicit ids from Td options) would let groups share helper threads. It is not needed.

**Scheduler 4:** see section 5. A: 200-400 lines, server-only, low-medium risk. B: 1000-2000 lines, high conflict surface in Client.cpp.

## 8. The user's disk question

* With M groups, a synchronous read blocks only its own group:
  * About 60-ms bursts in one group: other groups p99 0.30-0.66 ms (no change from 0.25).
  * The stalled group: p99 51-60 ms.
* The fork's gate is per request: p99 +0.5 ms, p99.9 +1 ms. Bots in the stalled group still fail it.
* Spreading cold bots over M groups divides the delayed fraction of all requests by about M (est.). For example, 10 ms x 1/s (1% blocked) is about 0.25% per group with M=4. p99 would pass and p99.9 would still fail (est.).
* So groups shrink the blast radius but do not make synchronous FileNode restores acceptable. A real disk tier needs asynchronous restores inside TDLib (FileNodePtr::get is synchronous, and a read error is a CHECK).
* Earlier work put the possible saving at about 22 MiB per 665k cold records, so it is not worth it.
* Groups do make other blocking TDLib work safer, such as reopening a big database during a restart.

## 9. What was measured under the bench lock

Under the lock:
* Both builds (build.log, build2.log).
* Both test rounds.
* All throughput rows (tput.jsonl).
* All isolation rows (iso.jsonl).
* Idle CPU (idle_cpu.out).

Not under the lock:
* func_test.py (a functional check).
* The stall-control smoke check (11 stalls in 2.2 s on mt2).
* The idle RSS and arena-count /proc reads (not timing).

Cleanup: all servers were stopped and their work dirs deleted. The evidence dir is 146 MB (binary copies).

# Design: many bots on many cores, and what it means for the FileNode spill (label: design)

Evidence directory: `$SCRATCH/arch/design/` (called E below).

Inputs:
* the four research labels: `arch/baseline`, `arch/multiprocess`, `arch/multithread` and `arch/disk`;
* the spill design: `spill/results/design.md`;
* the code. I re-checked every file:line cited here in the server tree and in `src-pr3/td`.

New in this document: one experiment with three small single-process fixes (§1.6). It was measured under the bench lock.

Nothing in /home/user/telegram-bot-api was changed. "(est.)" marks an estimate. Every other number was measured, either by a research label or by me (§6).

---

## 0. Short answer

**1. The user is right about the cores, but the work splits differently than "network thread, JSON thread".**
* One thread, scheduler 4, runs all HTTP, JSON and Bot API logic of all bots.
* The main thread, scheduler 0, runs all TDLib instances.
* One process used at most 1.42 cores in every offline test. The upper bound is about 2.3-3 cores (est.).

**2. The cheapest fix is about 10 lines and was measured here.**
* Today every request wakes scheduler 2 just to free its buffers (Query.h:139). Freeing small queries in place removes that wake-up.
* At saturation it cut scheduler 4's CPU per request by 16-33% and the whole server's CPU by 6-45%, depending on the mix.
* The sustained rate of one process went up:
  * getMe: from about 40k to at least 60k req/s;
  * TDLib-bound requests: from about 25k to at least 35k req/s;
  * the realistic mix: from about 25k to at least 35k req/s.
* Tests:
  * 18 restart-test scenarios (9 per variant) passed;
  * an upload temp-file check passed;
  * latency_ab showed 0 failures and -20% CPU per request.

**3. The fastest multi-core path needs no code.**
* Run K server processes with `--filter r/K` behind HAProxy, or give each bot its shard's base URL.
* Measured: 1.98x at K=2 and 2.87x at K=3, when each process is pinned to its own core.

**4. An in-process "scheduler" rework has two very different parts.**
* TDLib groups (Td instances spread over M threads):
  * cheap: a 149-line server-only prototype;
  * they help only when TDLib is the bottleneck, and offline it never was.
* Splitting scheduler 4 (Clients and HTTP):
  * 1000-2000 lines in Client.cpp (est.);
  * it buys what K processes already give.
* A general work-stealing scheduler is not possible without rewriting TDLib. The smallest unit that can move between threads is a whole Td instance: TDLib has 6,687 direct `td_->X_manager_->` calls in 84 files.

**5. Disk: isolation removes the latency objection, but only for single-bot processes on a local SSD with batched reads.**
* Isolation does not change the payoff: about 32 MiB per 1M files of one bot.
* Build spill Stages 0-3 now. Build no disk tier.

---

## 1. Where the limits are today (measured)

### 1.1 What runs where

Sources: docs/architecture/README.md:101-115, ClientParameters.h:56-103, Client.cpp:8979-8980, Global.cpp:29-35.

| Thread | Work |
|---|---|
| 0, main thread | Every Td instance: request handling, TL parsing, updates. Also the main loop and the GetHostByNameActor front |
| 1 (Td+1, the database scheduler) | For bots, the main MTProto sessions of every instance (Global.h:672-674) |
| 2 (Td+2, the GC scheduler) | Frees the buffers of every Query (Query.h:139), runs TDLib GC and malloc_trim |
| 3 (Td+3, slow network) | File transfers, TdDb open and close (each td.binlog) |
| 4 | Everything else for all bots, listed below |
| 5 | Watchdogs |
| 9 | tqueue.binlog and webhooks_db.binlog |

Scheduler 4 runs:
* ClientManager, all Client actors, WebhookActors and BotStatActors;
* both HTTP servers and every connection (HttpServer.h:69-73);
* all JSON parsing and encoding;
* the single-threaded shared structures (ClientParameters.h:36-43): tqueue_, query_list_, event_buffer_, BotMetrics and the CPU context map.

### 1.2 Which thread saturates first

Source: baseline, 8 bots, after 600 s of uptime, server on 3 cores.

| Mix | Sustainable | Peak | First thread near 100% | Marginal CPU per request |
|---|---|---|---|---|
| getMe | 30k req/s | 43.6k | scheduler 4 (92-97%) | s4 23.0 µs, s2 4.3 µs |
| TDLib-bound (getChatMember + getFile) | 20k | ~31k | scheduler 4 (96%); s0 only 26-34% | s4 31-34, s0 8.5-12.5, s2 5.0, s5 1.3-2.4 µs |
| getUpdates, 100 updates per answer | 20k (2.0M updates/s) | 24.3k | scheduler 4 (94%) | s4 39.8 µs |
| realistic mix (40% TDLib-bound) | 15k | ~34.8k | scheduler 4 (94-97%); s0 ~20% | s4 30.5, s0 6.4 µs |

* With 1, 8 or 64 bots, the per-request cost and the saturating thread were the same.
* Scheduler 4's time is mostly kernel work:
  * sendmsg: 33-36%;
  * eventfd writes that wake other threads: 20-34%;
  * read: 12-19%.
* Bot API logic is only about 17% of scheduler 4's time for getMe.

### 1.3 Ceiling of one process

* Scheduler 4 caps all HTTP and Bot API work at one core. Scheduler 0 caps all TDLib work at one core.
* The most one process used offline was 1.42 cores.
* An unpinned process on 3 cores reached 38.8k rps. The same process pinned to ONE core reached 63.0k rps.
  * Cross-core wake-ups are expensive on this Firecracker VM.
  * This was multiprocess's getChatMember load on processes older than 600 s.
* On a 32-core machine one process uses under 10% of the machine (est.).

### 1.4 Several processes

Source: multiprocess. Processes older than 600 s, one core each.

| K | rps | Scaling |
|---|---|---|
| 1 | 63.0k | 1.00x |
| 2 | 124.9k | 1.98x |
| 3 | 180.9k | 2.87x |

* Pinning is needed. Two processes floating over 3 cores reached only 32.0k (fresh processes).
* Cost per extra process: 16.2 MiB RSS, 13 threads, and 0.88% of a core when idle after 600 s.
* Router cost per tiny request:
  * HAProxy: about 15 µs;
  * nginx: about 26 µs.
* After kill -9 of one shard, the other shard's bots had 0 errors and an unchanged p99 (1.86-1.99 ms).

### 1.5 What the offline tests cannot model

The real load on scheduler 0 is unknown. It could saturate before scheduler 4 in production. Only production metrics can decide (§5). The offline tests leave out:
* MTProto encryption and I/O (scheduler 1);
* TL parsing of real results and updates on scheduler 0;
* incoming updates and their JSON and TQueue work on scheduler 4;
* webhook TLS on scheduler 4;
* files (schedulers 3 and 6);
* thousands of connections and short-lived connections;
* network waits;
* the non-local flood checks;
* bare-metal costs of syscalls and wake-ups.

### 1.6 New: three small single-process fixes (measured here, under the lock)

**The changes.** Diffs: E/quick-query.diff and E/loop.diff.

* **Q, the query buffers.** Query.h:134-142 always moves the buffers of a finished query to scheduler 2 with `destroy_on_scheduler`. That costs one cross-thread wake-up per request.
  * The variant frees them in place when `files_` is empty and the buffers are below 64 KiB.
  * Queries with files still go to scheduler 2, because `~HttpFile` unlinks the temp file (td/tdnet/td/net/HttpFile.cpp:15-19).
  * Diff size: +10/-2 lines.
* **W, the watchdog kick.** telegram-bot-api.cpp:743 kicks the watchdog on every main-loop iteration. The variant kicks it only when `next_watchdog_kick_time` is due.
* **L, the first 600 s.** telegram-bot-api.cpp:680 starts `next_watchdog_kick_time` at `start_time`. For the first 600 s, run_main therefore gets a timeout in the past (telegram-bot-api.cpp:687). Scheduler 0 then sleeps at least 1 ms in poll, even with ready actors (Scheduler.cpp:512-514, 576-598).
  * The variant starts the value at `start_time + 600`.

**Variants.**
* qonly = Q.
* loop = W+L.
* quick = Q+W+L.

Each variant has 8 bots. The servers ran on CPUs 0-2 and the open-loop generator on CPU 3.

**Aged servers.** Uptime 727-2300 s; file E/bench/aged2.jsonl. Each cell gives p99, then scheduler-4 µs per request, then total server µs per request.

| Mix @ offered rate | stock | qonly (Q) | quick (Q+W+L) |
|---|---|---|---|
| getMe 40k | 52.7 ms / 24.0 / 28.9 | 0.36 ms / 16.3 / 17.3 | 0.61 ms / 16.6 / 17.9 |
| getMe 50k | overload: 43,958 req/s, p99 2.85 s / 22.4 / 28.5 | 1.44 ms / 14.7 / 15.6 | 2.11 ms / 14.5 / 15.5 |
| getMe 60k | overload: 49,620 req/s, p99 3.15 s / 19.2 / 24.0 | 3.46 ms / 13.0 / 13.8 (s4 at 77.5%) | 11.4 ms / 12.8 / 13.8 |
| TDLib-bound 25k | 20.7 ms / 34.0 / 56.8 | 2.30 ms / 28.4 / 50.1 | 0.55 ms / 28.1 / 40.8 |
| TDLib-bound 30k | overload: 29,881 req/s, p99 295 ms / 32.8 / 49.4 | 0.84 ms / 24.8 / 44.1 | 6.72 ms / 25.2 / 36.2 |
| TDLib-bound 35k | 112.6 ms / 27.2 / 42.9 | 0.58 ms / 22.9 / 40.3 | 38.4 ms / 23.6 / 33.7 |
| realistic 25k | 25.9 ms / 32.9 / 49.2 | 0.54 ms / 24.7 / 36.9 | 0.35 ms / 25.8 / 31.5 |
| realistic 35k | 107.5 ms / 26.9 / 40.7 | 1.73 ms / 22.6 / 32.1 | 1.30 ms / 22.0 / 27.4 |

Other threads in the same runs, TDLib-bound mix at 25k / 30k / 35k:

| Thread, µs per request | stock | qonly | quick |
|---|---|---|---|
| scheduler 2 | 4.4-5.4 | 0.01 | 0.01 |
| scheduler 0 | 13.1 / 9.0 / 9.1 | 16.7 / 14.2 / 13.3 | 11.3 / 9.3 / 8.3 |
| scheduler 5 | 1.6-2.9 | 2.8-3.3 | 0.04 |

**W+L alone (aged; file E/bench/aged.jsonl).**
* On the TDLib-bound mix it lowered scheduler 0's cost by 36-42% and scheduler 5's by about 3 µs per request.
* But it raised scheduler 4's cost by 3.2-3.4 µs per request: 36.1 → 39.4 µs at 20k and 31.5 → 34.7 µs at 25k.
* Its capacity got worse:
  * loop overloaded at 30k (p99 215 ms) and managed only 29.0k of an offered 35k;
  * stock held 30k (p99 32 ms) and handled 34.9k of 35k, with a p99 of 131 ms.
* Likely cause: a sleeping scheduler 0 makes every send from scheduler 4 write the eventfd (MpscPollableQueue.h:57-65). The same effect costs TDLib groups +2.6-4.6 µs per request (multithread).
* Together with Q (quick vs qonly), scheduler 4's cost did not change measurably (-0.6 to +0.4 µs). Scheduler 0's cost fell by 32-38%.

**Fresh servers, first 600 s.** TDLib-bound mix, uptime 26-203 s; file E/bench/fresh.jsonl.
* L lowers p50:
  * at 15k: stock 1.26 ms, loop 0.13 ms;
  * at 25k: stock 3.36 ms, loop 0.17 ms.
* But L raises CPU per request in that window to the steady-state level: 50.4 → 64.0 µs at 15k. The 1 ms poll of stock batches work.
* With Q included (quick), CPU stays at the stock level: 52.2 µs at 15k and 39.5 µs at 25k.

**latency_ab.py gate.** Fresh servers in every round, so this is the first-600-s regime. 12 rounds, 2000 req/s, file E/run_ab.log.
* Failures: 0 of 324,036 requests for each of stock, qonly and quick.
* CPU per request:
  * qonly: -18.9 µs, CI [-19.3, -18.1], from a stock median of 93.1 µs;
  * quick: -21.3 µs.
* TDLib probe p50 for quick: -0.92 ms, CI [-0.94, -0.90].
* p50 and p99: PASS for both variants.
* p99.9: INCONCLUSIVE for both, with 12 rounds. The documented gate uses 40 rounds (VERIFICATION.md:335-347).

**Correctness checks.**
* restart_test passed for quick (webhook, polling, polling_pending, drain_timeout, restart_all, close_during_restart, metrics, resources, memory).
* restart_test passed for qonly (webhook, polling, restart_all, webhook_change, shutdown_during_restart, cancel_with_getupdates, metrics, resources, memory).
* E/func_tempfile.py passed on stock, qonly and quick:
  * multipart bodies of 100 B, 100 kB and 5 MiB;
  * a temp file exists while the body arrives and is deleted after the answer;
  * JSON bodies of 10 B and 70 kB.

**What it means.**
* On this VM a cross-thread wake-up costs scheduler 4 about 8-10 µs per request. Removing the per-request wake-up of scheduler 2 is the biggest single-process win found so far.
* Per-process capacity with Q, from scheduler 4's cost per request (est.):
  * getMe: about 68-77k req/s;
  * TDLib-bound mix: about 44k req/s;
  * realistic mix: about 44k req/s.
* The generator was at 82% of its core at 60k, so the measured ceiling is a lower bound.
* The same lesson applies to every multi-threaded design below: each extra hop to an idle thread costs an eventfd write plus a read. Batching cross-thread messages matters more than adding threads.

---

## 2. Options compared

Option list:
* **A.** Status quo.
* **B.** K processes with `--filter r/K` behind a router.
* **C.** M TDLib thread groups in one process (Td sharding only).
* **D.** C plus splitting scheduler 4: D1 moves HTTP I/O off it, D2 shards the Client actors.
* **E.** One process per bot.
* **F** (my variant). B with an explicit bot→shard map: a HAProxy map file with id % K as the default, plus server allow/deny lists. Hot bots get their own process (E only for them).
* **G** (my variant). C with a balancer that moves bots between groups through the fork's graceful restart.

### Throughput scaling

| Option | Throughput |
|---|---|
| A | One process used at most 1.42 cores offline. Scheduler 4 caps it at 25-44k simple req/s (stock); Q raises that by 35-45% |
| B | Near-linear when pinned: 1.98x (K=2), 2.87x (K=3). Both serial threads scale. The router costs 15 µs (HAProxy) or 26 µs (nginx) per tiny request; client-side routing costs 0 |
| C | TDLib work only: 2.07x at M=2 on a TDLib-heavy synthetic load. 0x on normal mixes. Scheduler 4 pays +2.6 µs (M=2) or +4.6 µs (M=3) per request, so light-mix capacity falls by 8-14% |
| D | D1: 1.3-1.8x headroom on scheduler 4 (est.), but it adds 2 hops per request. D2: close to B (est.) |
| E | Like B with K = N. One bot's ceiling is one process: about 22k unpinned or 55-63k pinned of getChatMember (est.) |
| F | Like B, plus a hot bot can get its own core |
| G | Like C, with better balance of TDLib CPU |

### Isolation: stalls, crashes, memory

| Option | Isolation |
|---|---|
| A | None. One 60-ms TDLib burst raises every bot's p99 to 80.9 ms. A crash kills all bots |
| B | Stalls and crashes reach N/K bots. After kill -9, the other shard had 0 errors. A cgroup per shard is possible |
| C | TDLib stalls stay in the group: the other groups' p99 was 0.30-0.66 ms under 60-ms bursts. A CPU hog leaks a little (1.5-3.2 ms). A crash still kills all bots |
| D | Like C |
| E | Full, per bot |
| F | Like B. Hot bots are fully isolated |
| G | Like C |

### Memory overhead

| Option | Memory overhead |
|---|---|
| A | Base process: 16.2 MiB |
| B | +16.2 MiB RSS, +13 threads and +0.88% of a core when idle, per process |
| C | +4.5-5 MiB RSS, +4 threads and +0.3% of a core when idle, per group. One glibc arena per thread |
| D | C plus per-shard copies of the shared structures (est. small) |
| E | 16.2 MiB per bot: 100 bots ≈ 1.6 GiB, 1300 threads and 0.9 core idle (est.) |
| F | B plus one process per hot bot |
| G | Like C |

### Operations: router, resharding, metrics, upgrades

| Option | Operational cost |
|---|---|
| A | Lowest |
| B | A router; K dirs, ports and units; K scrape targets. Resharding means stopping shards and running the binlog tool. Upgrades roll shard by shard. Two traps: two shards on one port silently split traffic (SO_REUSEPORT, ServerSocketFd.cpp:336-337), and a wrong `--filter` erases webhooks (ClientManager.cpp:748-752) |
| C | One process. A group label in metrics. Optional per-group affinity |
| D | Like C |
| E | N units and N router entries |
| F | B plus a map file that HAProxy can update at run time. A per-bot move stops 2 shards (est.) |
| G | C plus balancer settings |

### Code changes and upstream-merge risk

| Option | Code and merge risk |
|---|---|
| A | None |
| B | None required. The hardening patches H1 and H3 are 35-55 lines (est.), low risk |
| C | 350-500 lines, 1-2 weeks (est.). The prototype is 149 lines. It touches one call in Client.cpp. Low risk |
| D | D1: 200-400 lines, low-medium risk. D2: 1000-2000 lines, 4-8 weeks, high risk, because upstream rewrites Client.cpp in every Bot API release (all est.) |
| E | None: `--filter=<id>/18014398509481984` |
| F | 40-60 lines for allow/deny lists (est.), a router map, and a tool extension for per-bot moves (est.) |
| G | C plus 100-200 lines (est.) |

### Effect on the fork's features

| Option | Fork features |
|---|---|
| A | Unchanged: one restart at a time per process; the memory limit is the process RSS |
| B | Each process restarts independently, so up to K restarts run in parallel. Set `--tdlib-restart-memory-limit-mib` to budget/K. HeapSampler, CpuSampler and metrics work per process; add a `shard` label |
| C | Restarts can run one per group. HeapSampler needs the StackAllocator warm-up fix (the memory scenario failed without it). The restart_test.py:738 constant must change. M=3 gives 20 scheduler series. malloc_trim walks more arenas |
| D | C plus atomic or per-shard BotMetrics, and the 8 `get_actor_unsafe` sites must change |
| E | The per-bot memory limit equals the process limit |
| F | Like B |
| G | Moves bots by graceful restart, which delayed requests by at most 0.52 s in the tests |

### Effect on the disk-spill question (§4)

| Option | Disk spill |
|---|---|
| A | A synchronous read stalls all bots, and a read error kills all bots. No |
| B | Stall and crash radius are N/K bots. Co-located bots still pay the full stall. No |
| C | Stall radius is N/M bots, but a crash kills all. No |
| D | No |
| E | Acceptable on local NVMe or SATA SSD with packed blocks and batched prefetch. The payoff is small |
| F | Possible for the hot bots only |
| G | No |

**What each option opens up.**
* **B:**
  * K times the capacity of both serial threads;
  * canaries per shard: a new binary or new options, such as the spill, on one shard;
  * a cgroup and memory limit per shard;
  * parallel graceful restarts;
  * rolling upgrades with partial downtime.
* **C:**
  * TDLib CPU scaling inside one process;
  * TDLib stalls (a big database close or open during a restart, a cold sticker set) hit only one group;
  * one watchdog per group, with stack traces;
  * restarts in parallel per group;
  * load balancing by graceful restart (G).
* **E:** per-bot crash and memory isolation. It is the only layout where a disk tier is defensible.

**Why not a general work-stealing scheduler.**
* TDLib actors are fixed to a scheduler. The managers of one Td call each other directly: 6,687 `td_->X_manager_->` call expressions in 84 files of td/telegram (§6).
* So the unit that can run in parallel is a whole Td instance with its actors and sessions. That is what TDLib's own MultiImplPool does (td/telegram/Client.cpp:429-445: clamp(hw, 8, 20)·5/4 groups) and what C does.
* `Actor::migrate` exists (tdactor Actor-decl.h:75), but not for a Td's actor tree with sessions on its database scheduler.
* The fork's graceful restart already closes and reopens an instance in ≤0.52 s (RESTARTS.md:55-56). "Migration" can therefore be a restart into another group, which is G.
* On the Bot API side the unit is a Client actor. All Clients share structures that only scheduler 4 owns, and 8 synchronous `get_actor_unsafe` reads depend on that.
* Every added cross-thread hop costs an eventfd write plus a read (§1.6).

---

## 3. Recommendation and staged plan

### Stage 0 — now, 1-2 weeks, in parallel with spill Stage 0

**0.1 Land Q** (Query.h:134-142; E/quick-query.diff).
* Rule: free in place if `files_.empty()` and the buffers (container_ plus answer_) are below 64 KiB. Otherwise call `destroy_on_scheduler` as today.
* Tests to add:
  * port E/func_tempfile.py into test/restart/restart_test.py as an `uploads` scenario: a multipart body above the in-memory limit leaves no file in `--temp-dir`, and a 70 kB JSON body works;
  * run the full restart_test (19 scenarios), test_docker and `latency_ab.py --rounds=40`.
* Merge risk: a small hunk in an upstream header.
* Rollback: revert. No state is involved.

**0.2 Land W+L as a separate commit, after Q** (telegram-bot-api.cpp:680 and :743; E/loop.diff).
* Gate it with latency_ab plus a scheduler-4-saturated throughput run, because W+L without Q cost scheduler 4 3.2-3.4 µs per request.
* Expected effect: scheduler 0 -32-38%, scheduler 5 ~0, TDLib p50 in the first 600 s -0.9 ms.

**0.3 Collect production numbers for 7 days or more** (queries in §5). The key unknown: which of scheduler 4, scheduler 0 and scheduler 1 is busiest at peak, and how skewed the bots are.

**0.4 Ops experiments on one canary process:**
* `--memory-verbosity=2` instead of the default 3 (telegram-bot-api.cpp:344). The default formats every TDLib request, result and update with to_string; that was about 10% of scheduler 0's busy time offline.
* Pinning: `--cpu-affinity` to 1 core against 2 cores, on production hardware. Unpinned vs pinned was 38.8k vs 63.0k rps on the VM.

### Stage 1 — K shards, with no required code

Start when production shows that a serial thread is busy, or when you want blast-radius limits or canaries.
* Trigger: peak `rate(tgbotapi_thread_cpu_seconds_total{scheduler="4"}[1m])` or `{scheduler="0"}` above 0.6 (est.; queueing grew steeply above about 0.8 offline). Or a scheduler-4 lag p99 above 10 ms.

**Process layout, shard r of K:**
* `--dir=/var/lib/tba/shard<r>/`;
* `--temp-dir=/var/lib/tba/tmp<r>/`;
* `--files-dir=/var/lib/tba/files/`: shared by all shards and separate from every `--dir`, so a /file/ alias never exposes td.binlog;
* `--http-port=<8100+r>` and `--http-stat-port=<8200+r>`;
* `--filter=<r>/<K>`;
* `--log=/var/log/tba/shard<r>.log`;
* `--tdlib-restart-memory-limit-mib=<budget/K>`;
* `--cpu-affinity=<mask of the shard's core(s)>`;
* the usual `--local` and api-id options.

Use a systemd template unit `telegram-bot-api@.service` with `EnvironmentFile=/etc/tba/shard%i.env`, `KillSignal=SIGTERM`, `TimeoutStopSec=60`, `Restart=always` and `MemoryMax=<budget/K plus headroom>`.

**Router: HAProxy.** The tested K=3 config is E-multiprocess `router/examples/haproxy-k3.cfg`.
* Generic form:
  `http-request set-var(txn.botid) path,field(2,/),regsub(^bot,),field(1,:) if { path_beg /bot }`, then
  `http-request set-var(txn.shard) var(txn.botid),mod(K)`, then
  `use_backend shard%[var(txn.shard)]`.
* Settings, all tested by multiprocess:
  * `option http-keep-alive`;
  * client and server timeouts of 120 s (long polls last up to 50 s);
  * `http-request set-header X-Real-IP %[src]`, which overwrites any client value;
  * no retry to another shard;
  * a JSON 404 for unparsable paths;
  * a health check `GET /` that expects 404 (it proves scheduler 4 is alive).
* nginx is fine when K divides 100 (regex map). Raise `keepalive_requests` (the default of 1000 closes connections) and set `proxy_request_buffering off` and `client_max_body_size 2000m`.
* If you control the bot clients, give each bot its shard's base URL and skip the router. That saves about 15 µs per request.
* Do not route stat ports.

**Capacity rule (est.):**
* K ≥ peak max(s4, s0) of today's process / 0.6. Then double, so that K grows in powers of 2.
* Router cores ≈ peak req/s × 15 µs. For example, 40k req/s needs about 0.6 core.
* One pinned core per shard was best on the VM. Re-check 1 vs 2 cores on production hardware (Stage 0.4).

**Metrics and alerts:**
* one Prometheus target per shard with a `shard` label; fleet views use `sum without(instance, shard)(...)`;
* alert when `rate(tgbotapi_rejected_requests_total{reason="misdirected_token"}[5m]) > 0` (a router bug);
* alert on router 502 by backend and on HAProxy backend DOWN;
* alert when a shard's `rate(tgbotapi_thread_cpu_seconds_total{scheduler="4"}[5m]) > 0.6` (split the shard);
* alert when `tgbotapi_scheduler_max_lag_seconds > 0.1`.

**Hardening patches.** Recommended before K > 2. Each is fork-owned and low risk.
* **H1, filter guard** (est. 20-30 lines, in telegram-bot-api.cpp near :254-266 or in ClientManager start-up before :742).
  * At the first start, write `<dir>/filter` = "r/K".
  * At later starts, refuse to start on a mismatch unless `--accept-filter-change` is given.
  * This stops swapped volumes from permanently erasing webhooks ("DROP WEBHOOK", ClientManager.cpp:748-752).
* **H2 (optional)**: skip foreign webhooks instead of erasing them (ClientManager.cpp:749-752). Not needed when H1 is used together with the reshard tool.
* **H3, port guard** (est. 15-25 lines, before the HTTP servers are created, telegram-bot-api.cpp:~643-671).
  * Refuse to start if something already answers on the API or stat port.
  * Listeners use SO_REUSEPORT, so a second shard binds silently. In a test, 19 of 40 new connections then got 421.

**Tests to add** (new test/shard/shard_test.py, offline with testlib; est. 200-300 lines):
* (1) With K=2, the own bot gets 200, a foreign bot gets 421, and `misdirected_token` grows.
* (2) A webhook survives a shard restart.
* (3) A wrong `--filter` is refused (H1).
* (4) A second process on a used port is refused (H3).
* (5) K=1→2 by plain binlog copy keeps pending update ids, the webhook URL and id continuity. Port multiprocess reshard_test case B.
* (6) If haproxy is installed: mod routing, a JSON 502 when a shard is down, and getUpdates with timeout=3 returns after 3 s.

**Rollout:**
1. Put HAProxy in front of today's single process, as K=1. Validate keep-alive, timeouts, X-Real-IP and the router's CPU.
2. Stop the process (SIGTERM, 60 s grace) and back up the dir.
3. Create shard0 and shard1, and copy both binlogs into both.
4. Move the `<token>` dirs by id % 2 (a rename on the same file system).
5. Start both shards with `--filter 0/2` and `1/2`, and switch HAProxy to mod 2.
   * Downtime is stop + copy + start: seconds (est.).
6. Watch for 24 h.
7. Grow by doubling. Each shard r splits into r and r+K, one shard at a time. The router uses %2K for split shards and %K for the others.

Never use logOut to move bots: it deletes the dir (Client.cpp:10392-10400).

**Rollback (K→1):**
1. Stop all shards.
2. Run `reshard-binlogs 1 0 <new dir> <old dirs...>` (E-multiprocess `reshard/`). The tool accepts several old dirs. K→1 itself was not tested (est.).
3. Move the token dirs back.
4. Point HAProxy at one backend and start the single process.

**Upgrades:** restart one shard at a time. Only that shard's bots get JSON 502 until it is up. In the test, the first OK came 8-15 ms after the restart began.

### Stage 2 — conditional

**2a. F, explicit placement.** Do it when one bot's share of TDLib or client CPU exceeds about 1/(2K) (est.), or when bots must move one at a time.
* Router: before the mod line, add
  `http-request set-var(txn.shard) var(txn.botid),map_int_int(/etc/haproxy/bot-shard.map,-1)` and apply `mod(K)` only `if { var(txn.shard) -m int lt 0 }`. This was not tested.
* Update the map at run time with HAProxy's `add map` / `set map`.
* Server: `--filter-file` with `+<id>` (always serve) and `-<id>` (never serve) on top of `r/K`. Change TokenRange (ClientManager.h:40-46), parse the option near telegram-bot-api.cpp:254-266, and use it at ClientManager.cpp:87 and :749 (est. 40-60 lines).
* A hot bot then runs alone with `--filter=<id>/18014398509481984` (tested) and a `-<id>` entry on its modulo shard.

**2b. E** for a few bots that are very heavy, very large or very critical.

**2c. C/G, TDLib groups inside each shard.**
* Triggers (est.):
  * a shard's scheduler 0 is above 0.7 while its scheduler 4 is below 0.5;
  * or `tgbotapi_scheduler_max_lag_seconds{scheduler="0"} > 0.1` hurts other bots (restarts, cold sets);
  * or you need parallel restarts.
* Production design (from the prototype, multithread variant.diff):
  * add `tdlib_group_` to ClientInfo (ClientManager.h:66-106);
  * choose the group in `ClientManager::create_client_actor` (ClientManager.cpp:183-194): least loaded by `rate(tgbotapi_bot_cpu_seconds_total{part="tdlib"})`, kept across restarts;
  * pass it to the Client constructor, and use `SharedData::get_tdlib_scheduler_id(group)` at Client.cpp:8979-8980;
  * `get_thread_count() = 12 + 4(M-1)` (ClientParameters.h:101-102);
  * a Watchdog per group, kicked from the group thread;
  * thread names, the StackAllocator warm-up and optional per-group affinity;
  * a metric mapping group to scheduler;
  * docs: METRICS.md:174-177 and docs/architecture/README.md:101-115;
  * tests: fix restart_test.py:738 and add an M=3 scenario.
* G adds:
  * a periodic balancer: if the hottest group exceeds 1.3× the mean (est.), restart its heaviest bot into the coolest group through `start_restart` (ClientManager.cpp:401);
  * `restarting_client_id_` per group (ClientManager.cpp:293-296, 409, 454).
* Effort: 350-500 lines, plus 100-200 for G (est.).
* Land Q first: C adds scheduler-4 wake-ups.

### Later, only on evidence

**D1, HTTP I/O off scheduler 4** (est. 200-400 lines). Only if one bot alone uses more than about 0.5 core of client CPU (`rate(tgbotapi_bot_cpu_seconds_total{part="client"}[5m])`). That is the only case K processes cannot solve. Each extra hop costs a wake-up (§1.6), so measure first.

### Never

* D2, sharding Clients inside one process. It costs 1000-2000 lines in Client.cpp, which upstream rewrites in every Bot API release, and B gives the same parallelism.
* A general work-stealing scheduler.
* Shared `--dir` between processes.
* A disk tier in any multi-bot process.
* Synchronous FileNode disk reads on a TDLib thread shared by several bots.

### Order relative to the FileNode spill (Stages 0-3)

* **Now, in parallel:** spill Stage 0 and arch Stage 0. They touch different files:
  * the spill uses td-patch 0003 (td/telegram/files/FileManager.{h,cpp}) and 0001 (Requests.cpp);
  * arch Stage 0 uses telegram-bot-api/Query.h and telegram-bot-api.cpp.
* **Spill Stages 1-2** (inline FileIdInfo, FpIndex) do not depend on any architecture choice.
* **Stage 1 (K shards)** can happen at any time, because it needs no code. If it is in place before spill Stage 3, use one shard as the Stage-3 canary: enable `--tdlib-file-spill-delay-seconds` on that shard only. Stage 3 adds a new fatal path (LOG(FATAL) on a decode failure, design.md §3.9), and a canary shard limits it to N/K bots.
* **C** comes only after production data shows that TDLib is the bottleneck.
* Neither track blocks the other.

### Changes to the spill design caused by this work

* **S1. One sweep budget per TDLib thread, not per instance.** Use a thread_local token bucket: ≤1 ms per 100 ms per thread, shared round-robin by the instances on that thread.
  * Why: design.md §3.5 gives each instance its own budget of ≤1 ms per 100 ms. With N large instances on one thread, their backlog drains after a server start add up to N ms per 100 ms on scheduler 0 (est.).
  * Under C, each group thread gets its own budget automatically.
* **S2. The disk guard becomes thread_local, per TDLib thread** (design.md §3.12 says "process-wide static"). Do this only if a disk tier is ever built.
* **S3. Never hard-code scheduler 2.** An I/O actor must use the instance's `G()->get_gc_scheduler_id()` or a dedicated thread. Under C, scheduler 2 is group 0's GC thread only. Global.cpp:30-34 derives the helpers as Td+1..3, clamped.
* **S4. Read with O_DIRECT, not buffered** (design.md §3.12). Under promote-on-read, cached pages only duplicate RAM. O_DIRECT writes and reads charged 0 to a memory cgroup; buffered reads charged +128 MiB (disk §2.3).
* **S5. Disk tier only in single-bot processes, with a per-bot gate:** D ≤10 ms per event and ρ ≤1% per thread. This replaces the all-bot gate for that case.
* **S6. With B, set the process memory limit to budget/K.** The per-bot limit is unchanged.
* **S7. Rollout of Stage 3:** canary per shard as above. Try jemalloc on the canary. The spill needs it for immediate RSS return, and C needs it for per-thread arenas. HeapSampler is tested with jemalloc.

### Changes to the architecture plan caused by the spill

* The spill shrinks the registry: 606 → about 72 MiB on the reference workload (est.). RAM then limits bots per shard much later, and K is set by CPU.
* The sweep and restores cost about 1-2 µs each on the TDLib thread (≈10 µs/s at R ≈ 7.7/s, est.). That does not change K.

---

## 4. Can we write cold FileNodes to disk after this?

### 4.1 Who is affected (code plus measurement)

| Architecture | Who a disk stall freezes | Who a read error kills |
|---|---|---|
| A status quo | all N bots | all N bots |
| B K processes | N/K bots | N/K bots (kill -9 test: only the killed shard's bots got 502) |
| C/G M groups | N/M bots (other groups measured flat) | all N bots |
| D | like C | all N bots |
| E one bot per process | 1 bot | 1 bot |

Why a read error is fatal:
* `FileNodePtr::get` CHECKs (FileManager.cpp:559-563).
* TDLib builds with `-fno-exceptions` (TdSetUpCompiler.cmake:53), so a failed restore cannot unwind.

The stalled bot itself pays the full event duration D. Measured on the stalled bot with a 400-read serial burst (NVMe-like):
* p99 23.0-23.8 ms;
* p99.9 32.8-33.3 ms;
* its own getMe stayed flat.

### 4.2 Per disk type

Gate: D ≤10 ms per event and ρ ≤1% per thread.

| Disk | Single read | 400 scattered reads, serial / batched | A, B, C, D | E (one bot per process) |
|---|---|---|---|---|
| Local NVMe | OK | 32 ms fail (measured) / 0.9 ms OK (modelled) | no | acceptable with packed blocks and batched prefetch |
| SATA SSD | OK up to 20-50/s | 80 ms fail (measured) / 4.6 ms OK | no | acceptable with prefetch |
| io2 | OK up to 20/s | 7-25 ms batched: borderline | no | rare single reads only |
| gp3 | ~1 ms | ≥134 ms batched: fail | no | no |
| HDD | 12 ms: fail | 2.2-4.8 s: fail | no | no |

The batched-prefetch figures for other disks are estimates.

### 4.3 Payoff (est.)

Per-file sizes: today 908 B, RAM tier 78 B, with a disk tier 43 B.

| Files of one bot | RAM tier (Stages 1-3) | With a disk tier | Disk tier saves |
|---|---|---|---|
| 1M | 102 MiB | 70 MiB | 32 MiB |
| 10M | 1023 MiB | 704 MiB | 319 MiB |
| 100M | 9.99 GiB | 6.87 GiB | 3.11 GiB |

* That is 9-16% of the per-file total once media objects are counted.
* Memory-limit restarts would become only 1.10-1.19x rarer.
* The fixed overhead of a single-bot process (16.2 MiB RSS) equals the saving at only 0.25-0.5M cold files.
* Break-even: ≥30M cold files in one instance, with restarts not acceptable.

**Verdict:** no disk tier now. Revisit only for a single-bot process on local NVMe or SATA SSD (ext4 or XFS) with ≥30M cold files.

### 4.4 Minimal safe disk tier, if ever enabled

Combines disk §5 and design.md §3.12, with S2-S5.

1. **Scope.** Only in single-bot processes, on top of Stage 3. Gate on `!file_db_ && !keep_exact_remote_location()`. Refuse in multi-bot processes.
2. **File.** One `O_TMPFILE|O_RDWR|O_CLOEXEC` file per instance, on a dedicated volume.
   * Allow by statfs magic: ext4 0xEF53 and XFS 0x58465342.
   * Refuse tmpfs, overlay (0x794c7630), NFS and FUSE.
3. **Page cache.** O_DIRECT for writes and reads, with 4 KiB-aligned slabs. Never mmap the file.
4. **Layout.** The RAM-tier 4 KiB block, copied as is.
   * Header: format, CRC32C, instance id, block number and epoch.
   * A free-slot bitmap. Punch holes only after the write is acknowledged.
5. **Writes.** On the instance's own GC scheduler or on a dedicated I/O thread, never on another bot's thread.
   * Batches of 256 KiB-1 MiB with pwritev, and one fdatasync per batch.
   * Free the RAM copy only after the acknowledgement. At most 8 MiB in flight.
6. **Free space.** Grow with `fallocate` in 8 MiB steps after a statvfs reserve check of max(2 GiB, 10%) (est.).
   * td.binlog write and sync errors are fatal (Binlog.cpp:415, 431-437), so the spill file must never take their space.
   * On ENOSPC or EIO while writing: keep the RAM copy and stop demotion.
7. **Reads.**
   * A single block: pread, CRC check, then promote the whole block to RAM.
   * Bursts: a batched prefetch at QD ≤32. Hooks: the loop in StickersManager::get_sticker_set_object (StickersManager.cpp:2391-2410), getCustomEmojiStickers, and Td::run_request (Td.cpp:299). This is a TDLib patch.
8. **Errors.** Retry EINTR and EAGAIN; retry EIO or a CRC mismatch once; then LOG(FATAL). The supervisor restarts the process, and td.binlog and tqueue.binlog keep the bot's state.
9. **Guard.** Per thread:
   * a blocked share ≤1% over 60 s;
   * an alert when one event blocks for more than 10 ms;
   * on a trip: stop demotion and promote asynchronously;
   * disable the tier if the read p99 exceeds 1 ms.
10. **Metrics per bot.** Blocks, reads, a read-latency histogram, the maximum blocked time per event, prefetch batches, errors, ENOSPC events.
11. **Zero-code experiment instead.** A per-bot cgroup with swap and `MADV_PAGEOUT` of the cold slabs. Same latency and blast-radius profile.

---

## 5. Open questions for production data (exact queries)

1. **Which thread is the bottleneck at peak?**
   * `max_over_time(rate(tgbotapi_thread_cpu_seconds_total{scheduler=~"0|1|3|4"}[1m])[7d:1m])`
   * `histogram_quantile(0.99, sum by (le, scheduler) (rate(tgbotapi_scheduler_lag_seconds_bucket{scheduler=~"0|4"}[5m])))`
   * `max_over_time(tgbotapi_scheduler_max_lag_seconds[7d])`
2. **Cost per unit of work.**
   * Scheduler 4 per request: `rate(tgbotapi_thread_cpu_seconds_total{scheduler="4"}[5m]) / scalar(sum(rate(tgbotapi_bot_requests_total[5m])))`.
   * Scheduler 0 per TDLib event (approximate): `rate(tgbotapi_thread_cpu_seconds_total{scheduler="0"}[5m]) / scalar(sum(rate(tgbotapi_bot_tdlib_updates_total[5m])) + sum(rate(tgbotapi_bot_requests_total{method!~"getme|getupdates|getwebhookinfo|setwebhook|deletewebhook|close|logout"}[5m])))`.
   * Incoming work: `sum(rate(tgbotapi_bot_updates_total[5m]))` and `sum(rate(tgbotapi_bot_webhook_deliveries_total[5m]))`.
3. **Skew between bots** (modulo sharding vs F/E). Share of the top bots, for both parts:
   * `topk(10, sum by (bot) (rate(tgbotapi_bot_cpu_seconds_total{part="tdlib"}[5m]))) / scalar(sum(rate(tgbotapi_bot_cpu_seconds_total{part="tdlib"}[5m])))`
   * the same with `part="client"`.
4. **Memory per bot and per process.**
   * `topk(20, sum by (bot) (tgbotapi_bot_memory_bytes))`
   * `tgbotapi_process_resident_memory_bytes - tgbotapi_heap_bytes`
   * `max by (bot) (tgbotapi_bot_tdlib_objects{type="file_node"})` (after spill Stage 0 fixes the counter)
5. **Effect of `--memory-verbosity=2`** on scheduler 0 CPU per event: an A/B test on a canary.
6. **Pinning on production hardware:** 1 vs 2 cores per process, and the cost of cross-core wake-ups. All VM numbers may be pessimistic.
7. **Who controls the bot clients?** That decides whether client-side routing is possible. How do the libraries react to 421? Watch `rate(tgbotapi_rejected_requests_total{reason="misdirected_token"}[5m])`.
8. **Webhook TLS load on scheduler 4:** `tgbotapi_webhook_connections` and the webhook delivery rate.
9. **Restart frequency:** `increase(tgbotapi_tdlib_restarts_total[1d])` and `increase(tgbotapi_tdlib_failed_restarts_total[1d])`.
10. **Production disk type and file system**, and the largest cold-file count per instance. These matter only for any disk-tier revisit.

---

## 6. Commands for the new numbers (E = .../arch/design)

**Build** (under the lock): `flock -w 7200 ../bench.lock ./build.sh` and `./build.sh qonly`.
* It recompiles the server units that include Query.h with the build-pr3 compile_commands flags.
* It links against the build-pr3 static libraries.
* Binaries: E/bin-loop, E/bin-quick, E/bin-qonly. Logs: build.log and build-qonly.log.

**Servers:** `python3 bench2.py start {stock|loop|quick|qonly} 8 [--binary ...]`, using copies of the baseline drivers in E/bench.

**Fresh run** (under the lock, 21:44:40-21:47:54 UTC): `flock -w 7200 ../../bench.lock ./run_fresh.sh` → fresh.jsonl and fresh_table.txt.

**Aged runs** (under the lock):
* `./run_aged.sh getme` (21:55-21:58 UTC)
* `./run_aged.sh tdlib` (until 22:03 UTC)
* output: aged.jsonl and aged_table.txt
* `./run_aged2.sh` (22:11-22:22 UTC) → aged2.jsonl and aged2_table.txt

**latency_ab** (under the lock, 22:04:48-22:07:36 UTC): `./run_ab.sh` → run_ab.log and latency_ab.json.

**Restart tests** (under the lock):
* `python3 test/restart/restart_test.py E/bin-quick <9 scenarios>` → restart_test_quick.log
* the same with E/bin-qonly → restart_test_qonly.log

**Upload check** (functional, not under the lock): `python3 func_tempfile.py <binary>` → func_tempfile.out.

**TDLib cross-manager count** (code grep, not under the lock):
`grep -rhoE 'td_->[a-z_]+_manager_(->|\.get\(\)->)' src-pr3/td/td/telegram --include=*.cpp | wc -l` → 6687; with `-l`, 84 files.

**Cleanup:** all servers stopped, work dirs and object files deleted. E is 136 MB, mostly the three binaries.

**Caveats:**
* One 15-s run per configuration and rate. p99 values of single runs are noisy, for example stock TDLib-bound at 30k: p99 32 ms in one run and 295 ms in another.
* The per-request CPU numbers are stable across runs.
* This is a 4-vCPU VM shared with other agents.
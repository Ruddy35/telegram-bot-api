# Multi-process sharding: K servers with `--filter r/K` behind a router (label: multiprocess)

Evidence directory: `$SCRATCH/arch/multiprocess/` (called E below). The repository was not modified. Every throughput, latency, idle-cost and kill -9 number was measured under `arch/bench.lock`. Functional checks ran without the lock.

## 0. Short answer

* **How.** It works with today's code and needs no server change. Each process gets its own `--dir`, its own API and stat ports and `--filter r/K`. A router computes `bot_id % K` from the path. I tested this end to end with nginx (regex map, K=2), nginx+njs (K=3) and HAProxy (`mod` converter, K=3): 53 of 53 checks passed.
* **Scaling.** Pinned processes scale almost linearly. On processes older than 600 s, with each process on one core:

  | K | rps | vs K=1 |
  |---|---|---|
  | 1 | 63.0k | 1.00x |
  | 2 | 124.9k | 1.98x |
  | 3 | 180.9k | 2.87x |

* **One process does not parallelise.** One unpinned process on 3 cores reaches only 38.8k rps. That is 0.61x of the same process pinned to ONE core. It uses 1.4 of its 3 cores. So the user is right that one process does not use the cores. On this VM, spreading a process's threads over cores even makes it slower.
* **Cost per extra process.** 16 MiB RSS and 13 threads. Idle CPU is 2.3% of a core for the first 600 s (the 1 kHz main loop) and 0.9% after that.
* **Cost of the router.** For tiny requests the router costs about as much CPU as the server: nginx about 26 µs per request, HAProxy about 15 µs.
* **What breaks:**
  * Processes cannot share `--dir`.
  * Two processes on one port silently split the traffic, and about half the requests get 421.
  * A wrong `--filter` erases webhooks permanently.
  * Changing K needs binlog surgery. I wrote and tested a tool for it.
  * One hot bot cannot be split across processes.

## 1. What is per process (code)

| Item | Where | Shareable between K processes? |
|---|---|---|
| `tqueue.binlog`, `webhooks_db.binlog` | fixed names in `--dir`: ClientManager.cpp:709, :742. Locked with an fcntl `F_SETLK` write lock: Binlog.cpp:181, tdutils FileFd.cpp:428-505 (100 tries x 100 ms) | **No.** The second process on the same `--dir` exited with code 1 after 11.0 s: "Can't lock file .../tqueue.binlog, because it is already in use", ClientManager.cpp:717 `.ensure()` (E/func_shared_dir.out) |
| Bot TDLib dir `<dir>/<token>/` (td.binlog, cert.pem) | Client.cpp:8936-8946. Named by token, with ':' replaced by '~' if needed. TDLib locks td.binlog too | Bot sets are disjoint by filter, so names never collide. If the lock does collide, `setTdlibParameters` fails and `Client::close()` runs (Client.cpp:6899-6903). There is no rmrf on that path |
| `--files-dir` `<files-dir>/<token>/` | Client.cpp:8946, 9790-9791 | **Yes.** It is shared in the router test. Moving a bot then moves no files |
| `--temp-dir` | mkstemp names, never cleaned at start | Possible, but use one per shard so a crashed shard's orphans can be wiped on its restart |
| `--http-port`, `--http-stat-port` | listeners use SO_REUSEPORT: ServerSocketFd.cpp:336-337 | **Must differ.** Two shards on one port both bind, and the kernel splits connections: 19 of 40 new connections got 421 (E/func_shared_dir.out) |
| `/file/bot<token>/...` | the server answers 404 for any path not starting with `/bot`: HttpConnection.cpp:33-34 | The router serves it from `--files-dir` with an alias (tested: 200; td.binlog gives 404; `..` is normalised). By default `--files-dir` = `--dir`, so such an alias would serve `<token>/td.binlog` (auth keys). Set `--files-dir` separately |
| `--log` | AsyncFileLog with rotation | One file per process (or stderr per container) |
| Fork restarts | `--tdlib-restart-memory-limit-mib` compares the RSS of this process: ClientManager.cpp:367-376. Cooldown and `?restart=` are per process too | Set the limit to budget/K. Uneven shards hit it at different times |
| HeapSampler, CpuSampler (12 per process), BotMetrics, Watchdogs | in-process | No shared state; nothing breaks |
| `/metrics`, stat page | one per process | Bot series are disjoint. `tgbotapi_process_*` series are per shard |
| Flood control | per-IP new-bot limits: ClientManager.cpp:118-130. Global limits (non-local only, after 600 s): ClientManager.cpp:955-956 | Per process, so effective limits are K times higher. Per-IP control uses X-Real-IP only when the peer is local (Query.cpp:71-77). Without the header, per-IP control is off, so the router must set it |
| TQueue key | `tqueue_id` = bot user id: ClientManager.cpp:695-697 | All tokens of one bot share one queue. Routing by id keeps them in one shard |

## 2. Bot state when K changes (resharding)

A bot's state has four parts:

* `<dir>/<token>/td.binlog`.
* Pending updates in its shard's `tqueue.binlog`. This includes a persisted tombstone of the last id, so ids continue (TQueue.cpp:403-420).
* Webhook settings and allowed_updates in `webhooks_db.binlog`.
* Files in `--files-dir`.

At start, `--filter` **erases** the webhook entries of foreign bots ("DROP WEBHOOK", ClientManager.cpp:748-752). Foreign TQueue events are loaded and kept until they expire (up to 24 h).

New tool: E/reshard/reshard_binlogs.cpp, binary E/reshard/reshard-binlogs. Usage: `reshard-binlogs <K> <r> <out dir> <old dir>...`. It copies every live TQueue event, tombstones included, whose `(queue_id & (2^54-1)) % K == r`. Event ids, expiry times and data are unchanged. It does the same for webhooks_db entries. It links against the build-pr3 static libs. Old dirs are locked while a server runs, so it only works on stopped shards. Test results (E/reshard_test.py, output in E/reshard_test.out):

* **A. K=2 to K=3 with the tool.** All 5 bots kept the same pending update ids (7-10 each). The webhook bot kept its URL and 14 pending updates. allowed_updates were kept. After the move, a new update got last id + 1 on every bot.
* **B. K=1 to K=2 by plain copy of both binlogs into both new dirs.** Same result. Each copy loaded all 48 events. One "DROP WEBHOOK" line appeared in the shard without the webhook bot.
* **C. Naive: move only the bot dirs.** Pending updates were lost (0 of 7-10). The webhook was lost: url became '', so a webhook bot silently stops getting updates. Ids would restart at a random value. allowed_updates survived, because TDLib also stores them in td.binlog (Client.cpp:18784). My test expected them to be lost, which produced the one "FAIL" line. That is my wrong expectation, not a server bug.

Safe procedure:

1. Stop the affected shards (SIGTERM) and back up their dirs.
2. Run reshard-binlogs for each new shard. When K' is a multiple of K, a plain copy is enough.
3. Move the `<token>` dirs by `id % K'` (a rename on the same filesystem).
4. Switch the router.
5. Start the new shards.

Only bots of affected shards are down: stop time + tool time + start time, seconds (est.). Grow by doubling (K to 2K): each old shard r splits into r and r+K on its own, so the change can roll shard by shard. The router then uses `%2K` for split shards and `%K` for the others (expressible in regex when 2K divides 100, or in HAProxy).

The upstream live API path (deleteWebhook, close, move dir) loses undelivered updates unless the bot drains them itself. The operator also cannot re-set the webhook, because getWebhookInfo does not return secret_token or the certificate. Never use logOut: it deletes the dir (Client.cpp:10392-10400).

## 3. Misrouted requests

The filter check runs before the Client lookup (ClientManager.cpp:86-89). A misrouted request therefore creates no TDLib instance and cannot cause a double login. The answer is HTTP 421 `{"ok":false,"error_code":421,"description":"Misdirected Request: forbidden token specified"}`. Tested:

* A direct request to the wrong shard gets 421.
* A router with swapped upstreams gets 421 for every request.

421 is not a normal Bot API code. Libraries most likely raise a generic error and don't back off and retry (unverified). So 421 only protects state; the router itself must be correct. A shard without `--filter` would accept misrouted bots and log in a second TDLib session. The README says that then "there is no guarantee that it will receive all updates". So always set `--filter`.

## 4. Router

| Option | K supported | Status |
|---|---|---|
| nginx `map $uri` regex on the last 2 digits | divisors of 100: 2, 4, 5, 10, 20, 25, 50, 100 | tested with K=2 |
| nginx + njs (`js_set`, digit-by-digit mod, exact above 2^53) | any K | tested with K=3 |
| HAProxy `path,field(2,/),regsub(^bot,),field(1,:)` then `mod(K)` and `use_backend shard%[var(txn.shard)]` | any K (64-bit integers) | tested with K=3 |
| Envoy (regex route for divisors of 100, Lua filter for any K) | any K with Lua | not tested |
| Custom proxy | any K | not tested |
| Client-side routing: each bot's base URL is its shard | any K | zero router CPU; 421 catches mistakes |

Generator: E/router/gen_router.py. Examples: E/router/examples/ (nginx-k2-regex.conf, nginx-k3-njs.conf + shard.js, haproxy-k3.cfg, docker-compose.yml, prometheus-scrape.yml). The compose sketch was not run with Docker.

Required settings, tested in E/func_router.py and E/kill9.py:

* **Keep-alive on both sides.** The nginx default `keepalive_requests 1000` closes client connections every 1000 requests. That showed up as 192 loadgen errors in 2 s, and 0 errors after setting it to 1000000.
* **Streamed uploads.** `proxy_request_buffering off` with `client_max_body_size 2000m`. A 50 MiB multipart body went through and nginx wrote no temp file. The server still writes its own temp file.
* **Timeouts of 120 s**, above the 50 s long poll limit (Client.h:1839). getUpdates with timeout=3 returned after 3.00 s through both nginx and HAProxy.
* **X-Real-IP set by the router**, overwriting any client value.
* **`proxy_next_upstream off`.** Another shard can't serve the bot; it would answer 421.
* **A JSON 502 error page** for a dead shard instead of the HTML page.
* **Health checks.** HAProxy active check `GET /` expecting 404, which proves the scheduler-4 HTTP thread is alive; the test backends stayed up with it. nginx also gets a `/healthz` location.
* **Stat and metrics ports** are not routed. Prometheus scrapes each shard.

TLS termination at the router was not tested.

Router CPU, under the lock, with K=2 pinned shards:

* Direct: 86.5k rps.
* Through nginx with 1 worker: 37.8k rps, nginx at 0.98 core, so about 26 µs per request.
* Through HAProxy with 1 thread: 63.5k rps at 0.975 core, so about 15 µs per request.

A pinned shard spends 17.5-28 µs per such request. So for tiny requests the router needs roughly 0.5-1.5 cores per shard core. HAProxy is cheaper.

## 5. Measurements (all under the bench lock)

**Setup**

* 4 vCPU Firecracker VM. The machine was shared with other agents; their measurements also take the lock.
* Load: `getChatMember(chat_id=user_id=bot_id)`, answered by TDLib from local state.
* Bots: 12 offline TDLib instances, split by id. These are tokens of the 5 bot ids that TDLib knows offline (UserManager.cpp:5020-5025: 1087968824, 136817688, 1271266957, 5434988373, 489000). The token tail must be 34 base64url characters with clean low bits.
* Client: my C closed-loop epoll load generator (E/loadgen.c), 4 keep-alive connections per token, on CPU 3. Servers are pinned with taskset.

**Throughput** (rps, median of rounds; per-round values are in the jsonl files)

| Config | fresh, normal client | fresh, busy-poll client | aged > 600 s, busy-poll |
|---|---|---|---|
| K=1 on 1 core | 34.0k | 55.2k | **63.0k** |
| K=1 on 2 cores | 20.2k | - | - |
| K=1 on 3 cores (unpinned) | 22.8k | 24.2k | **38.8k** (1.41 cores used) |
| K=2, 1 core each | 88.4k | 107.1k | **124.9k** (1.98x) |
| K=2, both floating on 3 cores | 32.0k | - | - |
| K=3, 1 core each | 135.0k | 139.2k (client at 0.99 core = the limit) | **180.9k** (2.87x) |
| 1 bot, 48 connections, 3 cores | 21.8k | - | - |

* **Bot count.** One process on one core gives the same throughput with 4, 6 or 12 bots (33.1k, 34.9k, 34.3k).
* **Client wakeups.** The jump between the "normal" and "busy-poll" columns is a VM wakeup effect on the client side. A sleeping load generator's vCPU halts, and waking it is expensive. The busy-poll client keeps its vCPU awake.
* **Uptime** (E/age_test.py): an unpinned process goes from 27.1k to 38.5k rps after 600 s (+42%). A pinned one goes from 55.9k to 62.2k (+11%). That matches the docs, which say the main loop wakes every 1 ms before 600 s.
* **Busy threads** (inferred from thread creation order). Scheduler 4 (HTTP, ClientManager, Client) uses 0.58-0.74 core. The main thread with all TDLib instances uses 0.09-0.22. Scheduler 2 (GC) uses 0.09. So this load is bound by the Bot API thread, not by TDLib. Sharding duplicates both threads.
* **Why one process loses when unpinned.** Unpinned it spends 37-45 µs of CPU per request, against 17.5-28 µs pinned. sys time is about 0.4-0.55 of the server's CPU time. It makes only 1.0 context switch per request (2.35 pinned) and still uses at most about 1.4 cores. Cross-core wakeups are the bottleneck on this VM.

**Idle cost per process** (E/idle_cost.json, 60 s windows)

| | before 600 s | after 600 s |
|---|---|---|
| CPU | 2.32% of a core (main thread 1.77%) | 0.88% (main thread 0.13%) |
| Context switches | 1148/s | 383/s |
| RSS | 16.2 MiB | 16.2 MiB |
| PSS | 10.6 MiB | 7.5 MiB |
| Threads | 13 (12 without `--log`) | 13 |

With 5 idle offline bots: RSS is 40.9 MiB, about 4.9 MiB per idle offline instance. Real bots use more. CPU was 2.58% before 600 s and 0.90% after.

**kill -9 of one shard** (E/kill9.json; nginx in front; probes every 10 ms per bot; kill at t=5 s, restart at t=10 s)

* The other shard's 3 bots had 0 errors, about 1931 probes each. p99 was 1.89-1.94 ms before and 1.86-1.99 ms during the outage.
* The killed shard's bots got JSON 502 (495 of 495 probes each).
* The first OK came 8-15 ms after the restart began. Connections wait in the backlog of the early-bound listener.
* 15 of 15 unacknowledged updates survived, with the same first id.
* Requests in flight at the kill got 502. For sendMessage the client cannot know whether the message was sent.

## 6. Operations

* **Prometheus.** K targets with the same Bearer token and a shard label (example file). Aggregate with `sum without(instance, shard)`.
* **Memory limits.** Set the restart limits to budget/K per shard.
* **Logs** per shard. They contain tokens.
* **Upgrades.** Restart one shard at a time with the same dir and port, and a 60 s stop grace. Only that shard's bots see JSON 502 meanwhile. There is no zero-downtime path for one bot: the dir lock plus the double-login risk forbid two processes per bot.
* **Capacity.**
  * Shards: cores minus router cores.
  * Pinning: one pinned core per shard was best here. Re-measure 1 vs 2 cores per shard with `--cpu-affinity` / `--main-thread-affinity` on production hardware.
  * Bots per shard: limited by RAM and by the per-shard memory limit.
* **Hot bots.** One bot is one Client actor plus one Td, so its ceiling is one process: about 22k rps of this request unpinned, about 55-63k pinned (est., from the multi-bot runs). Modulo sharding cannot isolate a hot bot. Today `--filter=<bot_id>/18014398509481984` (2^54) accepts exactly that one id; tested in E/func_perbot.py: own bot OK, other bot 421. Combine it with an explicit router entry. But the modulo shard would still accept that bot if misrouted. A safe mix needs an exclude list, a small code change (est. 40-60 lines at ClientManager.cpp:87 and :749).
* **One process per bot for all bots** costs about 16 MiB, 13 threads and 0.9% of a core idle per bot (est.: 100 bots ≈ 1.6 GiB, 1300 threads, 0.9 core).

## 7. Implication for disk spill (est.)

Earlier gate results: 1 ms x 10/s passes; 2 ms x 20/s and 10 ms x 1/s fail; 400-read bursts give +29 ms at p99.9.

With K shards:

* A synchronous restore stalls only that shard's Td thread, so only 1/K of the bots wait.
* If restores spread evenly, each shard's stalled-time fraction falls by K.
* A single cold-set burst of about 30 ms still delays every request in flight on that shard. Burst cases still fail unless they are rare per shard.

With one process per bot, a burst delays only the bot that asked for the cold set, which is acceptable semantics. But it is affordable only for a few heavy bots (cost above). Sharding reduces the blast radius. It does not by itself make synchronous restores safe.

## Commands

Run from E. LOCK = `$SCRATCH/arch/bench.lock`.

| What | Command | Output |
|---|---|---|
| Scaling, fresh | `flock -w 7200 $LOCK python3 bench_scale.py 3 15 K1_1core,K1_2cores,K1_3cores,K2_1core_each,K2_shared_3cores,K3_1core_each,K1_1bot_3cores` | bench_scale_main.jsonl |
| Variants | `flock -w 7200 $LOCK python3 bench_scale.py 2 12 K1_1core,K1_1core_6bots,K1_1core_4bots,K1_3cores,K1_3cores_6bots,K2_1core_each` | bench_variants.jsonl |
| Router and busy-poll | `flock -w 7200 $LOCK sh -c 'BUSY_POLL=0 python3 bench_scale.py 2 12 K1_1core,K2_1core_each,K2_1core_each_nginx,K2_1core_each_haproxy && BUSY_POLL=1 python3 bench_scale.py 2 12 K1_1core,K2_1core_each,K3_1core_each,K1_3cores'` | bench_router_busypoll.jsonl |
| Uptime effect | `python3 age_test.py` | age_test.json |
| Aged scaling | `python3 aged_scale.py` | aged_scale.json |
| Idle cost | `python3 idle_cost.py` | idle_cost.json |
| kill -9 | `flock -w 7200 $LOCK timeout 300 python3 kill9.py` | kill9.json |
| Functional (no lock) | `python3 func_shared_dir.py`, `python3 func_router.py` (53/53 OK), `python3 reshard_test.py`, `python3 func_perbot.py` | *.out |
| Medians | `python3 summarize.py bench_scale_main.jsonl bench_variants.jsonl bench_router_busypoll.jsonl` | stdout |

age_test.py, aged_scale.py and idle_cost.py take the lock themselves (`fcntl.flock`) for their measurement windows only.

nginx 1.24, libnginx-mod-http-js and haproxy 2.8 were installed with apt. Their services were not started. Work dirs were deleted, and no server, nginx or haproxy process of mine is running.
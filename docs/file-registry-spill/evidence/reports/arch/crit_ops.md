# Critique of the "many bots on many cores" design: correctness and operations (label: critique-correctness-ops)

Evidence directory: $SCRATCH/arch/critique-correctness-ops/ (E below). Nothing in /home/user/telegram-bot-api was changed. All servers, HAProxy and nginx processes I started were stopped, and their work dirs were deleted. E is 76 KB: scripts, configs and .out files.

## 0. Verdict

* **Stage 0 (Q, W, L) is correct.** I found no thread-safety problem.
  * Every ~Query runs on scheduler 4.
  * Buffer refcounts are atomic.
  * HeapSampler charges a free to the owner that made the allocation.
  * W and L keep the watchdog's meaning.
  * Missing: doc and dashboard updates (D16).
* **Stage 1 (K shards behind HAProxy), as written, has real defects.**
  * **Correctness bug, reproduced (D1).** The documented rollback re-delivers updates that bots already acknowledged. Any merge with the reshard tool within 24 h of a plain-copy split does the same.
  * **Behaviour change, reproduced (D3).** The router's X-Real-IP header turns on a 20-per-minute / 600-per-hour limit on new bots per client IP. Clients on private or loopback addresses never had this limit.
  * **Router defects, reproduced (D4-D7):**
    * a downed shard returns HTML 503, and the outage lasts 3.8 s longer than the shard's own restart;
    * the router's 120 s timeout returns 504 or "unavailable" for requests the server may already have executed;
    * GET requests above 8-16 KB are rejected;
    * HAProxy's maxconn makes requests queue behind long polls.
  * **Ops gaps** in memory limits, the files-dir change, the port guard, the router as a single point of failure, and upgrade downtime.
* **C/G (TDLib groups) is thread-safe** by the code I checked. G's balancer as described oscillates (D11).
* **The disk section (§4) is consistent with the code.** It should add a guard against crash loops (D19).

## 1. Defects (most severe first)

### D1. Rollback and later reshards re-deliver acknowledged updates. Reproduced.

**Mechanism:**
* Rollout step 3 copies tqueue.binlog into both shards. Each shard keeps the other half's events, already queued for delivery at split time, until they expire. They expire at message_date + 86400 (Client.cpp:18904).
* reshard_binlogs.cpp copies every input event whose bot id % K' == r. It does not apply the source shard's own filter, and it does not remove duplicates.
* At load, TQueue::do_push rejects ids below the tail (TQueue.cpp:109-111), and ClientManager erases the rejected events (ClientManager.cpp:718-723). So the copy that comes first in argv wins. If that is the stale copy, updates already acknowledged come back.

**Test:** E/rollback_test.py: split K=1→2 by plain copy, then acknowledge everything on each live shard, then `reshard-binlogs 1 0 new shard0 shard1`.
* The odd bot got all 10 acknowledged updates again.
* With argv order shard1 shard0, the even bot did.
* Log: "Failed to replay 11 TQueue events".
* Half the bots are affected whatever the order.

**Fix:**
* The tool takes each input's old filter (`dir:r/K`, or reads H1's `<dir>/filter`), drops foreign events per input, and aborts if a queue id appears in two inputs.
* Use the tool for splits too; never plain-copy.
* Never combine H2 with plain copy: with H2, stale webhook entries survive and the tool's last-writer-wins `out_kv.set` would bring them back.
* Add "K→1 rollback" and "tool merge within 24 h of a plain-copy split" to shard_test.

### D2. A plain-copy split doubles TQueue RAM and pollutes metrics for up to 24 h.

**Measured under the lock** (E/tqueue_load_test.py, 22:39:16-22:39:32 UTC). The binlog had 5 bots × 100k events = 84 MiB:

| Layout | RSS |
|---|---|
| K=1 | 281 MiB |
| Plain-copy shard 0/2 | 281 MiB (all 500k events loaded) |
| Tool-built shard 0/2 | 176 MiB (300k events) |
| Empty | 16 MiB |

**Effects:**
* Foreign events expire through run_gc into tqueue_deleted_events_ (ClientManager.cpp:936-948). They appear as tgbotapi_tqueue_expired_updates_total ("updates lost") on every shard.
* The extra RSS counts against `--tdlib-restart-memory-limit-mib=budget/K`. Restarts cannot free TQueue memory, so restarts repeat (see D12).

**Fix:** the tool (D1). Size per-shard limits from measured RSS after the split.

### D3. Router X-Real-IP turns on the per-IP new-bot limit for private and loopback clients. Reproduced.

**Today:**
* For a reserved peer (127/8, 10/8, 172.16/12, 192.168/16, 100.64/10, and every IPv6 address: IPAddress.cpp:203-233), the server uses the X-Real-IP header (Query.cpp:71-78).
* Without the header, it applies no per-IP limit (ClientManager.cpp:107-130).

**With the router:** `set-header X-Real-IP %[src]` applies 20 new Clients per minute and 600 per hour per client IP. This holds in --local mode too.

**Test:** E/realip_test.py: 24 new tokens. All 24 were served without the header. With X-Real-IP 10.1.2.3, 20 were served, and requests 21-24 got 429 "retry after 3".

**Impact:** after every shard restart, upgrade or reshard, each polling bot creates its Client again. A backend that drives more than 600 bots from one IP is locked out for up to an hour (est.). Webhook restores are internal and exempt.

**Fix:**
* Always `del-header X-Real-IP`.
* Set it only for sources that the server does not treat as reserved today, e.g. `... unless { src 127.0.0.0/8 10.0.0.0/8 172.16.0.0/12 192.168.0.0/16 100.64.0.0/10 }` and never for IPv6. That reproduces today's behaviour.
* Bind the shards with `--http-ip-address=127.0.0.1` (or a private address behind a firewall), so clients cannot bypass the router and spoof the header.
* Alert on `tgbotapi_rejected_requests_total{reason="ip_flood_limit"}`.

### D4. A router timeout of 120 s is shorter than legitimate requests. Reproduced in a scaled-down form.

* send* requests are answered only on updateMessageSendSucceeded (Client.cpp:14052-14086), that is, after the upload to Telegram.
* --local allows uploads of up to 2000 MB. Those take minutes (est.).

**Test:** E/router_edge_test.py, router timeout 5 s and getUpdates timeout=8, standing in for a long send:
* direct: 200 after 8.0 s;
* HAProxy: HTML 504 after 5.0 s;
* nginx: JSON 502 "the server of this bot is unavailable" after 5.0 s.

The client cannot tell that the request ran, so it retries and the message is sent twice.

**Fix:** set `timeout server` / `proxy_read_timeout` to at least the longest upload (e.g. 1 h). The server already bounds long polls at 50 s. Return a JSON 504 whose text says the result is unknown.

### D5. HAProxy health checks: an HTML 503, and 3.8 s of extra outage per restart. Measured under the lock.

**Test:** E/haproxy_check_test.py, 22:35:03-22:35:24 UTC. The checks were the tested ones: `httpchk GET /`, `inter 2s fall 3 rise 2`, no errorfile.

| Check settings | Shard ready (direct OK) | First OK through HAProxy | Extra outage |
|---|---|---|---|
| tested: `inter 2s fall 3 rise 2` | 8.15 s | 11.96 s | 3.81 s |
| `fastinter 250ms downinter 250ms rise 1` | 8.13 s | 8.24 s | 0.10 s |

* The error the whole time was `503 text/html`, so clients cannot parse it as JSON.
* The design's line "only that shard's bots get JSON 502 ... first OK 8-15 ms" comes from the nginx kill -9 test, not from the recommended HAProxy config.

**Fix:**
* `default-server inter 2s fastinter 250ms downinter 250ms rise 1 fall 3`.
* An `http-errors` section with JSON bodies for 502, 503 and 504.
* Preferably answer 429 with retry_after, as the server itself does while closing: ClientManager.cpp:73-77, then PromiseDeleter → `set_retry_after_error(5)` (Query.h). Bot libraries back off on 429.
* Test the exact shipped config.

### D6. Routers with default buffers reject long GET URLs. Reproduced.

* The server accepts 256 KiB of request line plus headers (HttpReader.h:110).

**Test:** E/router_edge_test.py, status for direct / HAProxy / nginx:

| Query string | Direct | HAProxy | nginx |
|---|---|---|---|
| 9000 B | 200 | 200 | 414 |
| 17000-200000 B | 200 | 400 | 414 |

* A GET sendMessage with 4096 Cyrillic letters is about 24.6 KB URL-encoded (est.), so it fails through both routers.
* Also: `/bot<id>%3A<secret>/getMe` gets 200 directly and from nginx, but 404 from HAProxy (the raw path is parsed).

**Fix:** HAProxy `tune.bufsize 262144` (with maxrewrite); nginx `large_client_header_buffers 4 256k`. Add both to the router test.

### D7. HAProxy maxconn makes requests queue behind long polls. Reproduced.

* The tested config has `global maxconn 8000` and no sizing rule. Every polling bot holds one connection for up to 50 s.
* **Test:** E/maxconn_test.py with maxconn 4. A getMe waited 5.50 s behind 4 long polls; directly it took 0.001 s.
* **Fix:**
  * set maxconn ≥ 2 × (polling connections + peak in-flight requests);
  * raise `ulimit -n` (2 fds per proxied connection);
  * alert on current connections against the limit.

### D8. HAProxy cannot serve /file/.

* The tested HAProxy config routes `/file/bot...` to the shards.
* The server answers 404 for every path that does not start with /bot (HttpConnection.cpp:33-35).
* The shared --files-dir in Stage 1 only works with nginx's alias.
* **Fix:** add a static file backend (nginx) for /file/ in non-local mode. Map ':' to '~' when allow_colon_in_filenames is false. Otherwise state that only --local with filesystem access is supported.

### D9. The H3 port guard ("refuse if something already answers") is racy, and a failed bind is not fatal.

* systemd starts template instances in parallel, so two shards can both probe before either binds. SO_REUSEPORT then lets both bind (ServerSocketFd.cpp:336-337).
* Even without SO_REUSEPORT, a bind failure is not fatal:
  * TcpListener logs and retries every 5 s (TcpListener.cpp:22-28);
  * HttpServer re-creates it (HttpServer.h:61-65, 77-81);
  * so a second process runs with no listener and takes the port over later.
* The listener is created only after ClientManager::start_up has loaded the TQueue. Measured: the port opened at 0.43 s, after a 0.42 s load (D2 run).
* **Fix:**
  * hold an flock on /run/tba/port-<port>.lock for the process lifetime;
  * or add a td patch that drops SO_REUSEPORT (SO_REUSEADDR at ServerSocketFd.cpp:346 keeps fast restarts);
  * and make the first listener failure at start fatal.

### D10. F (per-bot moves) can erase webhooks.

* A `-<id>` entry makes the modulo shard DROP the bot's webhook at its next start (ClientManager.cpp:748-752).
* H1 guards only r/K.
* The tool cannot add a bot to an existing shard. It refuses an existing output binlog ("Output file ... already exists").
* **Fix:**
  * with F, use H2 (skip foreign webhooks instead of erasing them), or store the full filter spec, lists included, in H1's file;
  * extend the tool to append to a stopped shard;
  * fix the order: stop the source, copy the state, start the target, switch the map, start the source.

### D11. G's balancer oscillates.

* "Restart the heaviest bot of the hottest group into the coolest group" moves a dominant bot back and forth.
* Example: groups 1.0 (bot 0.8) and 0.2. Moving the bot makes 0.2 and 1.0, which triggers a move back.
* Each move is a graceful restart of the busiest bot.
* **Fix:**
  * move a bot only if its load is ≤ (hot − cool)/2;
  * require the imbalance to persist over a window;
  * use a per-bot move cooldown ≥ tdlib_restart_min_uptime (3600 s);
  * give a bot above the mean its own group or process (F/E);
  * export a move counter.

### D12. The memory limit `budget/K` plus `MemoryMax` makes restart churn or OOM kills likely.

* The limit compares process RSS and restarts the heaviest bot (ClientManager.cpp:367-376).
* Non-restartable memory (the TQueue: 105 MiB per 200k small events, D2) and skew between shards keep RSS above budget/K. The result is an hourly round-robin of useless restarts.
* For one hour after each shard start, no bot can be restarted for memory (min uptime 3600 s, RESTARTS.md:72). So `MemoryMax=budget/K + headroom` OOM-kills the whole shard instead.
* **Fix:**
  * derive per-shard limits from the measured floor plus the shard's TQueue;
  * rely on `--tdlib-restart-bot-memory-limit-mib`, which does not depend on K;
  * set MemoryMax well above the restart limit.

### D13. The Stage 1 layout changes --files-dir and possibly the token dir names.

* allow_colon_in_filenames is probed on BOTH --dir and --files-dir (telegram-bot-api.cpp:510-550), and it names every `<token>` dir (Client.cpp:8937-8945).
* A shared files volume that rejects ':' (for example CIFS) switches the expected names to '~'. The moved `<id>:<secret>` dirs are then not found, and TDLib starts with an empty database.
* Files downloaded earlier stay inside the moved token dirs, outside the new files_directory: they are orphaned. use_file_database is false (Client.cpp:9792).
* **Fix:**
  * keep --files-dir unchanged during the split, or migrate the files;
  * check that the probe result is unchanged before moving the dirs.

### D14. The router is a new single point of failure for all N bots.

* The isolation tables count B as N/K. But a HAProxy crash, its host failing, or a bad reload hits every bot.
* **Fix:**
  * two router instances (VRRP or DNS);
  * `haproxy -c` before each reload;
  * systemd Restart= for HAProxy;
  * client-side routing for critical bots.

### D15. The upgrade and reshard downtime claim ("8-15 ms", "seconds") is offline-only.

* A real restart consists of:
  * a graceful stop, during which every request of the shard gets 429 while the Clients close (up to TimeoutStopSec=60);
  * a TQueue load while the port is closed: 0.42 s per 500k small events, measured (D2);
  * a TDLib start per bot on its first request;
  * the HAProxy rise delay (D5).
* **Fix:**
  * measure on a production-sized copy of the dir;
  * during cutovers, have the router answer 429 with retry_after for the affected bots;
  * in rollout step 7, define the order of router switch and shard start.

### Nits

* **D16. Q leaves docs and dashboards stale.** These still say Query buffers are freed on scheduler 2: README.md:105 and :157; docs/architecture/03-query.md:73-75, 310, 346, 399, 470; 01-process-http.md:272. The CPU of these frees moves from scheduler 2 to scheduler 4 in tgbotapi_thread_cpu_seconds_total. answer_ is moved out at HttpConnection.cpp:65, so the 64 KiB rule really applies only to request buffers.
* **D17. With L, the first 600 s have a longer idle wait.** The idle main loop can block up to 1 s (cron). A setverbosity request from the stat port (next_verbosity_level_, ClientManager.cpp:586) then takes effect up to 1 s later instead of about 1 ms. Signals usually interrupt epoll on the main thread (Epoll.cpp:86). Harmless.
* **D18. `--memory-verbosity=2` costs crash-dump detail.** Crash dumps lose INFO lines: TDLib requests, Query lines (Query.cpp:61) and answers (Query.cpp:100). It also saves scheduler-4 formatting, which the design did not count.
* **D19. The disk tier (§4.4) can crash-loop.** LOG(FATAL) on EIO restarts the bot into the same device. Persist a "tier disabled" marker after a fatal read error.
* **D20. The router-core capacity rule ignores TLS.** TLS termination was not tested; handshakes on short connections dominate.
* **D21. S7 (jemalloc): memory-limit restarts may overshoot (est.).** Without malloc_trim, RSS falls by decay (10 s by default), while the memory check runs every 5 s with a 10 s cooldown. Run the memory scenarios under jemalloc.
* **D22. Under C, group 0 also hosts the webhook DNS front** (telegram-bot-api.cpp:638-641). Group 0 stalls then delay DNS for all webhooks: the first resolve, and the re-resolve every 30 min (WebhookActor.h:82). Move the front to a non-TDLib scheduler.
* **H1 is easy to disable.** An `--accept-filter-change` flag left in the env file disables the guard for good. Make it `--accept-filter-change=<old r/K>`.
* **The router and the server answer some requests differently.** The router answers 404 for tokens the server answers with 401 (ClientManager.cpp:80-84, 91-94).
* **A §5 query breaks under B.** Under B, `scalar(sum(requests))` divides one shard's CPU by fleet-wide requests. Use `sum by (shard)` with `on(shard)`.

## 2. Verified as correct

* **Q is thread-safe.**
  * Every ~Query runs on scheduler 4: HttpConnection::on_query_finished (HttpConnection.cpp:62-66). The creation sites are HttpConnection.cpp:50, ClientManager.cpp:822 and WebhookActor.cpp:680, all on scheduler 4.
  * BufferRaw refcounts are atomic and frees do not depend on the thread (buffer.cpp:86-94).
  * HeapSampler charges a free to the owner that made the allocation (HeapSampler.cpp:701-736, 832), so per-bot memory does not change.
  * Uploads still go to scheduler 2: multipart file parts always use temp files, and ~HttpFile unlinks them (HttpReader.cpp:184-199, 476-491; HttpFile.cpp:15-19).
  * The design's func_tempfile and restart_test logs show PASS.
* **W and L keep the watchdog semantics.**
  * The watchdog fires after 250 ms without a kick (Watchdog.cpp:14-26).
  * W still kicks about every 25 ms, because run_main's timeout is ≤ 25 ms after 600 s.
  * L keeps the watchdog disabled for 600 s, as stock does.
  * The ready-actor sleep of 1 ms comes from run_poll's minimum of 1 ms (Scheduler.cpp:512-514) when run_main is given a timeout in the past.
* **Sharding mechanics.**
  * The filter is checked before the Client lookup and answers 421 (ClientManager.cpp:86-89).
  * Webhooks of foreign bots are erased at start (ClientManager.cpp:748-752).
  * Listeners set SO_REUSEPORT and SO_REUSEADDR (ServerSocketFd.cpp:336-337, 346).
  * TQueue limits: 100k events and 128 MiB per queue (TQueue.cpp:86-88).
  * While closing, the server answers 429 retry_after=5.
* **Read errors are fatal.** CHECK in FileNodePtr::get (FileManager.cpp:559-563), and -fno-exceptions (TdSetUpCompiler.cmake:53).
* **TDLib layout.** Helper schedulers are derived in Global.cpp:30-34. TDLib's own MultiImplPool is at td/telegram/Client.cpp:429-445.
* **G is feasible.** A graceful restart creates a new Client actor (ClientManager.cpp:481), so G can choose a group at that point.
* **Memory-limit semantics** are as described: process RSS, the heaviest bot, a 3600 s minimum uptime and a 10 s cooldown (ClientManager.cpp:288-405; RESTARTS.md:64-75).
* **Metric names** used in §3 and §5 exist in METRICS.md.

## 3. Commands (in E)

**Not under the lock** (functional checks, not measurements):

| Command | Output |
|---|---|
| `python3 rollback_test.py` | rollback_test.out |
| `python3 realip_test.py` | realip_test.out |
| `python3 router_edge_test.py` | router_edge_test.out |
| `python3 maxconn_test.py` | maxconn_test.out |

**Under the lock:**

| Command | Time (UTC) | Output |
|---|---|---|
| `flock -w 7200 ../bench.lock timeout 300 python3 haproxy_check_test.py` | 22:35:03-22:35:24 | haproxy_check_test.out |
| `flock -w 7200 ../bench.lock timeout 600 python3 tqueue_load_test.py` | 22:39:16-22:39:32 | tqueue_load_test.out |

Binaries and tools used: build-pr3 telegram-bot-api and restart-test-fake-auth/-updates, arch/multiprocess/reshard/reshard-binlogs, HAProxy 2.8.30 and nginx 1.24. Production numbers marked (est.) are estimates.
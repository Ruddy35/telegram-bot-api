The user asked: does one Telegram Bot API process really use only one core for many bots, and how would one process per bot (or a multi-threaded rework) change things? This part (label `baseline`) measures how far ONE process scales today and which thread saturates first.

# Baseline: how far ONE server process scales, and which thread saturates first

Label: baseline. Evidence: $SCRATCH/arch/baseline/

Nothing was changed in /home/user/telegram-bot-api. The binary is build-pr3/telegram-bot-api, a Release build of the current master.

## 1. Setup

### Many offline bots
- TDLib makes up the user objects of 5 service bots without network access: 1087968824, 136817688, 1271266957, 489000 and 5434988373 (UserManager.cpp:3031-3049 and 5020-5100).
- Any other id hangs in getMe, because the user must come from Telegram.
- ClientManager keys Clients by the full token (ClientManager.cpp:100-176), and each token gets its own `td.binlog` directory (Client.cpp:8937-8946).
  - So N tokens with different secrets give N independent Client + TDLib instances.
  - Secrets must be valid base64url of at least 24 characters (Client.cpp:8920-8925). I use 36 characters.
  - See bots.py, `make_bots(n)`.
- Tokens that share a bot id also share one TQueue, because the tqueue id is the bot user id.
- 127.0.0.1 is a reserved address, so the per-IP limit on creating Clients does not apply (Query.cpp:71-78).
- Updates: `restart-test-fake-updates` adds 1000 pending updates per bot id. getUpdates uses `?offset=<10 digits>` with a random offset at most the queue head:
  - it never deletes anything;
  - it avoids the "same offset within 0.5 s => limit=1" rule (Client.cpp:17345-17350).

### Load generator
- lg.c is an open-loop C/epoll generator with keep-alive HTTP/1.1 and one request in flight per connection.
- Latency is measured from the scheduled send time. A FIFO backlog holds requests while all connections are busy, so there is no coordinated omission.
- It reports its own CPU use. lg used at most 72% of its core, so it was never the bottleneck.

### Drivers
- bench.py starts a fresh server for each run.
- bench2.py has `start`, `run` and `stop`. It measures only after 600 s of uptime (see 3.1).
- Each step reads:
  - `tgbotapi_thread_cpu_seconds_total{scheduler}` and `tgbotapi_scheduler_lag_seconds` from /metrics;
  - per-thread /proc/<pid>/task/*/stat;
  - optionally thread states and context switches.
- Thread-to-scheduler map: OS thread pid+k+1 is scheduler k for k >= 1, and the main thread is scheduler 0. I checked this by matching per-thread /proc CPU with the metric. In the profiled server the preloaded thread shifts this by +1.

### Pinning and runs
- Server: `taskset -c 0-2` (all threads). Load generator: `taskset -c 3`. 4 vCPU VM.
- 8 bots, 128 connections, 20 s steps with 5 s warm-up. Fork defaults: CPU sampling 100 Hz, memory sampling 64 KiB, `--local`.

### Mixes, chosen per bot
- (a) **getme**: getMe only. Answered by Client on scheduler 4.
- (b) **tdlib**: 50% getChatMember(chat=self, user=self) and 50% getFile with an invalid id. Each is one TDLib round trip, answered locally (Requests.cpp:6284-6290, 2962-2971).
- (c) **updates**: getUpdates limit=100. The response is about 15.7 KB with 100 updates.
- (d) **real**: getChatMember 25, getFile 15, getMe 10, getWebhookInfo 10, getChatMemberCount 10, getUpdates limit=10 20, getWebhookInfo with a 4 KB JSON body 10. That is 40% TDLib-bound.
- getChat, getMyCommands, getUserProfilePhotos and getBusinessConnection hang offline, because they need the network.

### Lock
Every number below was measured under `flock -w 7200 .../arch/bench.lock`:
- calib.jsonl, diag.jsonl, results.jsonl, prof.jsonl, and the scrape cost in runP2.log.
- Only the 300 req/s smoke test (bench.py with --out /dev/null) ran outside the lock. It gives no reported number.

## 2. Results

Results are for 8 bots after 600 s of uptime (results.jsonl, label A). "Sustainable" is the highest step with throughput equal to the offered rate and p99 below about 20 ms. "Peak" is the throughput under overload.

| Mix | Sustainable | Peak | First thread at ~100% | p50 / p99 at sustainable |
|---|---|---|---|---|
| getme | 30k req/s | 43.6k req/s | sched 4: 92-97% (/proc) | 0.15 / 14.5 ms |
| tdlib | 20k req/s | ~31k req/s | sched 4: 96%; sched 0 only 26-34% | 0.15 / 6.0 ms |
| updates (100/resp) | 20k req/s = 2.0M updates/s | 24.3k req/s = 2.4M updates/s | sched 4: 94% | 0.15 / 17 ms |
| real | 15k req/s (25k at p99 39 ms) | ~34.8k req/s | sched 4: 94-97%; sched 0 ~20% | 0.11 / 5.0 ms |

### Marginal CPU µs per request
This is CPU above the idle step, divided by completed requests.

| Mix @ rate | s0 (TDLib) | s2 (GC) | s4 (Client/HTTP/JSON) | s5 (watchdog) | Total |
|---|---|---|---|---|---|
| getme @40k | 0 | 4.3 | 23.0 | 0 | 28.3 |
| tdlib @25k | 12.5 | 5.1 | 33.9 | 2.4 | 56.2 |
| tdlib @30k | 8.5 | 5.0 | 31.1 | 1.3 | 47.2 |
| updates @22k | 0 | 5.1 | 39.8 | 0 | 46.0 |
| real @30k | 6.4 | 4.8 | 30.5 | 1.5 | 44.5 |

- At low rates the per-request cost is higher because of wake-ups. For example tdlib @5k costs s0 31.9 and s4 57.2 µs.
- Schedulers 1, 3, 9 and the others stay at 0 offline.
- The most CPU one process used was 1.42 cores (tdlib, 142%).

### Number of bots
1, 8 and 64 bots give the same picture (label C):
- getme @40k: s4 22.3-23.0 µs.
- tdlib @30k: s0 8.5-9.7 µs, s4 29.7-31.1 µs.
- Saturation stays at sched 4 in all three.
- Idle CPU after 600 s: 0.8% of a core with 1 bot, 1.0-1.1% with 64 bots.

### Fork accounting
Turning CPU and memory sampling off (s8n) changes total CPU per request by 0-3%:
- getme @40k: 27.8 vs 28.5 µs.
- tdlib @30k: 47.2 vs 47.6 µs.
- Saturation point and thread are the same.

### /metrics scrape
- One scrape runs on scheduler 4.
- Page size is about 55-60 KB. It costs about 1-1.5 ms of scheduler 4 and takes 1.2-1.5 ms per scrape. This was measured with the /proc tick, so it is coarse.

## 3. Findings

### 3.1 First 600 s after a start (upstream code)
- The main loop calls `run_main(min(next_cron_time, next_watchdog_kick_time) - now)` with `next_watchdog_kick_time = start_time` (telegram-bot-api.cpp:680, 687, 743-747). This timeout is in the past for the first 600 s.
- So scheduler 0 runs one `run_events` pass and then `run_poll`, which waits at least 1 ms. It does this even while actors are ready, for example the ServiceActor that yielded after draining its queue (Scheduler.cpp:512-515, 576-598, 81-100).
- Effects in calib.jsonl and diag.jsonl:
  - The main thread wakes about 1000 times per second, whatever the load.
  - TDLib-bound p50 is 1.2-1.6 ms at 15-20k req/s. After 600 s it is 0.15 ms.
  - Idle latency is 1.7 ms. After 600 s it is 0.45 ms.
  - Throughput depends on concurrency: at offered 30k, 32 connections give 19.7k, 128 give 26k, 512 give 29.7k.
- Every restart of the process gets this for 10 minutes.

### 3.2 One watchdog kick per main-loop iteration (upstream)
- After 600 s, telegram-bot-api.cpp:743-747 sends `Watchdog::kick` to scheduler 5 on every main-loop iteration, not only when one is due.
- Scheduler 5 then wakes as often as the main thread: 4.9-12.5k context switches per second, 3-7% of a core.
- In the scheduler 0 profile at 25k tdlib req/s, this kick is 22% of scheduler 0's busy time.

### 3.3 Where scheduler 4's time goes
Profile: busy samples of scheduler 4, 12 s at 1 kHz, profiled server after 600 s (prof-*.txt).

| Mix @ rate | sendmsg (response write) | eventfd write (waking other schedulers) | read (request) | Everything else |
|---|---|---|---|---|
| getme @35k | 35% | 28% | 19% | ~17% |
| tdlib @25k | 36% | 34% (sched 2 and sched 0) | 13% | — |
| updates @20k | 33% | 20% | 12% | JSON and TQueue ~20-26% inclusive |

- For getme, all 28% of eventfd writes come from `~Query` calling `destroy_on_scheduler(2)`.
  - That creates a RunOnSchedulerWorker actor on scheduler 2 for every request (Query.h:139, Scheduler.cpp:372-387, 393-405).
  - It writes the eventfd whenever scheduler 2 sleeps (MpscPollableQueue.h:58-66).
- getme "everything else" is HTTP parsing, Query, ClientManager, Client, JSON, metrics and allocation.
- Metrics and the fork's accounting are at most 1.5%.
- So the per-thread limit is mostly kernel work: one read, one sendmsg and one cross-thread wake-up per request. Bot API logic is a small part.

### 3.4 Scheduler 0 under the tdlib mix
Scheduler 0 is busy only about 18-30% of the time. Of its busy time:
- eventfd write: 37%, of which 22% is the watchdog kick and the rest is waking scheduler 4;
- eventfd read: 28%;
- Td::request and send_result: about 30%;
- formatting log lines with `to_string`: about 10%.

The log formatting happens because `--memory-verbosity` defaults to 3 (telegram-bot-api.cpp:184). `VLOG(td_requests)` therefore formats every request, result and update into the in-memory log (Td.cpp:125, 289, 1393, 1408).

## 4. Structural explanation (per request)

### Scheduler 4: one thread, all of this
- Accepts sockets and runs every HttpInboundConnection (telegram-bot-api.cpp:648-655, HttpServer.h:69-73).
- Reads and parses HTTP and the JSON body.
- `HttpConnection::handle` builds a Query and calls `send_closure(ClientManager::send)` (HttpConnection.cpp:22-60).
- ClientManager checks the token (ClientManager.cpp:73-176).
- Client: `do_send`, `on_cmd` and the method handler (Client.cpp:8999-9036, 14140).
- Encodes the JSON answer (Query.h:274-277).
- Writes stats and BotMetrics.
- `send_response` writes headers and body with one writev (HttpConnection.cpp:69-95).
- For TDLib-bound requests, also:
  - `do_send_request` with `handlers_.create` and `send_closure` to the ClientActor on scheduler 0 (Client.cpp:9729-9733);
  - later `Client::on_result` (Client.cpp:10313-10330).
- Updates (getUpdates), webhooks (WebhookActor and its TLS connections, WebhookActor.cpp:219-234), the stats port and every shared structure live here too. ClientManager and both HTTP servers are created on scheduler 4 (telegram-bot-api.cpp:643-671).

### Scheduler 0: one thread for all TDLib instances
- All TDLib instances live here (Client.cpp:8979-8980).
- `ClientActor::request` calls `send_closure_later(Td::request)` (ClientActor.cpp:24-26).
- `Td::request` calls `Requests::on_request` (Td.cpp:279-297).
- `Td::send_result` (Td.cpp:1399-1412) calls `TdCallback::on_result`, which does `send_closure_later` back to scheduler 4 (Client.cpp:8952-8955).
- In production, scheduler 0 also parses every MTProto result and processes every update.

### Scheduler 2
Frees each Query's buffers, about 4.3-5.1 µs per request. This adds one wake-up per request for scheduler 4.

### Scheduler 5
Watchdog wake-ups, 1.3-2.4 µs per TDLib-bound request.

### Production-only threads, idle offline
- Scheduler 1: main MTProto sessions of every instance.
- Scheduler 3: file transfers and td.binlog.
- Scheduler 9: tqueue and webhook binlogs.
- Schedulers 6 and 7: slow HTTP connections.

### Ceiling of one process (est.)
- Only two serial threads carry the work. Scheduler 4 caps all HTTP and Bot API work at one core. Scheduler 0 caps all TDLib work at one core.
- Throughput offline on this 2.3 GHz VM core: about 1 / (23-40 µs on scheduler 4), i.e. 25-44k req/s.
- 63-82% of scheduler 4's busy time is syscalls and wake-ups, which cost more in a VM. So a fast bare-metal core might reach about 1.5-2x, i.e. 40-80k simple req/s (est.).
- Real requests cost more on both threads: sendMessage parsing and Message JSON on 4; message creation, TL parsing and to_string logging on 0.
- Most cores one process can use: about 1 (sched 4) + 1 (sched 0) + 0.2 (sched 2) + small helpers + scheduler 1/3/9 work in production. That is about 2.3-3 cores (est.), and only if 0 and 4 saturate at the same time.
- The most measured offline was 1.42 cores. On a 32-core machine one process uses under 10%. Scaling needs more processes (`--filter`) or more scheduler threads.

## 5. What offline cannot reproduce, and how to measure it in production

### Not reproduced offline
- MTProto encryption and I/O on scheduler 1, and TL parsing and update handling on scheduler 0.
- Incoming updates and their JSON and TQueue work on scheduler 4, plus binlog writes on scheduler 9.
- Webhook TLS on scheduler 4.
- Network waits, which make many more requests in flight.
- Files on scheduler 3 and scheduler 6.
- Thousands of connections.
- The non-local flood checks.

### Production metrics
- Utilization of the two serial threads: `rate(tgbotapi_thread_cpu_seconds_total{scheduler="0"}[1m])` and the same for `{scheduler="4"}`. A value near 0.9-1.0 means saturated.
- Queueing: `histogram_quantile(0.99, rate(tgbotapi_scheduler_lag_seconds_bucket{scheduler="4"}[5m]))` and `tgbotapi_scheduler_max_lag_seconds`.
- Cost per request on scheduler 4: `rate(tgbotapi_thread_cpu_seconds_total{scheduler="4"}[5m]) / sum(rate(tgbotapi_bot_requests_total[5m]))`. Compare it with `sum(rate(tgbotapi_bot_updates_total[5m]))`.
- Cost on scheduler 0: divide its CPU rate by the rate of `tgbotapi_bot_tdlib_updates_total` plus TDLib-bound requests.
- Heaviest bots: `topk(10, rate(tgbotapi_bot_cpu_seconds_total{part="tdlib"}[5m]))` and the same with `part="client"`.
- Note: at saturation the per-thread metric reads 2-4 points lower than /proc (92-94% vs 96-97%).

## 6. Commands
All directories are relative to the evidence directory. Every command ran under `flock -w 7200 $SCRATCH/arch/bench.lock`.

- Servers:
  - `python3 bench2.py start s8 8`
  - `start s8n 8 --args "--cpu-sampling-rate-hz=0 --memory-sampling-interval-kib=0"`
  - `start s1 1`
  - `start s64 64`
  - `start p8 8 --binary $PWD/tba-prof-trigger.sh`
- Sweeps:
  - `./runA.sh`: `bench2.py run s8 getme 1,10000,...,50000` and `run s8 tdlib 1,5000,...,40000 --sample`
  - `./runB.sh`: updates and real
  - `./runC.sh`: updates 18-26k, s1, s64, s8n
  - `./runP2.sh`: profiles and `scrape_cost.py`
- First 600 s:
  - `python3 bench.py getme 8 1,5000,...,60000 --duration 10 --warmup 3 --out calib.jsonl`
  - the same for tdlib
  - `./diag1.sh` (32, 128 and 512 connections; main-thread affinity)
- Summaries:
  - `python3 summary.py results.jsonl` → summary-results.txt
  - `python3 profsum.py prof-X.out build-pr3/telegram-bot-api` → prof-X.txt

All servers were stopped and all work directories deleted. The evidence directory is 16 MB.
## 2. ClientManager: bots, routing, lifecycle and persistence

### Purpose and scope

`ClientManager` is the single "control plane" actor of the server. It runs on the client scheduler (scheduler 4) and:

* routes every API request (`/bot<token>[/test]/<method>`) to the per-bot `Client` actor, creating the `Client` on the
  first request for a token (lazy start) and validating the token on the way;
* applies flood control to the creation of new bots (per IP and global);
* owns the per-bot bookkeeping record `ClientInfo` (statistics actor, metrics, restart state), which outlives
  individual `Client` instances;
* creates and owns the lifecycle of the two shared persistent stores: the update queue `TQueue` (`tqueue.binlog`) and
  the webhook settings key-value store (`webhooks_db.binlog`); restores webhooks at start; runs TQueue GC;
* drives server shutdown (`close()` -> close every `Client` -> close binlogs -> resolve the promise of `main`);
* serves the statistics page (`get_stats`) and, in the fork, the Prometheus page (`get_metrics`);
* in the fork: orchestrates graceful restarts of TDLib instances, keeps cumulative per-bot metrics across restarts,
  counts requests rejected before reaching a bot, and starts CPU sampling.

Out of scope here (other sections): `Client` internals (method handlers, update handling, restart phases inside the
`Client`), `WebhookActor`, the HTTP layer, `BotMetrics`/`HeapSampler`/`CpuSampler` internals, `TQueue` internals.

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| `telegram-bot-api/ClientManager.h` | `ClientManager`, `ClientManager::TokenRange`, `ClientManager::ClientInfo` (+ nested `RestartState`), `RejectReason`, `ThreadStats`, `TopClients`, constants `WATCHDOG_TIMEOUT`, `MAX_RESTART_QUERIES`, `PERIODIC_TASK_PERIOD`, `RESTART_MEMORY_CHECK_PERIOD`, `RESTART_RETRY_DELAY`, `MAX_RESTART_DURATION`, `MALLOC_TRIM_DELAY`, `TDLIB_STATISTICS_PERIOD` | Declaration of the actor and all its state |
| `telegram-bot-api/ClientManager.cpp` | `close` (~L53), `send` (~L73), `create_client_actor` (~L183), `get_bot_label`, `schedule_periodic_tasks`/`run_periodic_tasks` (~L201/210), restart functions `request_restart`, `check_restarts` (~L288), `start_restart`, `on_restart_paused`, `on_restart_closing`, `cancel_restart`, `finish_restart` (~L464), `send_restart_queries`, `fail_restart_queries`, `get_top_clients`, `get_stats` (~L553), `get_tqueue_id`, `start_up` (~L699), `get_webhook_restore_query` (~L769), `dump_statistics` (~L828), `raw_event` (~L914), `timeout_expired` (~L931), `hangup_shared` (~L960), `close_db`, `finish_close` (all at cbd8511) | Routing, lifecycle, persistence, restarts, stats page |
| `telegram-bot-api/ClientManagerMetrics.cpp` (fork) | `on_query_abandoned`, `start_cpu_sampling`, `on_cpu_samples`, `declare_metrics`, `add_server_metrics`, `add_bot_metrics`, `get_metrics`, `REJECT_REASON_NAMES` | Prometheus page and CPU-sampling glue |
| `telegram-bot-api/Stats.h` / `Stats.cpp` | `StatItem`, `CpuStat`, `ServerCpuStat` (process CPU %, singleton, mutex), `ServerBotInfo` (snapshot of a `Client` for the page), `ServerBotStat` (+ events `Update`, `Request`, `Response`), `BotStatActor` | Windowed rate statistics (inf/5sec/1min/1hour) and active-request counters per bot and for the whole server |
| `telegram-bot-api/ClientParameters.h` | `SharedData` (scheduler ids, `tqueue_`, `webhook_db_`, `query_list_`, counters), `ClientParameters` (options incl. fork restart/sampling options) | Shared state and configuration passed to `ClientManager` and every `Client` |
| `telegram-bot-api/telegram-bot-api.cpp` | `main`: `--filter` -> `TokenRange`, creation of `ClientManager` on scheduler 4, main loop (quit, `dump_statistics`, `ServerCpuStat::update`) | Process wiring |
| `telegram-bot-api/Query.h` | `Query`, `PromiseDeleter`, `PromisedQueryPtr`, `fail_query`, `set_retry_after_error` | The unit routed by `ClientManager` |
| `telegram-bot-api/Watchdog.{h,cpp}` | `Watchdog::kick` | Detects a stalled `ClientManager` thread |
| `td/tddb/td/db/TQueue.{h,cpp}`, `td/tddb/td/db/BinlogKeyValue.h`, `td/tddb/td/db/binlog/ConcurrentBinlog.h` | `TQueue`, `TQueueBinlog`, `BinlogKeyValue<ConcurrentBinlog>` | Storage engines created in `ClientManager::start_up` |
| `td/tdutils/td/utils/Container.h`, `FloodControlFast.h`, `TimedStat.h` | `td::Container`, `td::FloodControlFast`, `td::TimedStat` | Id allocation for `ClientInfo`, token buckets, windowed stats |

### How it works (step-by-step data/control flow)

#### Startup (`ClientManager::start_up`, ~L699)

0. **Thread warm-up** (fork, `warm_up_threads`): `run_on_scheduler` on each of the 12 schedulers calls
   `td::StackAllocator::alloc(1)`, so the 1 MiB thread-local buffer of every non-main thread is allocated in the
   unregistered context of `ClientManager` instead of in the context of the first bot, which uses the thread
   (`METRICS.md`, "Memory accounting").
1. **TQueue.** Opens `<dir>/tqueue.binlog` with a plain blocking `td::Binlog` and replays every event into a fresh
   `td::TQueue::create()` via `TQueueBinlog<Binlog>::replay` synchronously on the client thread (nothing else on
   scheduler 4, including HTTP request handling, runs until the replay is done). Events that fail to replay are erased
   from the binlog: wrong magic (not 2314/2315), TL parse error, invalid `event_id`, or `TQueueImpl::do_push` refusing
   them (`queue_id == 0`, data > 512 KiB, queue already has 100000 events or 128 MiB of data, `expires_at <= 0`, event id
   below the queue tail). Already expired events (`0 < expires_at < now`) are loaded and removed later by GC.
   `binlog->init(...).ensure()` aborts the process on failure, e.g. a second server on the same `--dir`: `Binlog::init`
   takes a write lock (`FileFd::lock(Write, path, 100)`); probe (cbd8511): the second instance died with `Can't lock
   file ".../tqueue.binlog", because it is already in use; check for another program instance running` at
   `ClientManager.cpp:717`, exit code 1. The binlog is then wrapped into `ConcurrentBinlog` on the binlog scheduler (9),
   set as the TQueue storage callback, and the TQueue is published as `SharedData::tqueue_`. Logs
   `Loaded N TQueue events in T seconds`. First GC is scheduled at now+600 s.
2. **webhooks_db.** `BinlogKeyValue<ConcurrentBinlog>::init("<dir>/webhooks_db.binlog", DbKey::empty(), 9)` (also
   replayed synchronously on the client thread; a record that fails to parse aborts via `LOG_CHECK` inside
   `BinlogKeyValue::init`, a record with an empty key is skipped with `LOG(ERROR)`); an init failure is `LOG(FATAL)`.
   Published as `SharedData::webhook_db_`.
3. **Webhook restore.** For every `(key, value)` in `webhook_db.get_all()` (hash-map order): if
   `td::to_integer<uint64>(key)` (the leading digits = bot id) is not in `token_range_` ->
   `LOG(WARNING) << "DROP WEBHOOK: " << key << " ---> " << value` and the entry is **erased permanently**. Otherwise a
   synthetic internal `setWebhook` query is built by `get_webhook_restore_query(key, value)` (which logs
   `WEBHOOK: <token> ---> <value>` at WARNING, i.e. the full token, URL and `#secret` at verbosity >= 2; the same line
   is logged on every restore, also in the new-bot path and in `finish_restart`) and posted to itself with
   `send_closure_later(actor_id(this), &ClientManager::send, ...)`. These queries go through the normal `send` checks,
   but have no peer IP / `X-Real-IP` (per-IP flood control skipped) and the global limiter is still disabled at start.
   Consequence: every bot with a webhook gets a `Client` eagerly at startup; long-polling bots start lazily on their
   first request.
4. **Watchdog.** `Watchdog` "ManagerWatchdog" on scheduler 5 with the id of the current (client) thread;
   `set_timeout_in(600.0)` - so `timeout_expired` (and thus watchdog kicks, TQueue GC, enabling global flood control)
   starts only 600 s after start.
5. **Fork:** `schedule_periodic_tasks()` (1 s ticks from the start) and `start_cpu_sampling()`.

#### Request routing (`ClientManager::send`, ~L73)

`HttpConnection::handle` builds a `Query` (token from the URL path, `is_test_dc` from the `/test` path segment, method
lower-cased by the `Query` constructor) and calls `send_closure(client_manager_, &ClientManager::send, PromisedQueryPtr)`.
`send` then applies, in order:

| # | Check | Result | Fork counter (`RejectReason`) |
|---|---|---|---|
| 1 | `close_flag_` | query destroyed unanswered -> `PromiseDeleter` answers `429 retry after 5` (fail reason `Dropped`) | `Closing` |
| 2 | token starts with `0`, longer than 80, contains `/`, or has no `:` | `401 Unauthorized: invalid token specified` | `InvalidToken` |
| 3 | part before `:` not an int64, or `user_id % mod != rem` (`--filter`) | `421 Misdirected Request: forbidden token specified` | `MisdirectedToken` |
| 4 | `user_id <= 0` or `>= 2^54` | `401 Unauthorized: invalid token specified` | `InvalidToken` |
| 5 | key = token (+ `"/test"` for test DC); if not in `token_to_id_` -> new-bot path (below) | | |
| 6 | bot is restarting (see restart glue) | queued in `ClientInfo::restart_queries_` or `429 retry after 1` (`RestartQueueFull`) | |
| 7 | otherwise | `send_closure(client_info->client_, &Client::send, query)` | |

Probe (cbd8511, `--filter=1/2`): `124:AAAA` -> 421; `0123:AAA`, `123` (no colon), `18014398509481985:AAA` (2^54+1) ->
401 `invalid token specified`; `close` for unknown `125:AAA` -> 400; `/metrics` then showed
`tgbotapi_rejected_requests_total{reason="invalid_token"} 3`, `misdirected_token 1`, `closed_bot 1`.

`ClientManager` checks only the syntax above. The secret part is validated later by `Client::start_up`: it must be
valid base64url and at least 24 characters, otherwise `Wrong bot token` -> the `Client` goes straight to
`logging_out_` / `finish_closing` (probe: `127:AAA/getMe` -> `401 Unauthorized`, stats page `username <failed to
authorize>`), but it still costs a `ClientInfo` and a new-bot flood event.

New-bot path (token key unknown):

1. Method `close` -> `400 Bad Request: the bot has already been closed` (`ClosedBot`); no `Client` is created.
2. Per-IP flood control: IP = `Query::get_peer_ip_address()` (the TCP peer if it is valid and not
   `IPAddress::is_reserved()`, otherwise the `X-Real-IP` header; empty -> check skipped), normalized via
   `IPAddress::init_host_port(ip, 0)` and `clear_ipv6_interface()` (kept verbatim if that fails). **`is_reserved()`
   returns `true` for every IPv6 address** (`td/tdutils/td/utils/port/IPAddress.cpp`, "TODO proper check"), so for
   IPv6 peers - even public ones - the client-supplied `X-Real-IP` is used, and without it no per-IP limit applies. A
   `FloodControlFast` per IP with limits 20/min and 600/h. If blocked -> `429 retry after N` (`IpFloodLimit`).
3. Global flood control (only after it was enabled by the first `timeout_expired`, and never in `--local`):
   1000/min and 10000/h -> `429` (`GlobalFloodLimit`).
4. `tqueue_id = user_id + (is_test_dc << 54)` (`get_tqueue_id`); the `active_client_count_` duplicate check is
   commented out (upstream).
5. `clients_.create(ClientInfo(BotStatActor(parent = server stat_), token_key, tqueue_id, raw_token, is_test_dc,
   first_start_time = now))` -> `create_client_actor(id)`; `client_info` is fetched only after `create` (the
   `td::Container` slot vector may reallocate and move every `ClientInfo`).
6. Unless the first method is `setwebhook`/`deletewebhook`, the stored webhook (key `"<token>"` or `"<token>:T"`) is
   restored by sending a restore query to the new `Client` *before* the triggering query.
7. `token_to_id_[token_key] = id`.

Flood events are consumed before the `Client` validates the token, so invalid-but-well-formed tokens also spend the
budget. Requests for existing bots never touch flood control.

#### Client creation (`create_client_actor`, ~L183)

Sets `ClientInfo::start_time_` and `scheduled_restart_time_` (`get_scheduled_restart_time`: now + interval * (1 +
U[0,0.1]) or 0), then `td::create_actor<Client>("Client/<token_key>", actor_shared(this, id), bot_token_, is_test_dc_,
tqueue_id_, parameters_, stat_.actor_id(&stat_), metrics_, first_start_time_)`. The `ActorShared` link token is the
`td::Container` id of the `ClientInfo`; it is how `raw_event`/`hangup_shared` find the record. The actor name contains
the full token (it appears in logs; see README "Security").

#### Authorization tracking (`raw_event`, ~L914)

`Client` sends `td::send_event(parent_, td::Event::raw(this))` once when TDLib reaches `authorizationStateReady` for
the first time (`Client::on_update_authorization_state`, ~L9815 Client.cpp) and `Event::raw(nullptr)` when an
authorized instance starts logging out or closing. `ClientManager` keeps `active_client_count_[tqueue_id]` (authorized
`Client`s per update queue) and, in the fork, sets `ClientInfo::was_authorized_ = true` (never reset; survives
restarts). `was_authorized_` gates per-bot metrics export and the 60-s `update_tdlib_statistics` fan-out.

#### Bot removal (`hangup_shared`, ~L960)

A `Client` never gets destroyed by `ClientManager`; it calls `stop()` itself, which destroys its `ActorShared<>
parent_` and delivers `hangup_shared` with the link token. Paths that lead there (all in `Client.cpp`):

| Trigger | Client behaviour before `stop()` | Data |
|---|---|---|
| Bot API `close` (`Client::on_cmd`, ~L14143; only for an authorized `Client` with TDLib; 429 `CloseFlood` with `retry_after = 600 - (now - first_start_time_)` if that is > 0 **and** `first_start_time_ > server start + 600`, i.e. bots first created during the first 10 min after server start may close at once) | `need_close_ = true`, TDLib `close`, `on_closed` -> `finish_closing` -> `stop()` immediately | DB dir and webhook entry kept |
| Bot API `logOut` | `clear_tqueue_ = true`, TDLib `logOut`; `on_closed`: `webhook_db_->erase(token)`, `rmrf` of bot dirs on scheduler 2, clear TQueue; then kept alive (see next row) | Everything of the token removed |
| Auth failure / revoked token / malformed token (`Client::start_up` "Wrong bot token") | `logging_out_`; `finish_closing` sets a timeout: without `next_authorization_time_` 1 s if the bot was authorized and `authorization_date_` is > 1800 s old, else 1800 s; with it `min(next_authorization_time_ - now, 1800)`. Meanwhile every request gets `get_closing_error()` (401 `Unauthorized: invalid api-id/api-hash`, 429 retry after, 400 `Logged out` after `logOut`, else 401 `Unauthorized`); then `stop()` from `Client::timeout_expired` (logs `Stop client`) | Acts as a negative cache: the token keeps its `ClientInfo` and does not hit new-bot flood control again |
| `Client::close()` from `ClientManager::close` | cancels a restart in progress (`cancel_restart("closing")`), `need_close_ = true`, TDLib `close`; if TDLib is already gone, `set_timeout_in(0)` -> `timeout_expired` -> `stop()` | |
| Graceful restart (state `Closing`) | TDLib `close` after draining | handled by `finish_restart`, record kept |
| Hot handover | the old instance closes TDLib when it has no work left or after 3600 s | handled by `hangup_shared` of the old bit, record kept |

`hangup_shared`: `client_.release()` (the `ActorOwn` must not send a hangup to a dead actor); if `restart_state_ ==
Closing && !close_flag_` -> `finish_restart(id)` and return. Otherwise: clear `restarting_client_id_`, fail queued
restart queries with `Closing`, fold metrics of never-authorized bots into `unauthorized_bot_requests_` and
`unattributed_cpu_samples_` (fork), erase from `token_to_id_` and `clients_` (destroys `BotStatActor`, drops this
record's reference to `BotMetrics`). If `close_flag_` and no clients remain -> `CHECK(active_client_count_.empty())`,
`close_db()`.

There is **no idle-bot eviction** in `ClientManager`: a `Client` lives until one of the triggers above. `active_bot_count`
on the stats page only counts bots with any request/response/update in the last 86400 s (`BotStatActor::is_active`).

#### Timers

| Timer | Period | Starts | Work |
|---|---|---|---|
| `ClientManager::timeout_expired` (actor timeout) | 25 ms (`WATCHDOG_TIMEOUT / 10`) | 600 s after start | `Watchdog::kick`; TQueue GC when due (`run_gc(get_unix_time(now))`, 50 ms budget inside TQueue, next run in 60 s if finished else 1 s; accumulates `tqueue_deleted_events_`, logs every +10000); first call enables global flood control unless `--local` |
| `run_periodic_tasks` via a fresh `td::SleepActor` per tick (fork) | >= 1 s (`PERIODIC_TASK_PERIOD`; the next tick is armed 1 s after the previous one ran, so it drifts) | 1 s after start | `check_restarts(now)`; for bots with `(id + tick) % 60 == 0` that have a `Client` and `was_authorized_` -> `Client::update_tdlib_statistics` (each bot once per 60 ticks; but a Container id is `slot << 32 \| 256*k`, and `2^32 % 60 == 256 % 60 == 16`, so `id % 60` is always a multiple of 4: the work lands only on every 4th tick, 15 buckets instead of 60); deferred `malloc_trim(0)` on scheduler 2 (glibc, `--malloc-trim`); stops rescheduling once `close_flag_` is set |
| main loop (`telegram-bot-api.cpp`) | 1 s | at start | `ServerCpuStat::update` on scheduler 11 (process CPU ticks, `LOG(WARNING) "CPU usage: ..."`) |
| main loop | 300 s (first one in the first loop iteration, `last_dump_time = start - 1000`), or on `SIGRTMIN+1`/`SIGRTMIN+2` and watchdog alarms | at start | `send_closure(client_manager, &ClientManager::dump_statistics)`; `ClientManager::close` also calls it once |

`ClientManager` has a single actor timeout and it belongs to `timeout_expired`; that is why the fork's 1-s tick uses
separate `SleepActor`s. Any other `set_timeout_in`/`set_timeout_at` call on `ClientManager` would re-arm (and break)
the 25-ms watchdog/GC timer.

`dump_statistics` (~L828) logs at WARNING: memprof top 50 allocations (if memprof is on), RSS/VM, buffer memory,
pending queries (`SharedData::query_list_`, sampled: first 20, last 20, ~50 in between), pending network queries, and
update/request rates of the top 10 bots.

#### Graceful restart glue (fork; semantics in `RESTARTS.md`)

`ClientInfo::RestartState` (`ClientManager` view) and `Client::RestartState` (`Client` view) map as follows:

```
check_restarts (1 s tick)            ClientInfo state   routing in send()          Client state
 └ start_restart(id, reason) ─────►  Pausing            getUpdates -> queue;       Pausing
     Client::restart(drain, P1)                         others -> Client
 P1 ok -> on_restart_paused ───────► Draining           everything -> queue        Paused -> Draining ->
     Client::continue_restart(P2)                                                  GoingOffline -> Offline (-> Draining)
 P2 ok -> on_restart_closing ──────► Closing            everything -> queue        Closing (TDLib close sent)
 Client stops -> hangup_shared ────► finish_restart:    -                          (new Client)
     None; create_client_actor(id); send webhook restore query; send_delayed(all queued, FIFO);
     schedule malloc_trim in 10 s
 P1/P2 error -> cancel_restart ────► None; failed_restart_count_++; restart_retry_time_ = now + 300 s * min(failed,12);
     count_failed_restart(reason): BotMetrics::on_restart_failed + total_failed_restart_count_++;
     queued queries -> old Client via send_delayed (or failed with Closing if close_flag_)
```

Selection in `check_restarts` (~L288), once per second:

1. If `restarting_client_id_` is still restarting: if queries are delayed (since `Pausing`) for longer than drain
   timeout + `MAX_RESTART_DURATION` (120 s) and it has queued queries, fail them with `429 retry after 1`
   (`RestartTimeout`); return (one restart at a time).
2. Return if `now < next_restart_time_` (cooldown `--tdlib-restart-cooldown-seconds`, set at every `start_restart`).
3. `can_restart(info)` = state `None`, `Client` present, `Client::can_restart()` (TDLib present, authorized, not
   closing/logging out, `!need_close_`, no restart, no `setWebhook` in progress).
4. Priority: first restartable bot in slot order with `is_restart_requested_` (`?restart=` on the stats page; ignores
   min uptime and `restart_retry_time_`; the flag is cleared by `start_restart`, so a cancelled requested restart is not
   retried) -> reason `request`;
   then every 5 s (`RESTART_MEMORY_CHECK_PERIOD`) if RSS > `--tdlib-restart-memory-limit-mib` -> heaviest restartable
   bot with uptime >= min uptime and past its retry time -> `memory limit`; then heaviest bot above
   `--tdlib-restart-bot-memory-limit-mib` -> `bot memory limit`; then the bot with the earliest due
   `scheduled_restart_time_` (only if `<= now`, past `restart_retry_time_`; min uptime is not checked here) -> `uptime`.
   "Heaviest" = `BotMetrics::get_restartable_memory()` if memory accounting is on (`memory_sampling_interval_ > 0`),
   else `Client::get_tdlib_update_count()`; `main` forces `tdlib_restart_bot_memory_limit_ = 0` (with `LOG(ERROR)`)
   when memory accounting is disabled or unsupported, so the `bot memory limit` trigger never compares update counts
   with bytes.

`ClientInfo` (statistics, metrics, `first_start_time_`, `token_to_id_` entry, Container id) survives a restart; only
the `Client` and its TDLib instance are replaced. The new `Client` reuses the same database directory, so no new login.

#### Hot handover glue (fork, `--tdlib-restart-hot-handover`; semantics in `RESTARTS.md`, "Hot handover")

```
start_restart (flag on) ──────────►  Preparing          everything -> Client       Preparing (getOption session_count;
     Client::prepare_restart(P0)                                                     key step up to 10 s, or the wait for
                                                                                     #0 and the relay up to drain)
 P0 ok -> on_restart_prepared ─────► Pausing            as above                   always hot with the flag (Client)
     Client::restart(drain, P1)      ... as above ...
 P2 ok, Client::is_retired() ──────► finish_restart     -                          old: Closing (retired);
     old_client_ = client_; client_bit_ ^= 1;                                       new Client: successor
     retired_instance_count_++; new Client created with is_successor and set_successor() on the old one;
     log "Handed over bot ..."; no malloc_trim yet; switch_count_++, is_restart_uncounted_ = true
 P0 error -> cancel_restart ───────► None (as a cancelled restart)
```

* The reason of a cancel (`RestartFailReason`, `BotMetrics.h`) is classified by `Client` where it cancels the restart
  and travels in the code of the error status of P0/P1/P2 (`create_restart_error`, `get_restart_fail_reason`), as
  `RESTART_ERROR_CODE_BASE` (2^20) plus the reason, so that no other error, for example one with an errno code, is
  taken for a reason; a `continue_restart` after a cancel in the state `Paused` returns the reason saved by
  `Client::cancel_restart`. `cancel_restart` counts it per bot (`tgbotapi_bot_tdlib_failed_restarts_total`) and in the
  server total by reason (`total_failed_restarts_`, `tgbotapi_tdlib_failed_restarts_total{reason}`), which is kept
  after the bot is removed. The test hook `restart_continue_delay_seconds` delays P1's `continue_paused_restart`.
* A hot handover is counted as a finished restart (`restart_count_`, `total_restart_count_`; `count_finished_restart`)
  in `raw_event`, when the new instance is authorized, not at the switch; `switch_count_` identifies the switch for
  `route_requests_to_new_client` instead. A new instance, which fails to start twice while the old one is open, or
  once after it was closed, is counted as a failed restart with the reason `successor_failed`
  (`count_failed_restart` in `hangup_shared`).

* `ClientInfo` gains `old_client_` (the retired instance while it finishes its requests), `client_bit_`,
  `is_client_authorized_`, `is_successor_recreated_` and `dedup_` (`HandoverDedup`, created for every bot only with
  the flag). The link token of a `Client` is `id | client_bit_`: Container ids keep the 8 low bits for the type, which
  is 0 here, so bit 0 is free; `raw_event` and `hangup_shared` mask it and compare it with `client_bit_` to tell the
  old instance from the current one.
* `hangup_shared` of the old instance: `old_client_.release()`, `retired_instance_count_--` (exported as
  `tgbotapi_tdlib_retired_instances`, and `switch_time_` as the per-bot age while `old_client_` exists); if `client_` exists,
  `Client::on_predecessor_closed` (the new instance grows to all its main sessions) and `malloc_trim` in 10 s; otherwise
  the record is erased as usual.
* `hangup_shared` of the current instance while `old_client_` is alive: a new instance, which was never authorized, is
  created once more (`is_successor_recreated_`) with the webhook restore query; a new instance, which was authorized
  (`close`, `logOut` or a lost authorization), closes the old one with `Client::close` (its remaining requests fail);
  otherwise the record waits for the old instance, and requests meanwhile get `429 retry after 5` from the dropped
  query.
* `check_restarts`: a bot with `old_client_` isn't selected (one handover per bot at a time), while other bots may be
  restarted, because `restarting_client_id_` is cleared at the switch; the RSS memory limit isn't checked while
  `retired_instance_count_ > 0`, because the memory of an old instance is released only when it is closed.
* `close` closes `old_client_` too; `get_stats` and `dump_statistics` skip a record without `client_`.

#### Statistics page (`get_stats`, ~L553)

Served by `HttpStatConnection` for any path other than `/metrics` (token check first, see section on HTTP). Arguments:
`id=<prefix>` (prefix filter on the token key; also hides the server block), `v=<level>` (if > 0: sets
`SharedData::next_verbosity_level_`, applied by the main loop; with `tag=<tag>` instead calls TDLib
`setLogTagVerbosityLevel`), `restart=<bot_id>|all` (fork: marks bots for restart). Returns `"Closing"` during shutdown.
Plain text, `key<TAB>value` lines, built in a 16 KiB `StackAllocator` buffer (silently truncated on overflow):

```
[tdlib_restart_requested  N]                      # fork, only with ?restart=
DURATION  inf  5sec  1min  1hour
uptime / bot_count / active_bot_count             # server block, only without ?id=
rss / vm / rss_peak / vm_peak
total_cpu / user_cpu / system_cpu                 # 4 windows from ServerCpuStat; 100% = one fully used core
buffer_memory
tdlib_restart_count / tdlib_failed_restart_count  # fork
active_webhook_connections / active_requests / active_network_queries
request_count ... update_count                    # 10 ServerBotStat lines x 4 windows, per-second rates (server aggregate)

id / uptime / token / username                    # per bot, top 50 by BotStatActor::get_score, blank line before each
[active_request_count] [active_file_upload_bytes] [active_file_upload_count]
[webhook [has_custom_certificate] [webhook_max_connections]]
head_update_id [tail_update_id pending_update_count]
tdlib_update_count [tdlib_restart_count] [tdlib_next_restart_in_seconds]          # fork
[tdlib_restart_state tdlib_restart_duration_seconds tdlib_restart_delayed_query_count]  # fork, during a restart
request_count/sec  update_count/sec               # 4 windows each
```

Per-bot `uptime` is the uptime of the current `Client` instance (`Client::start_time_`). `token` is the raw token
without any test-DC marker, so the production and the `/test` entry of the same token print identical `id`/`token`
lines (probe: `127:AAA/getMe` and `127:AAA/test/getMe` gave two such blocks; `?restart=127` then returned
`tdlib_restart_requested 2`). `webhook_max_connections` is printed only if it differs from
`--max-webhook-connections`; `head_update_id` and `tdlib_update_count` are always printed. CPU percentages are
`process ticks / all-CPU ticks of /proc/stat * 100 * hardware_concurrency` (`Stats.cpp to_percentage`). Score =
minute rate of (requests + updates) + 0.01 * all-time rate + max(active requests - 10, 0) + active upload bytes * 1e-8.
Black-box check (probe, cbd8511): a malformed token `126:AAA` (secret part < 24 chars) produced a block with
`username <failed to authorize>` (`<unauthorized>` while a valid-looking token is still authorizing).

#### Metrics page (`get_metrics`, fork; semantics in `METRICS.md`)

`/metrics[?bot=<label>]`. Only `was_authorized_` bots are listed; per label (`<bot_id>` or `<bot_id>_test`) only the
`ClientInfo` with the newest `first_start_time_` (several tokens of one bot). Memory of all listed bots is summed for
`tgbotapi_memory_unattributed_bytes`; server metrics are written only without `bot=`. During shutdown `get_metrics`
fails the promise with `Status::Error(500, "Closing")`; `HttpStatConnection::on_result` then calls `write_error`, which
closes the socket **without any HTTP response** (probe at synthesis: `/metrics` got an empty reply while `/` answered
`Closing`; corrected, see 00-overview.md). Everything is computed synchronously on the client thread from `ClientInfo`,
`BotMetrics`, `BotStatActor` and direct reads of `Client` (`get_bot_info`, `get_cache_stats`).

#### Shutdown (`close` ~L53, `close_db`, `finish_close`)

```
SIGINT/SIGTERM/SIGQUIT (SignalType::Quit) -> main: reset main-thread watchdog, send ClientManager::close(promise{can_quit=true})
close(): close_flag_ = true; watchdog_id_.reset(); dump_statistics(); Client::close() to every Client
          (no clients -> close_db() immediately)
          meanwhile: send() drops queries (429 retry 5), get_stats -> "Closing", get_metrics -> error
          (socket closed without an HTTP response),
          run_periodic_tasks/check_restarts stop, restarts in progress are cancelled by the Clients
hangup_shared() for each Client ... last one -> close_db()
close_db(): MultiPromiseActorSafe -> tqueue_->close(p1), webhook_db_->close(p2)   (binlog flush on scheduler 9)
finish_close(): resolve close_promises_, stop()  -> main loop exits, "FINISH ENGINE"
```

Observed log order (probe, cbd8511): `Stopping engine ... by a signal` -> `Stop client` -> `Closing databases` ->
`Stop ClientManager` -> `--------------------FINISH ENGINE--------------------`, exit code 0. (`Stop client` is
logged only by `Client`s whose TDLib instance was already gone, via `Client::timeout_expired`; authorized `Client`s
stop from `finish_closing` without that line.) A second signal exits immediately (`std::_Exit(0)`, logs `Receive stop
signal again. Exit immediately...`).

### Actors, threads and lifetimes

Threads: `ConcurrentScheduler(get_thread_count() - 1 = 11)` creates schedulers 0..11 (+1 internal extra scheduler);
scheduler 0 is the main thread (TDLib instances), 1..11 are threads. Scheduler ids are fixed in `SharedData`.

| Actor | Scheduler | Created by | Owned by / handle | Destroyed |
|---|---|---|---|---|
| `ClientManager` | 4 (`get_client_scheduler_id`) | `main` via `sched.create_actor_unsafe(...).release()` | nobody (raw `ActorId` in `main`, `HttpServer` factories, `HttpConnection`, `HttpStatConnection`, promises) | `finish_close()` -> `stop()` |
| `Client` (one per token key) | 4 | `create_client_actor` (`td::create_actor`, current scheduler) | `ClientInfo::client_` (`ActorOwn<Client>`); `Client::parent_` is `ActorShared<>` to `ClientManager` with link token = Container id | `Client` calls `stop()` itself; `hangup_shared` releases the `ActorOwn` |
| `td::ClientActor` (TDLib) | 0 | `Client::start_up` | `Client::td_client_` | by `Client` after `authorizationStateClosed` |
| `BotStatActor` per bot | 4 | `BotStatActor(parent)` ctor in `send` (registered with `Deleter::None`, `ActorOwn` released) | embedded by value in `ClientInfo` (inside `td::Container` slots); `ActorId` given to `Client`, `Query::stat_actor_` | when the `ClientInfo` slot is erased (`BotStatActor::operator=(&&)` calls `do_stop()`) |
| `BotStatActor stat_` (server aggregate) | 4 | member initializer of `ClientManager` (under scheduler 4 guard) | member | with `ClientManager` |
| `Watchdog` "ManagerWatchdog" | 5 | `start_up` | `watchdog_id_` | `close()` resets it |
| `td::SleepActor` "PeriodicTaskSleepActor" (fork) | 4 | `schedule_periodic_tasks`, one per tick | released immediately | stops itself after firing |
| `CpuSampler` x 12 (fork) | 0..11, one each | `start_cpu_sampling` (`create_actor_on_scheduler`), only if `--cpu-sampling-rate-hz > 0` and `CpuSampler::init()` succeeds (else `LOG(ERROR)`, `cpu_sampling_period_` stays 0) | `cpu_samplers_` | with `ClientManager` (hangup -> `stop`, timer deleted in `tear_down`) |
| `ConcurrentBinlog` actors for `tqueue.binlog`, `webhooks_db.binlog` | 9 | `start_up` | `SharedData::tqueue_` callback / `SharedData::webhook_db_` | closed in `close_db` |
| `HttpServer`, `HttpConnection`, `HttpStatConnection` | 4 (`HttpInboundConnection` gets scheduler 6 as its slow scheduler, `HttpServer::accept`) | `main` / `HttpServer` | hold `ActorId<ClientManager>` | per connection |

Message passing:

* inbound: `send_closure(client_manager, &ClientManager::send / get_stats / get_metrics / on_query_abandoned / close /
  dump_statistics)`; `Event::raw` and hangup from `Client` (`raw_event`, `hangup_shared`); promise lambdas from
  `Client::restart` / `continue_restart` (`on_restart_paused`, `on_restart_closing`); `CpuSampler` callback ->
  `send_closure(... on_cpu_samples)` from each sampler thread.
* outbound: `send_closure(client_, &Client::send / send_delayed / close / restart / continue_restart /
  update_tdlib_statistics)`; `Watchdog::kick`; `run_on_scheduler(2, malloc_trim)`.
* direct synchronous reads (same scheduler only): `client_.get_actor_unsafe()->can_restart()`, `get_bot_info()`,
  `get_tdlib_update_count()`, `get_cache_stats()`; `BotStatActor` getters; `BotMetrics` methods.

`Query` lifetime: `PromisedQueryPtr` = `unique_ptr<Query, PromiseDeleter>`. Resetting it delivers the query to the
HTTP connection's promise; destroying it unanswered answers `429 retry after 5` (`QueryFailReason::Dropped`). Restore
queries carry an empty promise and `is_internal = true` (no HTTP peer, not counted in bot statistics, not subject to
`Client` server-flood limits).

### State and persistence

In-memory state of `ClientManager` (all touched only on scheduler 4):

| Field | Meaning |
|---|---|
| `clients_` (`td::Container<ClientInfo>`) | Records; id = `(slot << 32) \| generation` (generation starts at 256 and grows by 256 on every erase of the slot); `ids()` iterates in slot order, not creation order; records live by value in a `vector`, so `create` may move all of them (`ClientInfo *` is invalidated; `ActorId`s stay valid because `Actor`'s move updates its `ActorInfo`); `erase` assigns a default `ClientInfo` to the slot |
| `token_to_id_` | token key (`"<token>"` or `"<token>/test"`) -> Container id |
| `flood_controls_` | IP string -> `FloodControlFast`; never shrinks in the fork |
| `global_flood_control_`, `is_global_flood_control_enabled_` | global new-bot limiter, enabled at first `timeout_expired` |
| `active_client_count_` | tqueue_id -> number of authorized `Client`s; must be empty at `close_db` |
| `close_flag_`, `close_promises_` | shutdown state |
| `next_tqueue_gc_time_`, `tqueue_deleted_events_`, `last_tqueue_deleted_events_` | TQueue GC bookkeeping |
| fork: `restarting_client_id_`, `next_restart_time_`, `next_memory_check_time_`, `malloc_trim_time_`, `total_restart_count_`, `total_failed_restart_count_`, `periodic_task_count_` | restart scheduler state |
| fork: `rejected_queries_[RejectReason]`, `unauthorized_bot_requests_` | server-level counters |
| fork: `cpu_sampling_period_`, `cpu_samplers_`, `unattributed_cpu_samples_`, `threads_[scheduler]` | CPU sampling aggregates |

`ClientInfo` (one per token key): `stat_` (`BotStatActor`), `token_` (key), `tqueue_id_`, `client_`; fork adds
`bot_token_` (raw), `is_test_dc_`, `first_start_time_`, `start_time_`, `metrics_` (`shared_ptr<BotMetrics>`, shared
with `Client`, `WebhookActor`, `BotStatActor`), `was_authorized_`, and restart fields (`restart_state_`,
`restart_queries_` FIFO, `restart_start_time_`, `scheduled_restart_time_`, `restart_retry_time_`, `restart_count_`,
`failed_restart_count_`, `is_restart_requested_`). Everything in `ClientInfo` is lost when the bot is removed
(`hangup_shared`) and on process restart; metrics counters restart from zero.

Shared state (`SharedData`, one per process): `tqueue_` and `webhook_db_` ("not thread-safe, must be used from a
single thread": the client scheduler), `query_count_`/`query_list_size_`/`query_list_` (all live `Query` objects except
`getUpdates` are linked into `query_list_` for `dump_statistics`), `next_verbosity_level_`, `unix_time_difference_`
(set by `Client`s on authorization; `get_unix_time` returns 0 before any bot is authorized, so TQueue GC deletes
nothing until then).

On-disk files in `--dir` (`ClientParameters::working_directory_`):

| File | Engine | Key / record | Written by | Removed |
|---|---|---|---|---|
| `tqueue.binlog` | `td::Binlog` (replay) then `ConcurrentBinlog` | event types 2314 / 2315 (with `extra`): `queue_id` (int64 = tqueue_id), `event_id`, `expires_at`, `data` (JSON of the update), [`extra`] | `TQueue::push` from `Client` | `TQueue` pop/GC/`clear` (logOut, `drop_pending_updates`) |
| `webhooks_db.binlog` | `BinlogKeyValue<ConcurrentBinlog>` (magic `0x2a280000`, TL strings key/value; erase = empty rewrite event) | key `"<token>"` or `"<token>:T"` (test DC) | `Client::save_webhook` (~L17527 Client.cpp) on verification / allowed_updates / cached IP change | `Client::on_webhook_closed` (webhook deleted/replaced/failed), `Client::on_closed` on logOut, `start_up` "DROP WEBHOOK" for tokens outside `--filter` |
| `<token>[:T]/` (`:` -> `~` without colon support) and `--files-dir` equivalent | TDLib databases | per token | `Client`/TDLib | `rmrf` on logOut |

`webhooks_db` value format (produced by `Client::save_webhook`, parsed by `get_webhook_restore_query` in this fixed
order; for the parser each segment is optional except the URL, while `save_webhook` always writes `#maxc`, writes
`#allow` only if `allowed_update_types_ != DEFAULT_ALLOWED_UPDATE_TYPES`, and the other segments only when set):

```
[cert/][#maxc<N>/][#ip<address>/][#fix_ip/][#secret<token>/][#allow<uint64 bitmask>/]<url>
   -> setWebhook args: certificate=previous, max_connections, ip_address, fix_ip_address=1, secret_token,
                       allowed_updates (a JSON number, accepted only for internal queries), url
```

Segment values are read with `read_till('/')`; the URL is the remainder and may contain `/`. Unknown segments are not
skipped: they become part of the URL. On restore, `Client::get_webhook_fix_ip_address` treats an internal query's
`fix_ip_address` as "present = true", `certificate=previous` re-uses `<dir>/<token>/cert.pem`, and the internal
restore bypasses the 1-s `setWebhook` flood check (`process_set_webhook_query`).

Write durability (code reading, partly unverified): both binlogs are written through `ConcurrentBinlog`'s
`BinlogActor` on scheduler 9, which `write()`s buffered events within `FLUSH_TIMEOUT = 1 ms`; TQueue and webhook
writes pass no sync promise, so `fsync` happens only on explicit syncs/close. A process crash therefore loses at most
the last ~1 ms of changes; an OS crash or power loss can lose whatever the kernel had not written back (unverified).

Process-level persistence summary: pending updates (TQueue) and webhook settings survive restarts of the process;
everything else of `ClientManager` is in memory. Bots without a webhook entry have no `Client` after a process restart
until their first request.

### Errors, limits and flood control

| Situation | Answer | Where |
|---|---|---|
| Malformed token / id out of range | 401 `Unauthorized: invalid token specified` | `send` |
| Token not served by this instance (`--filter rem/mod`) | 421 `Misdirected Request: forbidden token specified` | `send` |
| `close` for a bot without `ClientInfo` | 400 `Bad Request: the bot has already been closed` | `send` |
| New bot from a throttled IP / globally throttled | 429 `Too Many Requests: retry after N`, header `Retry-After` | `send` |
| Server closing | 429 retry after 5 (`Dropped`) | `PromiseDeleter` |
| Query sent to a `Client` actor that already stopped (race before `hangup_shared`) | 429 retry after 5 (`Dropped`): `Scheduler::send_immediately_impl` drops events for dead actors (`ActorId::get_actor_info() == nullptr`), destroying the closure and thus the `PromisedQueryPtr` | `PromiseDeleter` |
| Query reaching a `Client` that is closing (`close`, shutdown) / logging out | 500 `Internal Server Error: restart` / 401, 429 or 400 from `Client::get_closing_error` | `Client::fail_query_closing` |
| > 10000 queries delayed by a restart | 429 retry after 1 (`RestartQueueFull`) | `send` |
| Restart longer than drain timeout + 120 s | queued queries 429 retry after 1 (`RestartTimeout`) | `check_restarts` |
| Bot removed during a restart / shutdown during restart | queued queries 429 retry after 1 (`Closing`) | `hangup_shared`, `cancel_restart` |

`FloodControlFast` is a set of token buckets: `add_limit(duration, count)` gives capacity `count - 1` and refill rate
`count / duration`; `retry_after = int(wakeup_at - now) + 1`.

| Limiter | Buckets | Effective behaviour |
|---|---|---|
| Per IP (`flood_controls_[ip]`) | (60 s, 20), (3600 s, 600) | burst of ~20 new bots, then 1 per 3 s, long-term 1 per 6 s. Probe: 20 new tokens from one `X-Real-IP` accepted, the 21st got `429` with `Retry-After: 3` |
| Global | (60 s, 1000), (3600 s, 10000) | burst ~1000, then ~16.7/s, long-term ~2.8/s; disabled for the first 600 s after start and always in `--local` |

IP selection: the TCP peer address is used only if it is valid and not reserved; for loopback/private peers (the
usual reverse-proxy setup) and for **all IPv6 peers** (`IPAddress::is_reserved` returns `true` for any IPv6 address)
the `X-Real-IP` header is trusted, and without it no per-IP limit applies.

Other limits in this area: `MAX_RESTART_QUERIES = 10000` per bot; one restart at a time; restart cooldown; TQueue (in
`td/tddb/td/db/TQueue.cpp`, `TQueueImpl`) caps each queue at 100000 events and 128 MiB of event data (both per queue,
i.e. per `tqueue_id`) and 512 KiB per event; stats page 16 KiB and top 50 bots; `dump_statistics` top 10 bots.
Per-bot request flood limits (`fail_query_flood_limit_exceeded`: active requests > 1000 + updates/min, active upload
bytes > 4 GiB, active uploads > 100 + updates/min / 5) live in `Client::do_send`; they are skipped for internal queries,
in `--local`, during the first 60 s after server start, and for delayed restart queries (`Client::send_delayed`).

### Interfaces with other components

Inbound:

| Caller | Call | Notes |
|---|---|---|
| `HttpConnection::handle` | `ClientManager::send(PromisedQueryPtr)` | one per HTTP request |
| `HttpConnection::hangup` (fork) | `on_query_abandoned(token_key, method)` | HTTP client closed before the answer; increments `BotMetrics::on_query_abandoned` if the token key is known |
| `HttpStatConnection::handle` | `get_stats(promise, args)` / `get_metrics(promise, args)` (path `/metrics`, fork) | after Bearer-token check |
| `main` | `close(promise)`, `dump_statistics()` | |
| `Client` | `Event::raw(this/nullptr)` -> `raw_event`; destruction -> `hangup_shared`; restart promises | link token = Container id |
| `CpuSampler` (fork) | callback -> `on_cpu_samples(Samples)` | once a second per thread |
| itself | `send_closure_later(..., &ClientManager::send, restore query)` at start | |

Outbound:

| Callee | Call |
|---|---|
| `Client` | `send`, `send_delayed` (fork, skips flood checks), `close`, `restart`, `continue_restart`, `update_tdlib_statistics` (fork); unsafe reads `get_bot_info`, `can_restart`, `get_tdlib_update_count`, `get_cache_stats`; static `get_method_stat_id` |
| `SharedData` | `tqueue_` (create, `run_gc`, `close`), `webhook_db_` (create, `get_all`, `get`, `erase` on DROP, `close`), counters |
| `BotStatActor` / `BotMetrics` | getters for the pages; `set_metrics`; `add_response_counts`, `get_cpu_sample_count`, `get_memory_stats`, `get_restartable_memory`, `write_metrics`, static `add_cpu_samples` |
| `Watchdog` | `kick` every 25 ms (after 600 s); the watchdog re-kicks itself from its own 0.25-s timeout, so a > 0.25 s gap since the last kick (only if verbosity >= ERROR) logs `ManagerWatchdog timeout expired after N seconds` and sends `SIGRTMIN+2` to the client thread (stack trace + statistics dump) |
| `WebhookActor` | static `get_total_connection_count` |
| TDLib | `td::ClientActor::execute(setLogTagVerbosityLevel)`, `td::get_pending_network_query_count`, `td::dump_pending_network_queries` |
| `HeapSampler`, `CpuSampler` (fork) | static stats getters, `CpuSampler::init`, `get_io_stat` |

### Changes of this fork in this area (vs upstream e3e9dd8)

Overview and user-facing semantics: `README.md` ("Changes of this fork"), `RESTARTS.md`, `METRICS.md`; proofs in
`VERIFICATION.md`. Code-level changes (`git diff e3e9dd8 origin/master -- telegram-bot-api/ClientManager.* telegram-bot-api/Stats.h`):

1. **`ClientInfo` gained a constructor** (upstream it is already a `class`, but with only 4 public fields and no
   constructor, brace-initialized in `send` as `ClientInfo{BotStatActor(...), token, tqueue_id, td::ActorOwn<Client>()}`)
   and new fields: `bot_token_`, `is_test_dc_`, `first_start_time_`, `start_time_`, `metrics_`, `was_authorized_`,
   restart fields. The constructor creates the `BotMetrics` and links `stat_.set_metrics(metrics_)`.
2. **`create_client_actor`** extracted from `send` so that `finish_restart` can recreate the `Client`; it passes the
   new `Client` ctor args `metrics` and `first_start_time` (the latter keeps the 10-minute `close` flood window across
   restarts, `Client::on_cmd`).
3. **Restart orchestration**: routing branch in `send`, the whole `request_restart` .. `fail_restart_queries` family,
   the `Closing` branch in `hangup_shared`, `?restart=` and restart lines on the stats page. Policy and phases:
   `RESTARTS.md`; `Client` side: `Client::restart`, `continue_restart`, `check_restart`, `cancel_restart`.
4. **Periodic tasks** (`schedule_periodic_tasks`/`run_periodic_tasks`, 1 s via `SleepActor`), independent of the
   upstream 600-s-delayed `timeout_expired`.
5. **Metrics glue** (`ClientManagerMetrics.cpp`): `get_metrics`, `declare_metrics`, `add_server_metrics`,
   `add_bot_metrics`, `on_query_abandoned`; `rejected_queries_` increments at every early return of `send`;
   `unauthorized_bot_requests_`/`unattributed_cpu_samples_` folding in `hangup_shared`; `was_authorized_` in
   `raw_event`. Metric names: `METRICS.md`.
6. **CPU sampling setup** (`start_cpu_sampling` at the end of `start_up`; `on_cpu_samples` attributes samples to
   `BotMetrics` contexts registered by `Client`, stores per-thread CPU time, lag histograms, 60-entry max-lag ring).
7. **`Stats.h`**: `ServerBotStat::Response` gained `method_id_`, `http_status_code_`, `fail_reason_`, `duration_`,
   `query_size_`; `BotStatActor` gained `metrics_`/`set_metrics` and forwards every `Response` to
   `BotMetrics::on_response` (so per-bot request metrics are fed by the same path as the upstream stats). The
   per-bot `BotStatActor` also forwards every event to its parent (the server-aggregate `ClientManager::stat_`), whose
   `metrics_` is null, so each response is counted in `BotMetrics` exactly once. `Query::send_response_stat`
   aggregate-initializes the first four `Response` fields and assigns the fork fields afterwards. `Stats.cpp` is
   unchanged.
8. Neighbouring changes that feed `ClientManager`: `HttpConnection` remembers `token_`/`method_` for abandoned requests;
   `HttpStatConnection` requires `Authorization: Bearer` and routes `/metrics`; `ClientParameters` gained the restart,
   sampling and `message_unload_delay_` options; `main` parses them (`telegram-bot-api.cpp`) and configures
   `HeapSampler` before the scheduler starts.

### How to extend (concrete recipes)

**A. New server-level counter or a new reason for rejecting a request before it reaches a bot**
1. `ClientManager.h`: add the enum value to `RejectReason` before `Size` (or a new member counter).
2. `ClientManagerMetrics.cpp`: append the label to `REJECT_REASON_NAMES` in the same order (a `static_assert`
   checks the count); for a new metric add `writer.declare(...)` in `declare_metrics` and `writer.add(...)` in
   `add_server_metrics`. Adding an undeclared metric aborts (`LOG_CHECK` in `MetricsWriter::get_family`).
3. `ClientManager.cpp` `send`: increment the counter on the new early-return path.
4. `METRICS.md`: document the metric/label (`test/test_docs.py` fails on undocumented or stale metric names).
5. `test/restart/restart_test.py` `scenario_metrics`: assert the counter.

**B. New per-bot value on the stats page and/or `/metrics`**
1. If it is state of the TDLib instance: add a getter to `Client` (or a field to `ServerBotInfo` filled in
   `Client::get_bot_info`); if it must survive restarts: put it into `ClientInfo` or `BotMetrics`.
2. Stats page: add `sb << "name\t" << value << '\n'` in the per-bot loop of `get_stats` (keep units in names; keep
   the line optional if usually zero - the page is capped at 16 KiB).
3. Metrics: declare in `declare_metrics` (or `BotMetrics::declare_metrics`), write in `add_bot_metrics`; guard reads
   of `client_` with `client_.empty()` as `add_bot_metrics` does; escape free-form label values with
   `MetricsWriter::escape_label_value`.
4. Document in `METRICS.md` / `RESTARTS.md`.

**C. New option that changes `ClientManager` behaviour**
1. `ClientParameters.h`: add a field with a default and a comment (unit in the name).
2. `telegram-bot-api.cpp`: `options.add_checked_option(...)` (name ending in its unit, see README) and validation in
   an `options.add_check`.
3. Read it via `parameters_->...` (the struct is `const` after start).
4. Docker gets it for free via `TELEGRAM_<NAME>` (`docker/entrypoint.sh`); `test/test_docs.py` checks that documented
   options exist. Add a case to `scenario_options` if it is validated.

**D. New admin action on the statistics port** (like `?restart=`)
1. Parse the argument in the `args` loop of `get_stats` (or branch on the path in `HttpStatConnection::handle` and add
   a new `ClientManager` method taking a `Promise<BufferSlice>`).
2. Perform it synchronously or schedule it; print a result line before the `DURATION` header (as
   `tdlib_restart_requested`).
3. The port is protected only by the Bearer token; note the new side effect in README "Security".

**E. New periodic job**
* Needs to run from process start, at most once a second: add it to `run_periodic_tasks` (guarded by `close_flag_`);
  iterate `clients_.ids()` with a modulo like `TDLIB_STATISTICS_PERIOD` to spread per-bot work - but take the modulo
  of the slot (`id >> 32`), not of the raw id, which only hits every 4th tick for a period of 60 (see Timers).
* High-frequency, may start after 600 s: `timeout_expired` (runs every 25 ms; keep it O(1)). Never call
  `set_timeout_in` on `ClientManager` for another purpose: it has one timeout and it drives the watchdog/GC; use a
  `td::SleepActor` (as `schedule_periodic_tasks` does) or a child actor.
* Heavy or blocking work: `td::Scheduler::instance()->run_on_scheduler(<other scheduler>, ...)` as done for
  `malloc_trim` (note: the lambda signature changes with newer TDLib, see pitfalls).

**F. New per-bot state that survives graceful restarts**
1. Add the field to `ClientInfo` (initialize it in the constructor). It survives restarts but not bot removal or
   process restart. It must be movable (records are moved when the Container grows and on `erase`); never keep a
   `ClientInfo *` or a reference to a field across `clients_.create(...)` or into a promise - keep the Container id and
   re-`get` it (returns `nullptr` once the record is gone).
2. If the `Client` needs it: extend the `Client` constructor (`Client.h`/`Client.cpp`) and the single creation site
   `create_client_actor`. Do not add `td::Actor`-derived members by value without a move-assignment that stops the
   old actor (see `BotStatActor::operator=`).

**G. Persist a new per-bot webhook-like setting across process restarts**
* Preferred: a separate `BinlogKeyValue<ConcurrentBinlog>` created in `start_up` next to `webhooks_db` (scheduler 9),
  stored in `SharedData`, and closed in `close_db` with another `mpas.get_promise()`; apply it in `send` (new bot) and
  in `finish_restart`, before forwarding queued queries; drop keys outside `token_range_` consistently.
* Extending the `webhooks_db` value: emit a new `#tag<value>/` segment in `Client::save_webhook` and parse it in
  `get_webhook_restore_query` at the same position relative to the other segments; make `Client::process_set_webhook_query`
  / `finish_set_webhook` accept it from internal queries, and add it to the "webhook is not modified" equality check in
  `process_set_webhook_query`, otherwise a `setWebhook` that changes only the new setting answers "Webhook is already
  set" without saving it. A binary without the parser would treat the segment as part of the URL (downgrade breaks
  the webhook).

**H. New trigger for graceful restarts**
1. `check_restarts`: compute the candidate with `can_restart(...)`, respect `restart_retry_time_` and min uptime as
   the memory triggers do, and call `start_restart(id, "<reason>")`; keep "one restart at a time" and the cooldown
   (both enforced before the candidate scan).
2. Add the reason to the log line list and the option table in `RESTARTS.md`.

**I. Change new-bot admission (flood control, allow/deny lists)**
* All in the `id_it == token_to_id_.end()` branch of `send`, before `clients_.create`. Count rejections with a new
  `RejectReason` (recipe A). Keep `close` handling before admission. Consider porting upstream's
  `IPAddress::get_ip_address` change (`5de5374`; the function already exists in the fork's TDLib, so it can be
  cherry-picked now) and `ExpiringFlatHashMap` (`8370821`; `td/utils/ExpiringFlatHashMap.h` is absent in the fork's
  TDLib, needs the TDLib update) first (pitfalls). Decide explicitly how IPv6 peers are keyed (`is_reserved` treats
  them all as reserved).

### Pitfalls, invariants and upstream-merge hotspots

Invariants:

* `ClientManager`, every `Client`, every `BotStatActor`, `BotMetrics`, `TQueue` and `webhook_db_` users run on
  scheduler 4. `get_actor_unsafe()` reads of `Client` and the lock-free `BotMetrics` counters depend on it; never move
  `Client` or `ClientManager` to another scheduler or call these from another thread.
* `client_` of a live `ClientInfo` is non-empty except transiently inside `hangup_shared` (released, then either
  recreated by `finish_restart` or erased). `get_stats` and `dump_statistics` rely on that (unconditional
  `get_actor_unsafe()->get_bot_info()`); `add_bot_metrics` and `check_restarts` check `client_.empty()` anyway.
  Non-empty does not prove the actor is alive, see Open questions.
* `BotStatActor` requires a `Request` event before the matching `Response` (`CHECK(active_request_count_ >= 0)`).
  `Query::set_stat_actor` sends the `Request`; set it before answering (as the `RestartQueueFull`/`fail_restart_queries`
  paths do), never after. Queries rejected in `send` before routing have no stat actor and appear only in
  `tgbotapi_rejected_requests_total`.
* `td::Container` reuses slots: ids encode a generation, so stale ids from late promises return `nullptr` (all restart
  callbacks check this). Iteration order is slot order.
* Delayed queries must reach the new `Client` after the webhook restore query and in FIFO order (`finish_restart`).
* `close_db` runs only when `clients_` is empty and `active_client_count_` is empty (CHECK).

Pitfalls:

* **600-second warm-up.** `set_timeout_in(600.0)` in `start_up` delays the first `timeout_expired`: no watchdog kicks
  (the `ClientManager` watchdog is inactive until first kicked), no TQueue GC, and **no global flood control** for the
  first 10 minutes. Work that must run from the start belongs in `run_periodic_tasks`.
* **`--filter` is destructive for webhooks**: entries of bots outside the range are erased from `webhooks_db.binlog`
  at start ("DROP WEBHOOK"), not just ignored.
* **TQueue is per bot user id, not per token**: different tokens of the same bot share `tqueue_id` and pending
  updates; `active_client_count_` counts them, but its duplicate check is commented out. Webhook entries are per token.
* **X-Real-IP trust**: requests from reserved/loopback peers are throttled by the header value. **Every IPv6 peer
  counts as reserved** (`IPAddress::is_reserved`, IPv6 branch is a TODO returning `true`), so a server reachable
  directly over IPv6 lets clients choose their flood-control key via `X-Real-IP` or skip the per-IP limit by omitting
  it (code-confirmed, not probed: no public IPv6 peer in the sandbox). In this tree (code inherited unchanged from
  upstream e3e9dd8) the value is normalized with `IPAddress::init_host_port`, which calls `idn_to_ascii` and
  `getaddrinfo`; a hostname in the header triggers a resolver call on the client thread (code-confirmed; latency impact
  not measured - in the sandbox a failing lookup took ~3 ms). Unparseable values are used verbatim as map keys and
  `flood_controls_` never shrinks. Upstream fixed both (`5de5374` "Improve ip_address check":
  `IPAddress::get_ip_address`, available in the fork's TDLib already; `8370821`: `ExpiringFlatHashMap` with 1-hour
  expiry, needs a newer TDLib); neither changes the IPv6 behaviour.
* **Corrupted `webhooks_db.binlog` aborts the start**: a record that fails TL parsing hits `LOG_CHECK` in
  `BinlogKeyValue::init`; an unreadable/locked `tqueue.binlog` hits `.ensure()`. There is no "skip bad record" path
  for webhooks (TQueue events that fail to replay are erased instead).
* **Restore log lines contain secrets**: `get_webhook_restore_query` logs `WEBHOOK: <token>[:T] ---> <value>` and
  `start_up` logs `DROP WEBHOOK: ...` at WARNING, including the webhook URL and `#secret<secret_token>`.
* **Negative cache of bad tokens**: a malformed/unauthorized token keeps a `ClientInfo` and a `Client` for up to 1800 s
  (`Client::finish_closing`); `bot_count` and `tgbotapi_bots{state="unauthorized"}` grow accordingly (probe: 22 bogus
  tokens -> 22 unauthorized bots).
* **`?restart=<id>` on a bot that cannot restart** (e.g. unauthorized) still counts in `tdlib_restart_requested` (probe
  returned 1 for an unauthorized token) and leaves `is_restart_requested_` set until a restart actually starts; while
  set, the bot is skipped as a candidate for the `uptime` trigger.
* **`?v=0` does nothing** (only levels > 0 are applied); `?id=` is a token-prefix match, not an exact id.
* **Stats page** shows full bot tokens and webhook URLs, is truncated at 16 KiB, and has side effects (`v`, `restart`)
  on GET: it must stay behind the Bearer token and off the internet (README "Security").
* **Metrics/stat pages are built synchronously** on the client thread; cost grows with the number of bots and stalls
  all bots while it runs (inferred from code; not measured here).
* Adding a metric without `declare` aborts the process on the first scrape; undocumented metrics fail
  `test/test_docs.py`.
* During shutdown new requests get `429 retry after 5`, not 5xx; `/metrics` closes the connection without any HTTP
  response (promise error -> `HttpConnectionBase::write_error`; probe) and `/` returns `Closing`.
* `hangup_shared` also fails delayed restart queries when a `Client` dies mid-restart without shutdown; this path does
  not increment `total_failed_restart_count_`.

Upstream-merge hotspots (upstream/master is 56 commits ahead, Bot API 10.5):

* `ClientManager::send`, new-bot IP block: upstream rewrote it (`5de5374`, `8370821`); the fork added
  `rejected_queries_` increments inside the same lines - resolve by taking upstream code and re-adding the increments.
* `ClientManager.h` include list and `flood_controls_` type (`ExpiringFlatHashMap`, requires the TDLib update).
* Newer TDLib (1.8.71) `Scheduler::run_on_scheduler` and `td::SleepActor` take a nullary `SimpleAction` (upstream
  changed `[](td::Unit)` to `[]` in `telegram-bot-api.cpp`, `Client.cpp` and `WebhookActor.cpp`). The two fork-only
  call sites in this file auto-merge but will not compile and must be converted by hand: `schedule_periodic_tasks`
  (`SleepActor` + `PromiseCreator::lambda`) and the `malloc_trim` lambda in `run_periodic_tasks`. The fork added no new
  `SleepActor`/`run_on_scheduler` call sites to `Client.cpp`; it only edited bodies of upstream ones (textual conflict
  in `Client::fail_query_flood_limit_exceeded`, section 8 R8). (Wording corrected at synthesis.)
* `Client` constructor / `can_restart` / `get_bot_info` signatures (used by `create_client_actor`, restart and
  pages): any upstream change to `Client.h` public API conflicts with the fork's additions.
* `get_stats` line set and `Stats.h` (`ServerBotStat::Response` is aggregate-initialized in `Query::send_response_stat`).
* `parameters->version_` in `telegram-bot-api.cpp`.

### Open questions

* Why is global new-bot flood control enabled only after the first `timeout_expired` (600 s)? Presumably to let all
  bots reconnect after a process restart (inferred, not documented in code).
* What was the intent of `active_client_count_` given that its only consumer (the duplicate-queue check in `send`) is
  commented out? It is still maintained and CHECKed at shutdown.
* `deleteWebhook` as the first request of a bot whose `Client` was removed by `close` (webhook entry kept) skips the
  restore and is answered "Webhook is already deleted" without erasing the `webhooks_db` entry, so the webhook would
  come back at the next process start (from code reading of `ClientManager::send` and
  `Client::process_set_webhook_query`; not reproduced - needs an authorized bot).
* `METRICS.md` says bot metrics are removed after "closing of an inactive bot", but no idle-bot eviction exists in
  `ClientManager`; the matching code paths are the delayed `stop()` of a closed/logged-out/unauthorized `Client`.
  Doc wording or a missing feature?
* Durability of `ConcurrentBinlog` writes: from code, events reach the OS within ~1 ms and are not `fsync`ed per
  write (see State and persistence); behaviour on OS crash/power loss was not tested.
* Stale `Client` pointer window (unverified, upstream pattern): `get_actor_unsafe()` does not check that the actor is
  alive (`ActorId::get_actor_unsafe` dereferences the `ActorInfo` without `is_alive()`). The hangup from a stopping
  `Client` is executed immediately when `ClientManager` is idle with an empty mailbox, but is queued behind earlier
  events otherwise; a `get_stats`/`dump_statistics`/`check_restarts` handled in that window would read a destroyed
  `Client`. Not reproduced.
* `tdlib_restart_requested` and the restart scan match tokens by the prefix `<bot_id>:` of the token key, so one
  `?restart=<bot_id>` marks both the production and the test-DC instance and all tokens of the bot (probe: 2 for one
  token used with and without `/test`). Intended?
* Memory bound of `restart_queries_`: up to 10000 full queries (including uploaded-file references) per restarting
  bot; no byte limit (unverified impact).

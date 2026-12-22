# telegram-bot-api architecture (fork Ruddy35/telegram-bot-api at cbd8511)

## How to use this document

This is the entry point of an architecture reference for the Telegram Bot API HTTP server (C++17 on TDLib) as forked
in `Ruddy35/telegram-bot-api`, at `origin/master` = cbd8511 (Bot API 10.3, TDLib bc9c263e 1.8.67 + fork td-patch).
The upstream base of the fork is e3e9dd8. The fork is 36 commits ahead of it and 56 commits behind `upstream/master`
5df614c (Bot API 10.5, TDLib 1.8.71). This page gives the big picture, the end-to-end flows and the recipes. The
numbered sections hold the details and the proofs.

| # | File | Covers |
|---|---|---|
| 1 | [01-process-http.md](01-process-http.md) | `main`: options, env, logging, signals, the scheduler/thread map, root actors, main loop, shutdown; the HTTP front end (`HttpServer`, `HttpConnection`, `HttpStatConnection`, tdnet parser limits); `Watchdog` |
| 2 | [02-client-manager.md](02-client-manager.md) | `ClientManager`: token checks, routing, new-bot flood control, `ClientInfo`, bot creation/removal, TQueue/webhooks_db creation and webhook restore, timers, stats page, shutdown, the fork's restart orchestration |
| 3 | [03-query.md](03-query.md) | `Query`, `PromisedQueryPtr`/`PromiseDeleter`, answer/fail API, query producers, dispatch in `Client` (`do_send`, `on_cmd`, `methods_`), the `process_*` contract, parking containers, TDLib->Bot API error mapping, input files, a full `sendMessage` trace |
| 4 | [04-client-core.md](04-client-core.md) | `Client` core: member layout, TDLib bridge (`send_request`, `handlers_`, `on_result`, `TdOn*Callback`), authorization, `on_update` and caches, close/logout, the restart state machine inside `Client` |
| 5 | [05-client-methods.md](05-client-methods.md) | The ~190 method handlers: argument model, parser catalogue, `check_*` helpers and `AccessRights`, the send path (`do_send_message`, pending sends), handler patterns P1-P4, metric method ids |
| 6 | [06-client-updates.md](06-client-updates.md) | Update pipeline (`on_update` -> per-key queues -> `add_update_impl` -> `TQueue`), `UpdateType`/`allowed_updates`, TQueue semantics, `getUpdates`, the Client side of webhooks, the `Json*` serializer model |
| 7 | [07-webhook.md](07-webhook.md) | `setWebhook` state machine, `WebhookActor` (DNS, IP policy, TLS, proxy, connection pool, per-key ordering, retries, 410, methods in answers), persistence/restore, pause/resume for restarts |
| 8 | [08-fork-infra.md](08-fork-infra.md) | Fork subsystems (`HeapSampler`, `CpuSampler`, `BotMetrics`, `MetricsWriter`), the tdactor/tddb/tdnet semantics the server relies on, build/td-patches/Docker/CI, tests and offline bots, upstream sync procedure |

User-facing fork docs (accurate, not repeated here): [README.md](../../README.md) "Changes of this fork",
"Security", "Docker"; [METRICS.md](../../METRICS.md) (every metric); [RESTARTS.md](../../RESTARTS.md)
(restart policy and phases); [VERIFICATION.md](../../VERIFICATION.md) (proofs, experiments);
[td-patches/README.md](../../td-patches/README.md) (TDLib patch workflow).

Conventions: paths are repository-relative; TDLib paths are inside `td/` (TDLib sources with the td-patches applied are
in the `td/` submodule after CMake configuration). "(~L1234)" means a line at cbd8511, which matters most in the
20k-line `telegram-bot-api/Client.cpp`; the code is unchanged up to ce14225. "(probe)" means the claim was observed on
the Release build of cbd8511. "(unverified)" means the claim was inferred and not confirmed. Fork changes are listed
with `git diff e3e9dd8 origin/master -- <path>`.

## The system in one page

**Purpose.** One process serves the Bot API for many bots. Every bot token gets its own TDLib instance, which logs in
as that bot over MTProto. HTTP calls `/bot<token>/<method>` become TDLib requests. TDLib updates become Bot API
updates, stored in a persistent queue and handed out by `getUpdates` or POSTed to a webhook. The fork adds
Prometheus metrics with per-bot CPU and memory accounting, graceful restarts of TDLib instances to release memory, a
Bearer token on the statistics port, Docker packaging and an offline test suite.

```
  bot clients (HTTP/1.1, keep-alive)                     monitoring (Bearer token)
        |  :8081 /bot<token>[/test]/<method>                 | :8082  / (text)  /metrics (Prometheus)
        v                                                    v
  TcpListener -> HttpServer -> HttpInboundConnection     HttpServer "HttpStatsServer"
  [sched 4; socket moves to 6 if the body needs a          -> HttpStatConnection --get_stats/get_metrics--+
   temp file]  HttpReader: args, JSON, multipart                                                        |
        |                                                                                                |
        v                                                                                                v
  HttpConnection --Query (PromisedQueryPtr)--> ClientManager [sched 4]  <------------------------------+
                                               | token checks, new-bot flood control, --filter
                                               | ClientInfo{BotStatActor, BotMetrics, restart state}
                                               | restart_queries_ (fork), periodic tasks (fork)
                                               v
                       Client (one actor per token key "<token>[/test]") [sched 4]
          caches (users, chats, supergroups, messages), cmd_queue_, handlers_, parking containers,
          per-key update queues, long poll, restart state machine (fork), metrics hooks (fork)
             | send_request -> ClientActor::request          ^ TdCallback -> send_closure_later(on_result)
             v                                               |
       td::ClientActor -> Td  [sched 0 = main thread; helpers on 1 (main MTProto sessions),
                               2 (GC), 3 (file transfers, td.binlog)] <==MTProto==> Telegram DCs
             |
  Client::add_update_impl --push--> TQueue (one per process, SharedData::tqueue_) --binlog--> tqueue.binlog [sched 9]
             |                         |                          |
             | no webhook: long poll   | getUpdates (offset acks) | webhook set:
             v                         v                          v
        getUpdates answer       Client::do_get_updates      WebhookActor [sched 4] --POST--> bot's HTTPS server
                                                            HttpOutboundConnection [4, moves to 7], DNS via
                                                            GetHostByNameActor [0/8], SslCtx [10], --proxy
  webhook settings: Client::save_webhook --> webhooks_db.binlog [sched 9] --restore at start/lazy/after restart--> ClientManager

  fork subsystems: HeapSampler (malloc interposition, per-bot memory) | CpuSampler x12 (SIGPROF per thread)
                   BotMetrics/BotStatActor (per-bot counters) | MetricsWriter + ClientManagerMetrics.cpp (/metrics)
                   Watchdog + ManagerWatchdog [sched 5] (stack dump of a stuck thread)
```

Key structural facts:

* **One logic thread.** `ClientManager`, every `Client`, every `WebhookActor`, every `BotStatActor`, both
  `HttpServer`s and the in-memory HTTP parsing run on scheduler 4. All TDLib instances run on the main thread
  (scheduler 0). Every Client<->TDLib call crosses threads through actor mailboxes. Anything slow on scheduler 4
  stalls all bots.
- **Lazy bots.** A `Client` (and its TDLib instance) is created on the first request for a token, or eagerly at start
  for every bot with an entry in `webhooks_db.binlog`. It lives until `close`, `logOut`, an auth failure (after a
  linger of up to 1800 s) or server shutdown. There is no idle eviction.
* **Answers by destruction.** A `Query` travels as `PromisedQueryPtr`. Destroying it delivers the answer to the
  HTTP connection's promise. An unanswered query is answered `429 retry after 5` (reason `dropped`).
* **Updates are snapshots.** Each update is serialized to JSON when it is enqueued (from the `Client` caches) and
  stored as a `"type":{...}` fragment in the TQueue. Update ids are TQueue event ids.
* **Persistence is small.** `tqueue.binlog` (pending updates), `webhooks_db.binlog` (webhook settings and
  `allowed_updates`), one TDLib `td.binlog` per bot (auth keys, options, pts/qts) and downloaded files. Everything
  else (stats, metrics, restart state, caches) is in memory.

## Threads and schedulers

`td::ConcurrentScheduler sched(SharedData::get_thread_count() - 1 = 11, cpu_affinity)` creates schedulers 0..11: the
main thread plus 11 worker threads (probe: 12 OS threads, 13 with `--log`). It also creates an unused extra
scheduler 12. The ids are fixed in `telegram-bot-api/ClientParameters.h` `SharedData::get_*_scheduler_id()`. TDLib
derives 1-3 as "Td's scheduler + 1..3" (`td/telegram/Global.cpp`), so they must not be renumbered.

| Id | Thread | What runs there | Notes |
|---|---|---|---|
| 0 | main thread (`sched.run_main`) | main loop of `main`; **all** `td::ClientActor`/`Td` instances; `GetHostByNameActor` front; `CpuSampler` 0 | Main-loop cron work runs on the TDLib thread; wrap `send_closure` from the main loop in `sched.get_main_guard()`. Spins at about 1 kHz for the first 600 s (probe) |
| 1 | worker | TDLib database scheduler. For bots (`use_sqlite_pmc()` false) it hosts the **main MTProto sessions** (`SessionMultiProxy ...:main`, `DcAuthManager`) of every instance | From code (`NetQueryDispatcher`, `Global::get_main_session_scheduler_id`), not measured with real bots; METRICS.md calls it "their databases" |
| 2 | worker | TDLib GC scheduler = `get_file_gc_scheduler_id()`: `destroy_on_scheduler` of `Query` buffers (unlinks temp uploads), `Client` caches, deleted messages/TQueue events, `WebhookActor` maps; `rmrf` of logged-out bots; fork `malloc_trim`; TDLib DNS and file GC workers | |
| 3 | worker | TDLib slow-net scheduler: file upload/download managers and sessions, handshakes; `TdDb::open/close` (each instance's `td.binlog`) | |
| 4 | worker | `get_client_scheduler_id()`: `ClientManager`, all `Client`s, `WebhookActor`s, `BotStatActor`s, both `HttpServer`s/`TcpListener`s, every `HttpConnection`/`HttpStatConnection`, `HttpInboundConnection`s until they migrate, webhook `HttpOutboundConnection`s until they migrate | Owns every single-threaded structure: `SharedData::tqueue_`, `webhook_db_`, `query_list_`, `event_buffer_`, `BotMetrics`, the CPU context map |
| 5 | worker | `Watchdog` (main thread) and `ManagerWatchdog` (scheduler 4), both active only after 600 s | Sends `SIGRTMIN+2` to a stuck thread (stack dump) |
| 6 | worker | inbound HTTP connections whose request body went to a temp file (they stay there) | |
| 7 | worker | webhook `HttpOutboundConnection`s whose answer body went to a temp file (they stay there) | |
| 8 | worker | `NativeDnsResolver`s of the Bot API's `GetHostByNameActor` (webhook DNS) | |
| 9 | worker | `ConcurrentBinlog` of `tqueue.binlog` and `webhooks_db.binlog` | Writes within ~1 ms, no fsync per write |
| 10 | worker | webhook certificate copy/unlink, `SslCtx` creation (`run_on_scheduler`) | |
| 11 | worker | `ServerCpuStat::update` once a second | |
| 12 | none | ConcurrentScheduler's extra scheduler for foreign threads | unused |

Fork: one `CpuSampler` actor on each of 0..11 (when `--cpu-sampling-rate-hz > 0`). To add a scheduler, add a
`SharedData::get_<x>_scheduler_id()` with the next id and bump `get_thread_count()`. That count also sizes the
`CpuSampler`s and the thread metrics. Section 1 "How to extend" has the details.

## End-to-end flows

### a) An API request: `sendMessage`

1. td `TcpListener` -> `telegram-bot-api/HttpServer.h` `HttpServer::accept` -> `HttpInboundConnection`
   (`td/tdnet/td/net/HttpConnectionBase.cpp` `loop`, `HttpReader::read_next`). The socket moves to scheduler 6 if
   the body needs a temp file. Limits are in section 1.
2. `HttpConnection.cpp` `HttpConnection::handle`: splits `/bot<token>[/test]/<method>` and builds a `Query`
   (`Query.cpp` `Query::Query`). The constructor lower-cases the method in place and links the query into
   `SharedData::query_list_`. It is wrapped in `PromisedQueryPtr(PromiseDeleter(lambda -> on_query_finished))` and
   sent with `send_closure(ClientManager::send)`.
3. `ClientManager.cpp` `ClientManager::send` (~L73): checks `close_flag_`, the token syntax (401) and `--filter`
   (421). If the token key is unknown it takes the new-bot path (flow e). During a restart it may hold the query
   (flow g). Then `send_closure(Client::send)`.
4. `Client.cpp` `Client::send` -> `do_send` (~L8999): sets the metric method id and `set_stat_actor` (a `Request`
   event). It applies the server flood limits (non-local, more than 60 s after start). Then `cmd_queue_` -> `loop`,
   which drains only once the bot is authorized or closing.
5. `Client::on_cmd` (~L14140): looks the method up in `methods_` and applies the upload throttle, then calls
   `process_send_message_query` (~L14386). That function does a 310-in-flight-per-chat check,
   `get_input_message_text` and then `do_send_message` (~L17762).
6. `do_send_message`: parses the common parameters and `reply_markup`, then runs
   `resolve_reply_markup_bot_usernames` -> `check_reply_parameters` -> `check_message_topic` -> `check_chat(Write)`
   -> `check_chat_access`. These answer from the caches or ask TDLib through a `TdOnCheck*Callback`.
7. `on_success`: `yet_unsent_message_count_[chat]++`, then `send_request(td_api::sendMessage,
   TdOnSendMessageCallback)` -> `handlers_.create` -> `send_closure(td_client_, &td::ClientActor::request, id, f)`,
   which crosses to scheduler 0.
8. TDLib `td/telegram/Requests.cpp` `Requests::on_request(sendMessage)` -> `MessagesManager::send_message` returns
   the temporary message (`Td::send_result`). `TdCallback::on_result` (defined in `Client::start_up`) calls
   `send_closure_later(Client::on_result)`.
9. `Client::on_result` (~L10313) -> `TdOnSendMessageCallback::on_result` (~L6952): `get_send_message_query_id`
   parks the query in `pending_send_message_queries_`, and `on_sent_message` registers `yet_unsent_messages_`.
10. After the network round trip (main session, scheduler 1), `updateMessageSendSucceeded` (id 0) arrives at
    `Client::on_update` -> `on_message_send_succeeded` (~L14052). It calls `add_message` and
    `extract_yet_unsent_message_query_id`, then `answer_query(JsonMessage(...))`.
11. `Query::set_ok` -> `send_response_stat` -> `BotStatActor` `Response` -> fork `BotMetrics::on_response`. Then
    `query.reset()` -> `PromiseDeleter` -> `HttpConnection::on_query_finished` -> `send_response` (always JSON,
    `Connection: keep-alive`) -> `write_ok`. `~Query` frees the buffers and temp uploads on scheduler 2.

Section 3 3.6 has the full table. For uploads the `Query`, and with it the temp file, stays alive until TDLib reports
the send result.

### b) An incoming message delivered through `getUpdates`

1. TDLib receives the message on its main session (scheduler 1). `Td` (scheduler 0) emits `updateNewChat`/`updateUser`
   (always before the objects that reference them) and then `updateNewMessage`, all through `TdCallback` ->
   `send_closure_later(Client::on_result(0, update))`.
2. `Client::on_update` (~L9891): updates that arrive before authorization are buffered in `pending_updates_`. The
   cache updates fill `users_`, `chats_`, and so on. `updateNewMessage` -> `add_new_message` (~L18858; skips
   messages that have a `sending_state_`) -> `create_message` -> `new_message_queues_[chat_id]` ->
   `process_new_message_queue(chat, 0)` (~L19781).
3. The per-chat FIFO runs one async step at a time. State 0 fetches a missing replied message (`getRepliedMessage`).
   State 1 fetches missing sticker-set names (`get_sticker_set_names`). State 2 runs `add_message` and then
   `need_skip_update_message`, which drops old, outgoing or unrepresentable messages.
4. `add_message_update` -> `add_update(UpdateType::Message, JsonMessage, timeout = date + 86400 - now,
   webhook_queue_id = chat_id)` -> `add_update_impl` (~L18809):
   * `allowed_update_types_` mask check;
   * `BotStatActor` `Update` event;
   * serialization to `"message":{...}`;
   * `TQueue::push(tqueue_id_, data, expires_at, extra)` inside `HeapSampler::PartGuard(Updates)`. The binlog write
     goes through scheduler 9.

   With no webhook it then calls `long_poll_wakeup(false)`.
5. A parked `getUpdates` (`long_poll_query_`) is woken through `long_poll_slot_` -> `Client::raw_event` ->
   `long_poll_wakeup(true)` -> `do_get_updates` (~L18009). That calls `TQueue::get(from = offset,
   forget_previous = true)` and answers `JsonUpdates` (`{"update_id":id,\n<fragment>}`, at most about 4 MiB).
6. The next `getUpdates` with `offset = last + 1` is the acknowledgement: older events are deleted. A negative offset
   keeps only the newest `-offset` updates.

### c) The same update delivered through a webhook

1. Setup: `setWebhook` -> `Client::process_set_webhook_query` (~L17357). If a webhook exists, it closes the old
   `WebhookActor` first, so a failing new URL leaves the bot without a webhook. Then `do_set_webhook` (validation;
   the certificate is copied on scheduler 10) and `finish_set_webhook` create a `WebhookActor` (scheduler 4).
   `webhook_verified`, which fires as soon as a non-blocking connect starts, answers "Webhook was set" and calls
   `save_webhook` -> `webhooks_db.binlog`.
2. Steps b1-b4 are unchanged, except that `add_update_impl` calls `send_closure(webhook_id_, &WebhookActor::update)`.
3. `WebhookActor::loop` -> `load_updates`: `TQueue::get(tqueue_offset_, forget_previous = false)`. Updates are
   grouped by `extra` (= `webhook_queue_id`; 0 means a unique, unordered key) into `queue_updates_`, with at most
   `2 * max_connections` keys.
4. `create_new_connections` (DNS via `GetHostByNameActor`, IP policy, `SslCtx`, optional `--proxy` CONNECT) ->
   `send_updates`/`send_update`: `POST <path>` with `X-Telegram-Bot-Api-Secret-Token` and the `JsonUpdate` body.
   Each key has at most one update in flight.
5. `WebhookActor::handle(response)`:
   * **2xx**: a `method` in the answer becomes a fire-and-forget `Query` sent to `Client::send`, bypassing
     `ClientManager`. Then `on_update_ok` -> `drop_event` -> `TQueue::forget`.
   * **Other codes**: `on_update_error` retries with `Retry-After`, or with a backoff of 0, 2, 4, ... seconds up to
     60-120 s, until the update's `expires_at`.
   * **23 h of 410**: the webhook is deleted.
6. `getWebhookInfo` reports `last_error_message`. Delivery is at least once: in-flight updates are re-sent after any
   close except a graceful restart, which pauses the webhook first.

### d) `getFile` and file download

1. `ClientManager::send` -> `Client::on_cmd` -> `process_get_file_query` (~L17437) -> `check_remote_file_id`
   (`getRemoteFile`) -> `do_get_file` (~L17445). Without `--local`, a size above 20 MiB answers
   `400 file is too big`.
2. The query is parked in `file_download_listeners_[file_id]`, then `send_request(downloadFile(file_id, 1, 0, 0,
   false), TdOnDownloadFileCallback)` (~L7691). TDLib downloads on scheduler 3 into
   `<files-dir>/<token>[:T]/<file type>/`.
3. `updateFile` -> `Client::on_update_file` (~L9739). Without `--local`, more than 20 MiB downloaded leads to
   `cancelDownloadFile` and a 400. A completed download calls `on_file_download`, which answers `JsonFile` and
   records fork download metrics. `json_store_file` (~L18369) writes `file_path` relative to `files_dir_` (only up to
   20 MiB) or, in `--local`, as an absolute path.
4. This server does **not** serve `/file/bot<token>/<path>` (404 in `HttpConnection::handle`). Without `--local`, an
   external web server must map that URL to `<files-dir>/<token>/` (unverified convention). In `--local` the client
   reads the absolute path itself. Uploads are the reverse path: multipart -> temp file -> `inputFileLocal(temp
   path)`, or `file://` in `--local` (section 3 3.7).

### e) A new bot token arrives: creation and authorization

1. `ClientManager::send`, `id_it == token_to_id_.end()` branch:
   * method `close` -> `400 the bot has already been closed`;
   * per-IP flood control (`Query::get_peer_ip_address`; `X-Real-IP` is trusted for reserved peers and for **all**
     IPv6) at 20/min and 600/h;
   * global flood control at 1000/min and 10000/h, only after 600 s and never with `--local`;
   * `clients_.create(ClientInfo(BotStatActor, token key, tqueue_id = user_id + (test_dc << 54), raw token,
     is_test_dc, first_start_time))`;
   * `create_client_actor` (~L183) -> `td::create_actor<Client>("Client/<token key>", actor_shared(this, id), ...)`;
   * if `webhooks_db` has an entry and the method is not set/deleteWebhook, an internal restore `setWebhook` query
     is sent first;
   * the triggering query is forwarded.
2. `Client::Client` runs `init_methods` once per process. `Client::start_up` (~L8901) re-validates the token
   (base64url, at least 24 characters; otherwise `logging_out_` + `finish_closing`, so 401s and a linger of up to
   1800 s). It then creates its `td::ActorContext` with `set_tag("<bot id>.<instance number>")` (fork: the number of
   the TDLib instance of the bot from `BotMetrics::add_instance`) and registers it for CPU/memory accounting.
   It computes `dir_ = <dir>/<token>[:T]/` (`~` replaces `:` without colon support) and creates `td::ClientActor` on
   scheduler 0.
3. `on_update_authorization_state` (~L9766):
   * `WaitTdlibParameters`: `setOption`s (including the fork's `message_unload_delay`) and `setTdlibParameters` (no
     SQLite databases);
   * TDLib opens `td.binlog` on scheduler 3;
   * `WaitPhoneNumber`: `checkAuthenticationBotToken`;
   * `Ready`: `getMe` if the bot's user is not cached, then `was_authorized_ = true`.
4. After that, `send_event(parent_, Event::raw(this))` -> `ClientManager::raw_event` (`active_client_count_`, fork
   `was_authorized_`). The shared unix time is published and `pending_updates_` is replayed. Fork:
   `update_tdlib_statistics`. Finally `loop()` drains `cmd_queue_`, which holds the requests that arrived meanwhile.
5. A failure (401, revoked token) -> `log_out` -> `logOut` -> the `Client` lingers and answers closing errors. This
   acts as a negative cache, so a bad token does not create a TDLib instance per request.

### f) `logOut` / `close` and server shutdown

* **`close`** (`Client::on_cmd`, authorized bot): `429 CloseFlood` within 10 minutes of the bot's first start, but
  only for bots first started more than 10 minutes after the server. Otherwise `need_close_ = true` and
  `td_api::close`. TDLib then goes `Closing` (`closing_`, `Event::raw(nullptr)`), `Td::clear` answers pending
  requests `500 request aborted`, and `authorizationStateClosed` follows. `Client::on_closed` (~L10332):
  * `td_client_.reset()`;
  * `webhook_id_.reset()` (the DB entry is kept);
  * every parked query is failed with `fail_query_closing`;
  * `finish_closing` -> `stop()` -> `~Client` (caches freed on scheduler 2) -> `ClientManager::hangup_shared`
    (~L960) erases `ClientInfo`.

  The TDLib directory is kept.
* **`logOut`**: `clear_tqueue_ = true`, then `td_api::logOut`. In `on_closed` it erases the `webhooks_db` entry and
  runs `rmrf` of `dir_` and `files_dir_` on scheduler 2. `finish_closing` clears the TQueue, and the `Client` lingers
  (1 s if it was authorized more than 30 min ago, else 1800 s) answering `400 Logged out`. Then `timeout_expired` ->
  `stop()` -> `hangup_shared`.
* **Server shutdown**:
  1. SIGINT/SIGTERM/SIGQUIT -> main loop: `watchdog_id.reset()`, `ClientManager::close(promise)`.
  2. `ClientManager::close` (~L53) sets `close_flag_` (new requests now get 429/5, `/` answers `Closing`, `/metrics`
     closes the socket without a response), calls `dump_statistics` and `Client::close` for every bot (this also
     cancels running restarts).
  3. The last `hangup_shared` calls `close_db` (TQueue and webhook binlogs close on scheduler 9), then `finish_close`
     resolves the promise.
  4. The main loop logs "FINISH ENGINE", waits up to 1 s for `NetQueryStats` references, then `sched.finish()`.

  A second signal calls `_Exit(0)`.

### g) Graceful TDLib restart (fork; policy in RESTARTS.md)

1. `ClientManager::run_periodic_tasks` (1 s `SleepActor` tick) -> `check_restarts` (~L288). It runs one restart at a
   time and respects the cooldown. Candidate order: `?restart=` request, RSS memory limit (heaviest bot), per-bot
   memory limit, scheduled uptime. Then `start_restart` sets `ClientInfo` to `Pausing` and calls
   `Client::restart(drain_timeout, P1)`.
2. `Client::restart` (~L8647): `Pausing`, `WebhookActor::pause`, and a parked long poll is answered at once. While the
   state is `Pausing`, `ClientManager::send` queues only `getUpdates`. A 50 ms poll waits for
   `can_finish_restart_pause` (no long poll, no setWebhook, webhook paused, no active requests). Then `Paused` and P1
   ok.
3. `ClientManager::on_restart_paused` sets `Draining`: all requests are queued in `restart_queries_` (at most 10000,
   then 429/1). It calls `Client::continue_restart(P2)`.
4. `Client` `Draining` waits for `can_close_for_restart`: empty `cmd_queue_`, `handlers_`, `pending_updates_`,
   pending sends and stories, downloads, bot-username resolves, all five `new_*_queues_`. Then `GoingOffline`
   (`setNetworkType(None)`, 5 s), `Offline` (0.5 s) and a re-check, then `Closing`: P2 ok, `need_close_` and
   `td_api::close`. TDLib saves pts/qts into `td.binlog`.
5. `stop()` -> `ClientManager::hangup_shared` -> `finish_restart` (~L464): `None`, then `create_client_actor(id)` with
   the same `ClientInfo`, `BotMetrics` and stats, a webhook restore query, `send_delayed` of all held queries in FIFO
   order (no flood checks), and `malloc_trim` 10 s later. The new instance logs in from the same `td.binlog` without a
   new login and continues the update state.
6. Cancellation (drain deadline, webhook change, close/logout, network-off failure) -> `Client::cancel_restart`
   (resume the webhook, network back on, P error) -> `ClientManager::cancel_restart`: back to `None`, retry backoff
   300 s x min(failures, 12), held queries sent to the old `Client`.
7. Hot handover (`--tdlib-restart-hot-handover`, every restart of every bot): `start_restart` first calls
   `Client::prepare_restart` (state `Preparing`, nothing held; `HandoverDedup` starts; with session continuation and
   `session_count >= 2` the key step is skipped, because the next instance continues the main session `#0`; without
   it TDLib prepares the temporary key of the next instance; the restart is cancelled if an option of the TDLib patches
   wasn't set at the start or, with session continuation, `session_count` wasn't received). Pausing doesn't wait for
   active requests; with session continuation it excludes `#0` and starts the relay of pushes and ends on the facts
   `#0` idle and the clean point of the relay. Draining becomes a cut of at most 2 s without a quiet wait: network
   off, the retirement options of td-patch 0003, the release of `#0`, a binlog barrier, the copy of `td.binlog` to the
   other slot and the pointer `<dir>/<token>/db` as the commit. Then `ClientManager` keeps the old `Client` as
   `old_client_` and creates the new one at once; the old one finishes its requests and is closed with its network on
   by its gate, by facts (`Client::check_retired_close`, RESTARTS.md "Phases"). Sections 2, 4 and 6.

## Data on disk

| Path | Content / format | Written by | Removed by |
|---|---|---|---|
| `<dir>/<token>/db`, `<dir>/<token>/1/td.binlog` (fork) | The slot of the TDLib database after hot handovers: `db` contains `0` or `1`; slot 0 is `<dir>/<token>/td.binlog` | `Client::on_restart_database_saved` (copy and pointer on scheduler 10) | `logOut` (rmrf of the bot directory) |
| `<dir>/tqueue.binlog` (mode 0600) | `td::Binlog` of `TQueueLogEvent` 2314/2315: `queue_id` = tqueue_id, `event_id`, `expires_at`, `data` = `"type":{...}` fragment, [`extra`]. Replayed synchronously in `ClientManager::start_up` **before** the API port opens. Write-locked: a second server on the same `--dir` aborts | `Client::add_update_impl` (`TQueue::push`); `forget`/`get(forget_previous)`/`clear` by consumers, logOut and `drop_pending_updates`; `ClientManager::timeout_expired` GC (after 600 s) | TQueue pop/GC; the last event of a queue stays as a tombstone so ids continue across restarts |
| `<dir>/webhooks_db.binlog` (mode 0600) | `BinlogKeyValue<ConcurrentBinlog>`; key `<token>` or `<token>:T`; value `[cert/]#maxc<N>/[#ip<ip>/][#fix_ip/][#secret<s>/][#allow<uint64 mask>/]<url>` (sequential parser; URL-less entries store `allowed_updates` of polling bots). Contains secrets; erased values stay in the file until compaction | `Client::save_webhook` (verification, IP change, allowed_updates change) | `Client::on_webhook_closed` (delete/replace/failure), `on_closed` on logOut, `ClientManager::start_up` "DROP WEBHOOK" for tokens outside `--filter` (**permanent**); a local->non-local switch deletes HTTP webhooks at the first start |
| `<dir>/<token>[:T]/` (`~` for `:` if needed) | TDLib database: only `td.binlog` (`td_test.binlog` for the test DC): auth keys, `my_id`, TDLib options incl. `xallowed_update_types` and `message_unload_delay`, pts/qts; no SQLite (a stale `db.sqlite` is deleted). Plus `cert.pem` of a custom webhook certificate | TDLib (scheduler 3); `cert.pem` copied on scheduler 10 by `do_set_webhook` | `rmrf` on logOut (scheduler 2); `cert.pem` unlinked when the webhook closes |
| `<files-dir>/<token>[:T]/<file type>/`, `temp/` (`--files-dir` defaults to `--dir`) | files downloaded/uploaded by TDLib (`store_all_files_in_files_directory`); `getFile.file_path` is relative to `<files-dir>/<token>[:T]/` | TDLib | `rmrf` on logOut |
| `<temp-dir>/tdlib-server-tmpXXXXXX/<clean name>` (`--temp-dir`, else `$TMPDIR`/`P_tmpdir`; mode 0640) | request uploads and non-JSON webhook answer bodies | td `HttpReader` | `HttpFile::~HttpFile` when the `Query`/response is destroyed (scheduler 2); left behind by a crash |
| `--log` file and `<log>.old` | log (stderr is `dup2`'d into it, so crash dumps land there); rotated at `--log-max-file-size` | `AsyncFileLog` writer thread | rotation |
| `--dir`, `--files-dir` probe files | `mkstemp`/`mkdtemp("1:a")` tests at start | `main` | `main` |

Not persisted: `ClientInfo`, `BotMetrics`, stats windows, restart state, `Client` caches, `WebhookActor` schedule and
last errors, queries in flight. Pending updates survive in the TQueue. Updates still in `new_*_queues_` at a crash
are lost unless TDLib re-delivers them (unverified).

## Configuration surface

Everything is parsed in `telegram-bot-api/telegram-bot-api.cpp` `telegram_bot_api::main` (`td::OptionParser`; checks
in `options.add_check`; any error prints the usage and exits with 1). It is stored in `ClientParameters`
(`telegram-bot-api/ClientParameters.h`) or in locals of `main`. `parameters` is **moved** into `ClientManager` at
creation and is read-only afterwards (`shared_ptr<const ClientParameters>`, `parameters_->` in `ClientManager`,
`Client` and `WebhookActor`).

| Option | Stored in / used by | Notes |
|---|---|---|
| `--api-id`, `--api-hash` (env `TELEGRAM_API_ID`, `TELEGRAM_API_HASH`) | `api_id_`, `api_hash_` -> `Client` `setTdlibParameters` | required |
| `--local` | `local_mode_` -> `Client` (limits, `file://`, `file_path`), `ClientManager` (global flood off), `WebhookActor` (HTTP, any port or IP) | |
| `-p/--http-port` (8081), `--http-ip-address` | locals -> API `HttpServer` | ports are not validated (an invalid or busy port retries every 5 s silently; `SO_REUSEPORT`) |
| `-s/--http-stat-port`, `--http-stat-ip-address`, `--http-stat-token` (fork; env `TELEGRAM_HTTP_STAT_TOKEN`) | locals -> `HttpStatConnection(token)` | empty token = every request denied; >= 16 printable chars |
| `-d/--dir`, `-f/--files-dir`, `-t/--temp-dir` | `working_directory_`, `files_directory_`; `td::set_temporary_dir` (process-global) | `--dir`/`--files-dir` must exist |
| `--filter=<rem>/<mod>` | `ClientManager::TokenRange` | erases webhooks outside the range |
| `--max-webhook-connections` | `default_max_webhook_connections_` (40, or 100 with `--local`) | clamped to 100 without `--local` |
| `--proxy` | `webhook_proxy_ip_address_` -> `WebhookActor` | resolved once, plain CONNECT |
| `--message-unload-delay-seconds` (fork) | `message_unload_delay_` -> TDLib option in `on_update_authorization_state` | 60..86400 or 0 |
| `--tdlib-restart-{interval,memory-limit-mib,bot-memory-limit-mib,min-uptime-seconds,drain-timeout-seconds,cooldown-seconds}`, `--malloc-trim` (fork) | `tdlib_restart_*_`, `malloc_trim_` -> `ClientManager::check_restarts`, `Client::restart` | units converted in `main`; bot memory limit forced to 0 without memory accounting |
| `--cpu-sampling-rate-hz` (100), `--memory-sampling-interval-kib` (64) (fork) | `cpu_sampling_rate_`, `memory_sampling_interval_`; `HeapSampler::set_sampling_interval` before threads start | 0 disables |
| `-l/--log`, `--log-max-file-size`, `-v/--verbosity`, `--memory-verbosity` (3) | logging locals | INFO is formatted into the 1 MiB memory log by default; it contains tokens and arguments |
| `-u/--username`, `-g/--groupname`, `-c/--max-connections`, `--cpu-affinity`, `--main-thread-affinity` | `change_user`, `RLIMIT_NOFILE`, `ConcurrentScheduler` / main thread | |
| `-h/--help`, `--version` (`version_` = "10.3") | | |

Environment: the three variables above are read with `std::getenv` **before** option parsing, so options override
them. `TELEGRAM_BOT_API_MEMORY_AUDIT` is read by `HeapSampler` (test only). The `Dockerfile` sets
`TELEGRAM_DIR=/var/lib/telegram-bot-api`, `TELEGRAM_TEMP_DIR=/tmp/telegram-bot-api`, `TELEGRAM_HTTP_PORT=8081` and
`TELEGRAM_HTTP_STAT_PORT=8082`. `docker/entrypoint.sh` maps **every** other `TELEGRAM_<NAME>` to `--<name>`
(lower-case, `_` -> `-`; `true` -> flag, `false`/empty -> omitted) and skips `TELEGRAM_API_ID`, `TELEGRAM_API_HASH`,
`TELEGRAM_HTTP_STAT_TOKEN` and `TELEGRAM_BOT_API_*`. Container arguments come last and win. A stray `TELEGRAM_*`
variable stops the server with the usage text. Runtime knobs: the stat page `?v=N[&tag=T]` (verbosity), `?restart=`
(fork), and signals `SIGRTMIN+0`/`+1`/`+2`, `SIGUSR1`/`SIGUSR2` (section 1). `test/test_docs.py` checks that every
documented `--option` and `TELEGRAM_X` exists in `telegram-bot-api.cpp`.

## Recipes for common modifications

Each recipe lists the places in order. The linked section recipes have the details.

### New Bot API method (sections 5 R1, 3 A/B, 4 G)

1. TDLib: find the function and result types in `td/td/generate/scheme/td_api.tl`. Check that
   `td/td/telegram/Requests.cpp` `Requests::on_request` does not start with `CHECK_IS_USER()`. A missing capability
   means a td-patch first (section 8 R5).
2. `telegram-bot-api/Client.h`: declare `td::Status process_<name>_query(PromisedQueryPtr &query);` (~L931-L1113).
3. `Client.cpp` `Client::init_methods` (~L228): `methods_.emplace("<lowercase name>", &Client::process_<name>_query);`.
   Keep it above the fork's metric-id block at the end of the function. The metric label then appears automatically.
4. Implement the handler next to related ones:
   * Parse everything synchronously (`query->arg`, `get_integer_arg`, `to_bool`, `get_user_id`, parsers of 5.3,
     `json_decode` at most once per argument). Return `td::Status::Error(400, "...")` while `query` is untouched.
   * Resolve entities with `check_chat`/`check_message`/`check_user`/`check_business_connection*` and the right
     `AccessRights`.
   * Finish with a pattern:
     - P2: `send_request(make_object<td_api::f>(...), td::make_unique<TdOnOkQueryCallback>(std::move(query)))`;
     - P3: a new `TdOn<X>Callback` (forward-declared in Client.h ~L335-L397, defined in Client.cpp ~L6796-L8640)
       plus a `Json<X>` (forward-declared ~L147-L333, defined ~L484-L6795);
     - P1: `do_send_message(content, std::move(query))`.
   * Return `td::Status::OK()` after the query was moved.
5. `reply_markup` with an inline keyboard: call `get_reply_markup(query.get(), bot_user_ids_)` and
   `resolve_reply_markup_bot_usernames` in the same synchronous turn.
6. New place that parks queries: drain it in `Client::on_closed` with `fail_query_closing`, add `empty()` to
   `Client::can_close_for_restart` and optionally a `CacheStats` field.
7. `Client::is_local_method` only if the method must bypass server flood control. Every method not named `get*`
   (except set/deleteWebhook, close, logOut) can also be called from a webhook answer (`WebhookActor::handle`).
   Extend the filter there if it must not be.
8. Test offline (fake-auth bot; validation and metrics only): section 8 R6. Methods need no METRICS.md change.

### New field in an existing object (sections 6 R2/R3/R4, 4 A)

* Field of a TDLib object the serializer already points to: `Client::Json<Xxx>::store`. Follow the conventions:
  * omit default values;
  * `td::JsonBool`/`td::JsonTrue` for booleans (a plain `bool` does not compile);
  * `td::to_string` for 64-bit ids;
  * `check_utf8` + `JsonRawString` for bytes.
* Message-level field: `MessageInfo` (Client.h ~L1336), `create_message` (~L19995), the merge in `add_message`
  (~L19974; set `is_content_changed` if an `edited_message` must follow), and emit it in `JsonMessage::store`
  (~L4807-L5494).
* User/chat field: `UserInfo`/`ChatInfo`/`SupergroupInfo`/`GroupInfo` in Client.h, filled in `add_user`/`add_supergroup`
  or the `update*FullInfo`/`updateNewChat`/`updateChat*` cases of `on_update`, emitted in `JsonUser`/`JsonChat`
  (`is_full_` = getChat). Full-info fields are present only after TDLib loaded the full info. Never evict caches.
* New `MessageContent` constructor (with every TDLib bump): the `JsonMessage::store` switch (`UNREACHABLE` crashes
  otherwise), `need_skip_update_message`, `get_same_chat_reply_to_message_id`,
  `get_message_content_sticker_set_ids`, `JsonExternalReplyInfo`.

### New update type (sections 6 R1, 4 B, 7 F)

1. `Client.h` `enum class UpdateType`: append right before `Size`. Never reorder or remove values: the bit positions
   are persisted in `xallowed_update_types` and in `#allow`. `Size` must stay < 64. **Merge hazard**: upstream 10.5
   uses 29 (`WidgetQuery`) and 30 (`SharedWidgetQuery`), so merge upstream first or reserve those values.
2. `Client::get_update_type_name`: add a `case` (`default: UNREACHABLE()`). Subtract the bit in
   `DEFAULT_ALLOWED_UPDATE_TYPES` if the type must be opt-in. Exclude it in `JsonUpdateTypes` if it is internal. Bots
   with an explicit stored mask will not get the new type until they send `allowed_updates` again.
3. `Client.h`: `class JsonFoo;` and `void add_update_foo(...)`. `Client.cpp`: define `JsonFoo`, add an `on_update`
   case (~L10216-L10296) and the producer (~L18911-L19248) calling `add_update(UpdateType::Foo, JsonFoo(...),
   timeout > 0, key + (static_cast<int64>(K) << 33))`.
4. Ordering key `K` (harmonized advice): the code uses 1..15 (12 twice) and upstream adds 16. Pick a fork-only `K` of
   40 or more and below 2^27, because `WebhookActor` numbers unordered keys from `1 << 60`. Use 0 for "no ordering".
   For dated updates, skip when `date + 86400 - now <= 0`.
5. If serialization needs data that may be missing (a message, sticker-set names, an uncached chat), use a keyed
   queue (copy `NewGuestQueryQueue`), add it to `can_close_for_restart` and `get_cache_stats`, and drain it in
   `on_closed`. Metrics (`tgbotapi_bot_updates_total{type=...}`), `allowed_updates` and webhook delivery need no
   change.

### New command-line option with env var and Docker support (sections 1 "How to extend", 2 C, 8 R3)

1. `ClientParameters.h`: a field with a default. The name ends with its unit (`-seconds`, `-mib`, `-kib`, `-hz`;
   README rule).
2. `telegram-bot-api.cpp` `main`:
   * for an env fallback, `std::getenv` before `options.add_*` (pattern of `TELEGRAM_HTTP_STAT_TOKEN`);
   * `options.add_checked_option(..., td::OptionParser::parse_integer(local))` or `add_option` for flags/strings;
   * a range check in `options.add_check`;
   * convert and assign `parameters->x` **before** `create_actor_unsafe<ClientManager>`, which moves it;
   * initialise the local from `parameters->` so that `--help` shows the real default.
3. Read it via `parameters_->x`. A per-TDLib-instance setting is a `setOption` in the `WaitTdlibParameters` branch
   of `Client::on_update_authorization_state`. Send an empty value when the option is unset if TDLib persists it,
   as for `message_unload_delay`. It takes effect at the next TDLib start of each bot.
4. Docker: automatic as `TELEGRAM_<NAME>` (flags via `=true`). A secret: read it with `getenv` in `main`, add it to
   the skip list in `docker/entrypoint.sh` and to `test/test_docker.py` `test_entrypoint`, and if the env name has no
   option of the same name, to the exceptions in `test/test_docs.py`.
5. Docs and tests: the README option table ("Changes of this fork") and negative cases in
   `test/restart/restart_test.py` `scenario_options`.

### New metric (sections 8 R1/R2, 2 A, 3 D, 7 G)

* Per-bot: state and `on_<event>()` in `BotMetrics.h`. In `BotMetrics.cpp`, `declare_metrics`: put the literal name
  right after `declare(` (the `test_docs.py` regex), counters end in `_total` and nothing else does. Emit in
  `write_metrics` with the `bot_label` first. Call it **on scheduler 4** only.
* Server-level: state in `ClientManager.h` (or an atomic in `SharedData` if it is written elsewhere);
  `ClientManagerMetrics.cpp` `declare_metrics` + `add_server_metrics`.
* New reject reason or fail reason label: `RejectReason` + `REJECT_REASON_NAMES`, or `QueryFailReason` (BotMetrics.h)
  + `FAIL_REASON_NAMES` (`static_assert`s on the counts).
* Always: `METRICS.md` (exact set equality with declared names is tested; label values are not) and an assertion in
  `scenario_metrics`.
* Hazards: `MetricsWriter::add` on an undeclared family aborts the process at scrape time. Families without samples
  are omitted. No tokens in labels (`check_metrics_page`). Per-bot families exist only for authorized bots.

### New stat page field (section 2 B/D)

* Per bot: in `ClientManager::get_stats` (~L553) add `sb << "name\t" << value << '\n'` to the per-bot loop. Take
  the data from `Client::get_bot_info` (add a field to `ServerBotInfo` in `Stats.h`) or from
  `ClientInfo`/`BotMetrics` if it must survive restarts.
* Server: the server block, which is printed only without `?id=`.
* Keep it short (16 KiB cap, top 50 bots, silent truncation) and keep the existing keys:
  `restart_test.py` parses `tdlib_restart_count`, `tdlib_failed_restart_count`, `tdlib_restart_requested` and
  `bot_count`.
* New admin action: parse it in the `args` loop and print a result line before `DURATION`. New endpoint: a branch in
  `HttpStatConnection::handle` after `is_authorized` and a new `ClientManager` method with `Promise<BufferSlice>`.
  Map errors to a real response, because `write_error` sends none. Note GET side effects in README "Security".

### New test scenario (section 8 R6)

`test/restart/restart_test.py`: write `def scenario_<name>():`:

* `with TestServer('<unique name>', [args], update_count, second_bot=..., expected_errors=[...]) as server:`;
* drive it with `server.api(...)`, `stats()`, `metrics()`, `request_restart()`, `wait_for`, `Hook` (a local
  webhook) and `Load`;
* finish with `server.check_request_metrics()`;
* append the name to `SCENARIOS`.

Offline bots are made by `restart-test-fake-auth` (TDLib's built-in service bot ids). Only cache-hit and validation
paths complete; network-bound requests hang until the client times out. `testlib.Server` always runs `--local`. Any
`[ 0]`/`[ 1]` log line fails the scenario unless it is listed in `expected_errors`. Run one scenario with
`python3 test/restart/restart_test.py <build> <name>`, or everything with `test/run_all.sh <build>`.

### Syncing with upstream (section 8 R8, 8.10)

1. `git switch -c sync/... origin/master && git merge upstream/master`. One textual conflict:
   `Client::fail_query_flood_limit_exceeded`. Keep the upstream plain-lambda `SleepActor` with the fork's
   `QueryFailReason::ServerFlood`.
2. Port the two fork-only sites that auto-merge but will not compile with TDLib 1.8.71 (`SimpleAction`):
   `ClientManager::schedule_periodic_tasks` (`SleepActor`) and the `malloc_trim` `run_on_scheduler` lambda in
   `run_periodic_tasks`. Then grep `SleepActor|run_on_scheduler|register_at_finish|PromiseCreator::lambda`.
3. Restore the fork's additions in hand-merged areas: `rejected_queries_` increments in the rewritten new-bot IP block
   of `ClientManager::send`, `QueryFailReason` arguments, metric hooks, and the `can_close_for_restart`/`get_cache_stats`
   lists for every new upstream queue (upstream widget queries bypass `new_*_queues_`; unverified impact).
4. TDLib: `git -C td checkout .`, `git submodule update --init` (-> f10611ee). Rebase
   `td-patches/0001-memory-object-counts.patch` with default-fuzz `patch` and fix `AudiosManager.h` by hand (never
   `-F3`). Regenerate the patch as described in td-patches/README.md, revert, and re-run cmake ("Applied ...").
   `td-patches/0002-container-retired-slots.patch` applies unchanged (`Container.h` is the same in 1.8.71).
5. `version_` and the CMake `project(VERSION)` come with the upstream merge: check that both changed and agree (the
   Release workflow refuses a mismatch). Build all five targets, then run `test/run_all.sh`, `docker build` and
   `test/test_docker.py --image`. CI runs no tests and builds nothing on push; after the merge, "Run workflow" of
   `.github/workflows/docker.yml` on `master` releases it (`v10.5.1` after a merge of Bot API 10.5).

## Fork vs upstream: boundaries and merge hotspots

**Fork-only files** (no upstream counterpart, 47 files changed in total, +9802/-40):
* `telegram-bot-api/BotMetrics.*`, `ClientManagerMetrics.cpp`, `CpuSampler.*`, `HeapSampler.*` (1633 lines),
  `MetricsWriter.*`;
* `td-patches/`, `Dockerfile`, `docker/entrypoint.sh`, `.dockerignore`, `.github/workflows/docker.yml`;
* all of `test/`;
* `METRICS.md`, `RESTARTS.md`, `VERIFICATION.md`.

**Fork code woven into upstream files** (where a merge can conflict, or merge silently but wrong):

| Upstream file | Fork additions | Watch when merging |
|---|---|---|
| `telegram-bot-api.cpp` (+150) | options, checks and unit conversions; `HeapSampler::set_sampling_interval` before the scheduler; stat token; NetQueryStats wait at exit | option block textual conflicts; `version_`; main-loop `run_on_scheduler` lambda (upstream already converted) |
| `ClientParameters.h` (+19) | restart/sampling/unload fields | new upstream fields |
| `HttpConnection.*`, `HttpStatConnection.*` | `token_`/`method_` + `hangup` -> `on_query_abandoned`; Bearer auth, `/metrics` routing | low (upstream did not touch them) |
| `Query.*`, `Stats.h` | `stat_method_id_`, `fail_reason_`, `Dropped`; `ServerBotStat::Response` fork fields (aggregate-initialized in `Query::send_response_stat`), `BotStatActor::metrics_` | any change to `Response` |
| `ClientManager.{h,cpp}` (+418/+137) | `ClientInfo` constructor and fields, `create_client_actor`, the restart family (`check_restarts` .. `fail_restart_queries`, routing branch in `send`, `Closing` branch in `hangup_shared`), periodic tasks, `rejected_queries_`, `?restart=` and restart lines on the stats page | upstream rewrote the new-bot IP block (`5de5374` `get_ip_address`, `8370821` `ExpiringFlatHashMap`, which needs the new TDLib); the two `SimpleAction` sites; the `Client` constructor signature |
| `Client.h` (+112) / `Client.cpp` (+466) | constructor args (`metrics`, `first_start_time`); `send`/`send_delayed`/`do_send`; restart state machine (`restart` .. `cancel_restart`, `can_close_for_restart`); `TdCallback::check_context`, `on_tdlib_context`; `message_unload_delay`; metric hooks in `get_input_file`, `do_get_file`, `on_file_download`, `add_update_impl` (+`PartGuard`), `do_get_updates`; `init_methods` stat ids; `get_cache_stats`; `QueryFailReason` at every 429/closing path; `first_start_time_` in the `close` flood check | `init_methods` (keep the stat-id block last); `UpdateType` tail (bits 29/30 taken upstream); `on_update` head and update cases; `on_update_authorization_state`; `SleepActor`/`run_on_scheduler` bodies in `fail_query_flood_limit_exceeded`, `on_cmd`, `on_closed`, `webhook_closed`; c1bba70 turns every `check_*`/`resolve_*` template into `td::Action` typedefs (any fork code that calls or adds helpers conflicts); `add_user` becomes non-static (`my_bot_type_`); `process_get_me_query`; `fail_query_with_error` 400 chain; `can_close_for_restart`/`get_cache_stats` must list new upstream queues |
| `WebhookActor.*` (+57/+16) | metrics argument and calls; `pause`/`resume`/`check_paused`; `loop` skips sending while paused | `run_on_scheduler` lambda in `start_up`; `JsonWebhookInfo` -> `json_store_bytes` upstream; queue tag 16 |
| `CMakeLists.txt` (+76) | td-patch loop, configure check of td-patch 0002, new sources, `rt`/`dl`, `TELEGRAM_BOT_API_HEAP_SAMPLING`, test targets | `project(VERSION)` |
| `td/` (submodule + `td-patches/0001`, `0002`) | `getMemoryObjectCounts`, `getStorageStatisticsFast` for bots, `friend class Requests` in 15 classes (0001); retired slots of `td::Container` in `Container.h` (0002) | 0001 must be rebased at every TDLib bump (3 hunks fail strictly on 1.8.71); 0002 applies unchanged to 1.8.71 and TDLib master, and configure fails without it |

Behaviour change to expect after the TDLib 1.8.71 sync: a `SleepActor` destroyed before its timeout no longer calls
its action, so captured queries are answered `429/5 dropped` instead of by the old lost-promise path.

## Glossary

| Term | Meaning |
|---|---|
| token key | `ClientManager` key `"<token>"` or `"<token>/test"`; one `ClientInfo`/`Client` each |
| `bot_token_with_dc_` | `"<token>"` or `"<token>:T"`: webhooks_db key and per-bot directory name (`~` instead of `:` without colon support) |
| tqueue_id | `bot user id + (is_test_dc << 54)`: TQueue queue id, shared by all tokens of one bot |
| `ClientInfo` | `ClientManager` record per token key: `BotStatActor`, `BotMetrics`, `Client` handle, restart state; survives restarts, not removal |
| Container id / link token | `td::Container` id `(slot << 32) | generation`; also the `ActorShared` link token from `Client` to `ClientManager` (and `webhook_generation_` from `WebhookActor` to `Client`) |
| `ActorOwn` / `ActorShared` / `ActorId` | unique owner (reset sends `hangup`) / owner with a link token (reset sends `hangup_shared`) / weak handle (sends to a dead actor are dropped) |
| `send_closure` vs `send_closure_later` | the former runs synchronously if the target is idle on the same scheduler; the latter always queues |
| `Query` / `PromisedQueryPtr` / `PromiseDeleter` | the request object (owns all bytes and temp files) / `unique_ptr` whose deleter delivers the answer; unanswered = 429/5 `dropped` |
| internal query | server-generated `Query` (`is_internal()`, empty promise), e.g. the webhook restore `setWebhook`; no stats, no flood checks |
| webhook-reply query | `Query` built from a `method` in a 2xx webhook answer; empty promise, sent to `Client::send` directly |
| parking container | a `Client` member holding queries across async steps (`pending_send_message_queries_`, `file_download_listeners_`, ...); must be drained in `on_closed` and listed in `can_close_for_restart` |
| `check_*` / `resolve_*` | continuation helpers: answer on failure, call `on_success` on a cache hit or after a TDLib lookup |
| `TdOn*Callback` | `TdQueryCallback` subclass stored in `handlers_` for one TDLib request id |
| P1-P4 | handler patterns: send via `do_send_message` / `TdOnOkQueryCallback` (`true`) / dedicated callback + `Json*` / answer from cache |
| `AccessRights` | `Read`, `ReadMembers`, `Edit`, `Write`: the level `check_chat_access` enforces |
| TQueue event id / `update_id` | int32 id of a stored update, starting at a random value per queue; continues across restarts via a tombstone |
| `webhook_queue_id` / `extra` | ordering key: same key = sequential webhook delivery; `id + (K << 33)` per category; 0 = unordered |
| `allowed_update_types_` | uint64 bitmask over `UpdateType` ordinals; persisted as TDLib option `xallowed_update_types` and `#allow` |
| `--local` | local mode: no download size limit, `file://` inputs, absolute `file_path`, HTTP webhooks to any IP/port, `max_connections` up to 100000; no server flood checks, upload throttle or global new-bot limit (the per-IP new-bot limit still applies) |
| server flood | `Client::do_send` limits on active requests/uploads per bot, answered after 3 s with 429/60 |
| graceful restart | fork: replacing a bot's TDLib instance without losing or duplicating updates (Pausing/Draining/Closing) |
| drain timeout | `--tdlib-restart-drain-timeout-seconds`: maximum Pausing+Draining time before the restart is cancelled |
| actor context / context id | `td::ActorContext` pointer current on a thread; the fork maps it to a bot for CPU (`CpuSampler`) and memory (`HeapSampler`) attribution |
| `Global` context | the `ActorContext` of one TDLib instance (`get_id() != 0`), reported by `TdCallback::check_context` |
| unattributed | CPU samples/memory that could not be mapped to a bot (owner 0) |
| td-patch | `td-patches/000N-*.patch`, applied to `td/` by CMake at configure time |
| fake-auth bot | test bot whose `td.binlog` was marked authorized offline by `restart-test-fake-auth` |
| memory log | 1 MiB in-memory ring buffer of log lines at `--memory-verbosity`, dumped on crash/`SIGRTMIN+1` |

## Known gaps and open questions

Collected from all sections; items marked "(code)" were derived from code only.

Runtime behaviour
* Scheduler 1 = main MTProto sessions for bots: from code only. Per-thread CPU with real bots was never measured
  (no Telegram access in the probe environment). METRICS.md wording ("their databases") may need correcting.
* The shutdown took about 1.2 s after a bot had existed (7-15 ms when idle); the cause is not investigated.
* Whether the ~1 kHz main-loop spin during the first 600 s is intended upstream behaviour. A fix would set
  `next_watchdog_kick_time = start_time + 600`.
* Uploads or answers longer than 500 s (idle timeout not refreshed per byte): code only, not probed.
* Dual-stack `--http-ip-address=::`: IPv4 peers as `::ffff:` would all trust `X-Real-IP` (code; depends on
  `bindv6only`). IPv6 per-IP flood bypass: code only.
* Durability of `ConcurrentBinlog` writes on an OS crash or power loss (no fsync per write): untested.
* Stale `get_actor_unsafe` window: a `get_stats`/`dump_statistics`/`check_restarts` queued before a stopping
  `Client`'s hangup would read a destroyed actor (code, upstream pattern, not reproduced).
* Possible crash in `resolve_reply_markup_bot_usernames` (`CHECK(reply_markup != nullptr)`) through stale
  `unresolved_bot_usernames_` when `copyMessage`/`forwardMessage` reaches `do_send_message` from a TDLib callback
  after a failed handler (code, upstream too, needs network to reproduce). Defensive fix: clear the set in
  `do_send_message`.
* (Fixed by `td-patches/0002-container-retired-slots.patch`) `td::Container` generation overflow: after 16,777,215
  releases of one `handlers_` slot, stock `handlers_.empty()` is never true again, so that instance can never be
  gracefully restarted; a retired slot of `WebhookActor::connections_` counts as a webhook connection forever, so a
  webhook, which needs one connection, stops silently (both reproduced in the server, VERIFICATION.md).
  `container-test` fails if the patch is missing.
* `deleteWebhook` as the first request of a bot closed with `close` may leave its `webhooks_db` entry, so the webhook
  returns at the next start (code, not reproduced).
* Long webhook URL (request header > 4096 bytes): accepted, then delivery stalls silently (probe). Restored HTTPS
  webhook with a missing `cert.pem`: verified but never connects (code).
* `WebhookActor::update_map_` grows without bound for deep single-key backlogs (code). `restart_queries_` has no byte
  limit (up to 10000 queries per bot).
* A CA-signed leaf uploaded as `certificate` probably cannot be verified (no `X509_V_FLAG_PARTIAL_CHAIN`;
  unverified).
* Webhook-reply queries bypass `ClientManager` restart holding. This is safe only while the webhook is paused.

TDLib guarantees relied upon (unverified as formal guarantees)
* The `sendMessage` result arrives before `updateMessageSendSucceeded/Failed` (argued from mailbox order).
  `extract_yet_unsent_message_query_id` `CHECK`s it.
* `updateStoryPostFailed` is emitted before closing. `yet_unsent_stories_` is not drained in `on_closed`; leftovers
  get 429/5.
* `sendEphemeralMessage` always produces send-succeeded/failed updates (failure paths not traced).
* Cross-thread ordering of results and updates (scheduler 0 -> 4) through one `send_closure_later` stream.
* Valid UTF-8 for TL `string` fields (`JsonString` `CHECK`s); updates still in `new_*_queues_` at a crash being
  re-delivered.
* Whether `authorization_date` is re-sent and reset after `logOut` (decides the 1 s vs 1800 s linger).

Fork, build and sync
* The merged tree (merge-tree e66873fa + the conflict fix + two `SimpleAction` ports) was **not compiled** with TDLib
  1.8.71. Transitive include losses are possible. Intermediate TDLib versions were not checked against the td-patch.
* Upstream widget queries (`add_new_widget_query`) bypass `new_*_queues_`, so a graceful restart could close TDLib
  while their closure is pending (unverified).
* `UpdateType::Size < 64` has no explicit `static_assert` (GCC fails to compile at 64; other compilers unverified).
* `EINTR` behaviour of TDLib syscalls under `SIGPROF` load beyond `epoll_wait`, and HeapSampler with
  ASan/TSan/valgrind: untested.
* No counter for exhausted HeapSampler owners (65535) or the context table (about 24k bots).
* METRICS.md mentions "closing of an inactive bot", but no idle eviction exists. Purpose of `active_client_count_`
  (its only consumer is commented out). Why global new-bot flood control waits 600 s (inferred: reconnect storm
  after a restart). Whether `?restart=<bot_id>` should mark both the test-DC and the production instance.
* The 50 MB upload limit of api.telegram.org is not in this code base (front proxy?). Where it is enforced is not
  known.
* Not checked: whether webhook answers can carry multipart files into `Query::files()`; the order of duplicate
  arguments was probed (the URL query string wins).
* The TDLib actor tag in watchdog dumps (only `Client`'s `set_tag("<bot id>.<instance number>")` was confirmed) and
  the stable meaning of `[t N]` ids (they are not stable: thread start order).

## Corrections made during synthesis

Contradictions between sections were checked against the code at cbd8511 (and one probe), and the wrong section
files were fixed in place:

1. **`/metrics` during shutdown.** Sections 2 (three places) and 8 (two places) said the stat port answers HTTP 500
   `Closing`. In the code, `ClientManager::get_metrics` fails the promise with `Status::Error(500, "Closing")`, and
   `HttpStatConnection::on_result` calls `HttpInboundConnection::write_error`. `HttpConnectionBase::write_error` only
   sets `State::Close`, so the socket is closed with **no HTTP response**. Section 1 was right. Probe: during a
   SIGTERM drain with a hanging request, `/metrics` got an empty reply and `/` answered `Closing`. Fixed in
   02-client-manager.md and 08-fork-infra.md; section 1 now cites the probe.
2. **TDLib network placement.** Section 4 said "network threads are TDLib's own (unverified)". `NetQueryDispatcher`
   creates the main `SessionMultiProxy` and `DcAuthManager` on `G()->get_main_session_scheduler_id()`, which is the
   database scheduler 1 when `use_sqlite_pmc()` is false. Upload/download sessions go to slow-net scheduler 3.
   TDLib creates no extra threads (section 1's probe: 12 OS threads). Fixed in 04-client-core.md (the actors table
   and the open question).
3. **Restart routing state name.** Section 6 said `ClientManager::send` holds non-`getUpdates` requests "from
   `Paused` on". `ClientInfo::RestartState` has no `Paused`. Holding starts in `Draining`, which
   `ClientManager::on_restart_paused` sets when the `Client` reports `Paused`. Fixed in 06-client-updates.md.
4. **`UpdateType::Size` bound.** Section 8 said `Size` "must stay <= 64, enforced by a static_assert". The
   `static_assert` in `get_update_type_count` allows 64, but `DEFAULT_ALLOWED_UPDATE_TYPES` shifts by `Size`, so the
   real bound is < 64, as section 6 states. The counts were confirmed as 29 at cbd8511 and 31 upstream. Fixed in
   08-fork-infra.md.
5. **TDLib 1.8.71 merge sites in ClientManager.** Section 2 named only the `malloc_trim` lambda plus "the fork's
   `Client.cpp` call sites". The fork-only breakages are `schedule_periodic_tasks` (`SleepActor`) and the
   `malloc_trim` `run_on_scheduler` lambda, and the fork added no new such call sites to `Client.cpp`, which agrees
   with section 8. Fixed in 02-client-manager.md.
6. **`process_*` returning an error after answering.** Section 3 said this always hits `CHECK(state_ ==
   State::Query)`; section 5 said it is a null-pointer crash. Both can happen. If the query was moved or reset,
   `on_cmd` passes a null `PromisedQueryPtr` to `fail_query_with_error`, which dereferences it. If it was answered in
   place (`set_retry_after_error`), the `CHECK` fires. Refined in 03-query.md.

Harmonized here without editing the sections: the advice on choosing a new `webhook_queue_id` category `K`
(section 4 "17+", section 6 "40+", section 7 "well above 16"). This page recommends `K >= 40` and `K < 2^27`.

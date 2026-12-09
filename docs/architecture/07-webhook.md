## 7. Webhooks and outbound networking

### Purpose and scope

A bot either polls (`getUpdates`) or has a webhook: the server then POSTs every queued update to the bot's HTTPS (or,
in `--local` mode, HTTP) URL. This section covers everything on that path:

* `setWebhook` / `deleteWebhook` / `getWebhookInfo` in `Client`: validation, the set/replace/delete state machine,
  custom certificates, `drop_pending_updates`, `secret_token`, `allowed_updates`, persistence in `webhooks_db.binlog`
  and restore at start / after a restart;
* `WebhookActor`: DNS and IP checks, SSL context, the outbound connection pool (`td::HttpOutboundConnection`), the
  optional `--proxy` (HTTP CONNECT), loading updates from the `TQueue`, per-chat ordering, retries/backoff, error
  reporting (`last_error_*`), HTTP 410 handling, and API methods returned in the webhook's answer;
* local vs non-local differences;
* the fork's additions: pause/resume of the webhook for graceful restarts and webhook delivery metrics.

Out of scope: how updates get *into* the `TQueue` and `getUpdates` (section 6, updates/TQueue), `ClientManager`
routing/restore loop details (section 2, [02-client-manager.md](02-client-manager.md)), restart orchestration
(sections 2 and 4, [RESTARTS.md](../../RESTARTS.md)), metric definitions ([METRICS.md](../../METRICS.md)).

Black-box probes for this section were run with the fake-auth test bot (`restart-test-fake-auth`,
`restart-test-fake-updates`) against the Release build of cbd8511; claims marked "(probe)" were observed there
(fact-check probes were run on a Release build of cbd8511).

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| `telegram-bot-api/WebhookActor.h` | `WebhookActor` (derives `td::HttpOutboundConnection::Callback`), nested `Callback` (implemented by `Client`), `Update`, `QueueUpdates`, `Queue`, `Connection`, constants `MIN_PENDING_UPDATES_WARNING`, `IP_ADDRESS_CACHE_TIME`, `WEBHOOK_MAX_RESEND_TIMEOUT`, `WEBHOOK_DROP_TIMEOUT`; `JsonUpdate` | One actor per bot with a webhook: owns the connection pool and the in-memory send schedule |
| `telegram-bot-api/WebhookActor.cpp` | `start_up`, `loop`, `load_updates`, `resolve_ip_address`/`on_resolved_ip_address`, `on_ssl_context_created`, `create_new_connections`, `create_connection` (x2), `on_socket_ready_async`, `send_updates`/`send_update`, `handle`, `on_update_ok`/`on_update_error`/`drop_event`, `pause`/`resume`/`check_paused`/`get_sending_update_count` (fork), `check_ip_address`, `on_error`/`on_webhook_error`/`on_connection_error`/`on_webhook_verified`, `close`, `hangup`, `hangup_shared`, `tear_down`, `~WebhookActor` | Implementation |
| `telegram-bot-api/Client.h` | fields `webhook_id_`, `webhook_set_query_`, `active_webhook_set_query_`, `webhook_query_type_` (`Cancel`/`Verify`), `webhook_url_`, `webhook_max_connections_`, `webhook_ip_address_`, `webhook_fix_ip_address_`, `webhook_secret_token_`, `has_webhook_certificate_`, `last_webhook_error_date_`, `last_webhook_error_`, `next_allowed_set_webhook_time_`, `webhook_generation_`, `webhook_set_time_`; fork: `restart_webhook_generation_`, `is_webhook_paused_`; consts `MAX_CERTIFICATE_FILE_SIZE` (3 MiB), `MIN_PENDING_UPDATES_WARNING` (200), `BOT_UPDATES_WARNING_DELAY` (30) | Per-bot webhook state |
| `telegram-bot-api/Client.cpp` | `process_set_webhook_query` (~L17357 at cbd8511, serves both setWebhook and deleteWebhook), `process_get_webhook_info_query`, `JsonWebhookInfo` (~L6684), `webhook_verified`/`save_webhook`/`webhook_success`/`webhook_error`/`webhook_closed`/`on_webhook_closed`/`hangup_shared` (~L17514-17615), `get_webhook_certificate_path`/`get_webhook_certificate`/`get_webhook_max_connections`/`get_webhook_fix_ip_address`, `do_set_webhook` (~L17646), `on_webhook_certificate_copied`, `finish_set_webhook` (~L17716), `abort_long_poll`, `clear_tqueue` (~L10439), `add_update_impl` (~L18809, wakes the webhook), `on_closed` (~L10332); fork: `restart`, `on_webhook_paused`, `cancel_restart`, `can_finish_restart_pause`, `check_restart` (~L8647-8825) | API methods and the Client side of the webhook protocol |
| `telegram-bot-api/ClientManager.cpp` | `start_up` (restore loop, ~L740), `get_webhook_restore_query` (~L769), `send` (restore on lazy Client creation), fork `finish_restart` (restore after restart) | Persistence/restore of webhooks |
| `telegram-bot-api/ClientParameters.h` | `ClientParameters::default_max_webhook_connections_`, `webhook_proxy_ip_address_`, `get_host_by_name_actor_id_`, `local_mode_`; `SharedData::webhook_db_`, `tqueue_`, `event_buffer_`, scheduler ids (`get_slow_outgoing_http_scheduler_id`=7, `get_dns_resolver_scheduler_id`=8, `get_binlog_scheduler_id`=9, `get_webhook_certificate_scheduler_id`=10, `get_file_gc_scheduler_id`=2) | Configuration and shared stores |
| `telegram-bot-api/telegram-bot-api.cpp` | options `--max-webhook-connections`, `--proxy`, `--local`; default 40/100 connections; creation of `GetHostByNameActor` on scheduler 0 | Process wiring |
| `telegram-bot-api/BotMetrics.{h,cpp}` (fork) | `WebhookResult {Ok, HttpError, ConnectionClosed}`, `on_webhook_result`, `on_webhook_update_dropped`, `WEBHOOK_RESULT_NAMES` | Delivery metrics |
| `telegram-bot-api/ClientManagerMetrics.cpp` (fork) | `tgbotapi_webhook_connections` (from `WebhookActor::get_total_connection_count`), `tgbotapi_bot_info{webhook=}` | Server-level webhook metrics |
| `td/tdnet/td/net/HttpOutboundConnection.{h,cpp}`, `HttpConnectionBase.{h,cpp}`, `HttpReader.{h,cpp}`, `HttpQuery.{h,cpp}`, `HttpHeaderCreator.{h,cpp}` | Keep-alive HTTP/1.1 client connection, response parser (gzip/deflate, JSON/form/multipart args, files) | Wire level |
| `td/tdnet/td/net/SslCtx.cpp`, `SslStream.cpp` | `SslCtx::create(cert_path, VerifyPeer::On)`, `SslStream::create(host, ctx, use_ip_address_as_host)` | TLS, trust store, host/IP verification, SNI |
| `td/tdnet/td/net/GetHostByNameActor.{h,cpp}` | `GetHostByNameActor::run(host, port, prefer_ipv6=false, promise)`, `NativeDnsResolver` | DNS with 29 min / 5 min (error) cache |
| `td/tdnet/td/net/HttpProxy.cpp`, `TransparentProxy.cpp` | `HttpProxy` (CONNECT, 10 s timeout) | `--proxy` |
| `td/tdutils/td/utils/HttpUrl.cpp`, `port/IPAddress.cpp` | `parse_url`, `IPAddress::is_reserved`, `init_host_port`, `get_ip_address` | URL parsing and reserved ranges |
| `test/restart/restart_test.py` | `Hook`, scenarios `webhook`, `webhook_change`, `metrics` | Offline integration tests with a real webhook |

### How it works (step-by-step data/control flow)

#### 7.1 setWebhook / deleteWebhook in `Client`

Both methods are registered to `process_set_webhook_query` (`init_methods`); `deleteWebhook` is "setWebhook with an
empty url". Both, plus `getWebhookInfo`, are `is_local_method` (exempt from the per-bot active-request flood checks in
`Client::do_send`). Like every method they are processed only after the TDLib instance is authorized
(`Client::loop` drains `cmd_queue_` only when `was_authorized_ || logging_out_ || closing_`).

```
process_set_webhook_query(q)
 |- url non-empty && !internal && now < next_allowed_set_webhook_time_ -> 429 retry 1 (WebhookChangeFlood)
 |     else next_allowed_set_webhook_time_ = now + 1          (consumed even if nothing changes)
 |- compute new_* (has_certificate, max_connections, ip_address, fix_ip, secret_token, drop_pending_updates)
 |- (else-if chain, first match wins:)
 |  webhook_set_query_ pending   -> old query fails 409 "Conflict: terminated by other setWebhook", and the new
 |                                  query always goes on below (the "not modified" shortcut is skipped)
 |  active_webhook_set_query_    -> 429 retry 1 (certificate copy in progress), return
 |  nothing changed && !drop_pending_updates && no certificate on either side
 |     -> update_allowed_update_types(); if changed save_webhook(); answer "Webhook is already set|deleted"
 |- url non-empty -> abort_long_poll(true)  (active getUpdates gets 409 "terminated by setWebhook request")
 |- webhook_generation_++
 |- old webhook exists: send_closure_later(move(webhook_id_), WebhookActor::close);
 |     webhook_query_type_ = Cancel; webhook_set_query_ = q; return       (continues in on_webhook_closed)
 '- else do_set_webhook(q, was_deleted=false)

on_webhook_closed(status)   [after WebhookActor::close or a failed verification]
   reset all webhook_* fields, last_webhook_error_; webhook_db_->erase(bot_token_with_dc_)
   if webhook_set_query_: Verify -> 400 "Bad Request: bad webhook: <status>"
                          Cancel -> do_set_webhook(webhook_set_query_, was_deleted=true)

do_set_webhook(q)
   closing/logging out -> fail_query_closing
   drop_pending_updates -> clear_tqueue()            (CHECK(webhook_id_.empty()); TQueue::clear(id, 0))
   url empty -> answer true "Webhook was deleted" | "Webhook is already deleted"
   parse_url(url, default https) error -> 400 "Bad Request: invalid webhook URL specified"
   secret_token > 256 bytes / not base64url -> 400
   external query with file "certificate" (or certificate=attach://name):
       size > 3 MiB -> 400; else active_webhook_set_query_ = q and td::copy_file(temp, <bot dir>/cert.pem)
       on scheduler 10 -> on_webhook_certificate_copied -> finish_set_webhook
   internal (restore) query: has_webhook_certificate_ = (certificate == "previous")
   finish_set_webhook(q)

finish_set_webhook(q)
   closing/logging out -> fail_query_closing (checked again: the certificate copy is asynchronous)
   store url, max_connections, secret_token, ip_address, fix_ip; clear last error; update_allowed_update_types(q)
   webhook_id_ = create_actor<WebhookActor>("Webhook <url>", actor_shared(this, webhook_generation_), tqueue_id_,
                   url, cert_path or "", max_connections, from_db = q->is_internal(), ip_address, fix_ip,
                   secret_token, parameters_, metrics_)
   webhook_query_type_ = Verify; webhook_set_query_ = q          -> answered by webhook_verified / webhook_closed
```

Consequences (verified by code and probe):

* The old webhook is torn down **before** the new URL is validated, so a `setWebhook` that fails (invalid URL, bad
  secret token, "bad webhook: ...") leaves the bot **without any webhook**; `getWebhookInfo` then returns `url: ""`
  (probe: `setWebhook url=http://:80` -> 400, then `url == ""`).
* `deleteWebhook` is not rate-limited; `deleteWebhook(drop_pending_updates=true)` without a webhook still clears the
  queue (the "not modified" shortcut requires `!drop_pending_updates`).
* `max_connections` is clamped, not rejected: `get_integer_arg(..., default, 1, local ? 100000 : 100)`; default is
  `--max-webhook-connections` or 40 (non-local) / 100 (local) (probe: 1000 -> 100). The default itself is clamped
  too, so `--max-webhook-connections=500` without `--local` still gives 100.
* While a webhook is set **or** a set/delete is pending (`webhook_set_query_`/`active_webhook_set_query_`),
  `getUpdates` fails with 409 "Conflict: can't use getUpdates method while webhook is active; use deleteWebhook to
  delete the webhook first" (`process_get_updates_query`, via `fail_query_conflict`).
* An `ip_address` that `inet_addr` accepts in a non-canonical form (e.g. `0x7f.1`) is normalized by `WebhookActor`
  and reported back via `webhook_verified`, so `webhook_ip_address_` holds the canonical string and the next identical
  `setWebhook` is not "not modified" (code reading).
* `fix_ip_address`: for an external query it is "ip_address is non-empty"; for an internal (restore) query it is the
  presence of the `fix_ip_address` argument (`get_webhook_fix_ip_address`).

#### 7.2 What "Webhook was set" means (verification)

`WebhookActor` reports `Callback::webhook_verified(ip)` once (`was_checked_ = true`) when:

* it was created from the database (`from_db_flag_`, i.e. an internal restore query) - immediately in `start_up`,
  after the protocol/port/fixed-IP checks; or
* `create_connection(fd)` created the first connection, i.e. a **non-blocking** `connect()` was initiated
  (`SocketFd::open` returns OK on `EINPROGRESS`); or
* with `--proxy`, the TCP socket to the proxy was opened.

So success means "DNS resolved, IP allowed, SSL context created, TCP connect started" - not that the endpoint
answers. Probe: `setWebhook` to a closed local port returns `true "Webhook was set"`, and `getWebhookInfo` later
shows `last_error_message: "Connection refused"`. TLS/HTTP failures likewise only appear in `last_error_message`.

Before verification any `on_error` closes the actor (`webhook_closed(error)` + `stop_flag_`), which `Client` turns into
`400 Bad Request: bad webhook: <error>`. Sources of such errors: protocol/port/fixed-IP checks in `start_up`, DNS
(`"Failed to resolve host: <gai_strerror>"` from `IPAddress::init_host_port` in `NativeDnsResolver`), `check_ip_address`,
SSL context creation, `SocketFd::open` failure, `SslStream::create` failure, proxy failures. Errors of an
`HttpOutboundConnection` (refused, TLS, timeouts) can only happen after verification, because creating the connection
verifies the webhook. After verification `on_error` is a no-op (only `VLOG`) and errors go to
`on_webhook_error` -> `Client::webhook_error` (stores `last_webhook_error_date_/_`).

`Client::webhook_verified` ignores callbacks whose `get_link_token()` differs from `webhook_generation_` (stale
actor), answers `webhook_set_query_` with `"Webhook was set"`, stores the (possibly new) cached IP and calls
`save_webhook()` if the query was pending or the IP changed. It is also called again when DNS later returns a
different IP (`on_resolved_ip_address` -> `on_webhook_verified`), so the cached IP in the DB follows the DNS.

#### 7.3 WebhookActor start-up, DNS, IP policy, TLS

`WebhookActor` constructor: parses a cached/fixed IP with `IPAddress::get_ip_address` (IPv4 or IPv6 literal) and sets
the URL port; converts the host with `idn_to_ascii`; precomputes `host_header_` (`host[:port]`, port omitted for
default 80/443).

`start_up`:
1. `max_loaded_updates_ = 2 * max_connections_`; `last_success_time_ = now - 3600` (starts in "pending" mode, 7.4).
2. Next DNS resolve: from DB -> random in `[now, now+30 min]` (spreads load after a server start); new -> now.
3. Flood controls for new connections: active `add_limit(0.5, 10)` (burst 10, 20/s), pending `add_limit(2, 1)`.
4. Non-local mode only: HTTPS required ("An HTTPS URL must be provided for webhook"), port must be 443, 88, 80 or
   8443 ("Webhook can be set up only on ports 80, 88, 443 or 8443"; HTTPS on port 80 is accepted).
5. Fixed IP: `check_ip_address(ip_address_)` ("Invalid IP address specified" if `ip_address` didn't parse).
6. From DB: `was_checked_ = true; on_webhook_verified()`.
7. HTTPS: `run_on_scheduler(10, SslCtx::create(cert_path_, VerifyPeer::On))` -> `on_ssl_context_created` (error:
   `create_webhook_error("Can't create an SSL context", ...)`).
8. `yield()` -> `loop()`.

DNS (`resolve_ip_address`): skipped when `fix_ip_address_`; otherwise `GetHostByNameActor::run(host, port,
prefer_ipv6=false)` (IPv4 first, IPv6 only if there's no A record). Re-resolved every 30-33 minutes
(`IP_ADDRESS_CACHE_TIME` + random 10 %); the resolver itself caches 29 min (5 min for errors). On a changed IP:
`ip_generation_++`; existing connections are not closed at once: `handle` compares generations and closes a connection
after the next answer it receives, so an idle keep-alive connection still carries one more update to the old IP.
New connections use the new IP. A URL host that is an IPv6 literal (`https://[::1]/`) goes through the same resolver
(`init_host_port` accepts bracketed literals), so it is rejected by `check_ip_address` in non-local mode.

`check_ip_address`: invalid -> error; local mode -> everything allowed (loopback, private, IPv6); non-local ->
IPv6 rejected ("IPv6-only addresses are not allowed"), `IPAddress::is_reserved()` ranges rejected (0/8, 10/8,
100.64/10, 127/8, 169.254/16, 172.16/12, 192.0.0/24, 192.0.2/24, 192.88.99/24, 192.168/16, 198.18/15, 198.51.100/24,
203.0.113/24, 224/3). After verification a resolve error or a newly reserved IP is ignored and the old IP is kept.

TLS: `SslCtx::create` with an empty `cert_path` uses the shared default context with the **system** trust store; with a
custom certificate (`<bot dir>/cert.pem`) the trust store is **only** that file (`SSL_CTX_load_verify_locations`),
verification depth 10. `SslStream::create(host, ctx, use_ip_address_as_host = !cert_path_.empty())`: for an IP-literal
host the certificate is matched against the IP (SAN) without a custom certificate, but against the host string
(`X509_VERIFY_PARAM_set1_host`) with a custom one (self-signed certificates with the IP in CN/SAN); SNI is sent only for
non-IP hosts. Verification failures are logged once per 5 min per message (`verify_callback`). Other TLS parameters
(`do_create_ssl_ctx`): `TLS_client_method`, minimum TLS 1.0, cipher list `DEFAULT`. The default (no custom certificate)
context is a process-wide static created once (`get_default_ssl_ctx`; the system store is loaded from
`X509_get_default_cert_dir()` files and `X509_get_default_cert_file()`), a custom-certificate context is created per
`WebhookActor` on scheduler 10.

If SSL context creation fails **after** verification (a restored `from_db` webhook whose `<bot dir>/cert.pem` is missing
or unreadable), `on_ssl_context_created` only reports `"Can't create an SSL context: ..."` to `last_error_message`;
nothing retries it, `ssl_ctx_` stays empty and `create_new_connections` returns early forever - the webhook stays set
but delivers nothing until the next `setWebhook` (code reading).

#### 7.4 Connections and `--proxy`

`create_new_connections` (called on every `loop`):

* waits for a valid `ip_address_` and, for HTTPS, `ssl_ctx_`;
* `need = min(queue_updates_.size(), max_connections_)` (number of distinct ordering queues loaded), `1` before
  verification;
* "pending" mode if no 2xx for 10 s (`last_success_time_ + 10 < now`): `need` is capped at 1, i.e. a new connection
  is opened only while there is none (existing connections from active mode are **not** closed and keep being used by
  `send_updates`), at most 1 new connection per 2 s (`add_limit(2, 1)`);
  "active" mode: at least 1 connection, burst 10 then 20/s (`add_limit(0.5, 10)` = capacity 9 + rate 20/s,
  `FloodControlFast`);
* creates connections until `connections + pending_sockets + ready_sockets >= need`; a failure sets a 1 s retry
  (`relax_wakeup_at(now + 1)`) and returns.

Direct: `SocketFd::open(ip_address_)` -> `create_connection(BufferedFd)` -> `create_ssl_stream()` ->
`create_actor<HttpOutboundConnection>("Connect:<id>", fd, ssl, max_post_size=0, max_files=50, idle_timeout=60,
ActorShared<Callback>(this, id), slow_scheduler_id=7)`; the connection is put into `ready_connections_` and the static
`total_connection_count_` is incremented. Synchronous failures are reported (after verification) as
`"Can't connect to the webhook"` (`SocketFd::open`, the OS error is only logged, `is_public = false`) and
`"Can't create an SSL connection: <public message>"` (`create_ssl_stream`), both via `create_webhook_error`.

Proxy (`--proxy http://host:port`, resolved once at start-up by `IPAddress::init_host_port`; no proxy credentials;
the scheme is only stripped): `SocketFd::open(proxy)`; an `HttpProxy` actor (kept in `pending_sockets_`) sends
`CONNECT <resolved ip>:<port>` (so DNS and the IP policy still apply locally); `create_connection()` returns
"Proxy connection is not ready" (not an error report), which `create_new_connections` treats like any failure: at
most **one** tunnel is started per pass, a 1 s wakeup is set and the pass returns before consuming ready sockets. The
callback delivers the tunnel to `on_socket_ready_async` -> `ready_sockets_`, consumed by a later
`create_new_connections` pass; unused ready sockets are dropped (`SCOPE_EXIT ready_sockets_.clear()`, reached only
when the first loop did not return). Proxy failures (`"Failed to connect to <ip>:<port>"` for a non-2xx CONNECT
answer, `"Connection timeout expired"` after 10 s, `"Canceled"`) go to `on_webhook_error` + `on_error`. TLS to the
webhook runs inside the tunnel.

#### 7.5 Loading updates and per-chat ordering

In-memory model (all on the client thread):

```
update_map_    : EventId -> unique_ptr<Update>{json_, expires_at_, delay_, fail_count_, wakeup_at_, last_send_time_, queue_id_}
queue_updates_ : queue_id -> VectorQueue<EventId>       FIFO of loaded updates with the same ordering key
queues_        : std::set<Queue{wakeup_at (ns), id}>    queues whose HEAD is not in flight, by next send time
connections_   : Container<Connection{ActorOwn<HttpOutboundConnection>, event_id_ (in flight or empty), ip_generation_}>
ready_connections_ : intrusive list of idle connections
```

`load_updates` (skipped while `tqueue_empty_`; `update()` from `Client::add_update_impl` clears it):
1. Stops if `queue_updates_.size() >= max_loaded_updates_` (2 x max_connections **queues**, not updates).
2. `tqueue_offset_` starts at `tqueue->get_head(tqueue_id_)` (first not-yet-forgotten event) and advances past every
   loaded event; on a `TQueue::get` error it restarts from the head (`r_size.ensure()` after that).
3. Reads up to `min(1000, max_loaded - queues)` events into the shared `SharedData::event_buffer_`.
4. Each event becomes an `Update` (`delay_ = 1`, `wakeup_at_ = now`); `queue_id_ = event.extra` - the
   `webhook_queue_id` passed by `Client::add_update` - or a fresh unique id (counter from `1 << 60`) if 0. The first
   update of a queue inserts the queue into `queues_`.
5. Logs a warning when the TQueue size crosses 50, 100, 200, ... (`last_pending_update_count_`).
6. If `updates.size() == total_size` and the last answer was OK -> `Callback::webhook_success` (Client resets the
   `setBotUpdatesStatus` warning). Note `total_size` is the return value of `TQueue::get`, which is the **whole**
   queue size (`get_size`: every not yet forgotten event, including loaded and in-flight ones), not the number of
   events after the offset; so the condition holds only when this call loaded every event still in the TQueue,
   typically when the queue has just become empty (0 == 0).

Ordering keys come from `Client` (`add_update(..., webhook_queue_id)`): messages use `chat_id`; other types add a
category tag `<< 33` to a user/chat id: inline 1, chosen inline 2, callback 3, shipping/pre-checkout 4, my_chat_member
5 (chat), chat_member/chat_join_request 6 (user), boosts 7, reactions 8, reaction counts 9, business connection 10,
business messages 11, paid media purchase / guest message 12, managed bot 13, subscription 14, stop draft 15;
polls use the poll id; custom events/queries use 0 (unordered). Updates with the same key are delivered strictly one
after another (head-of-line blocking on retries); different keys are delivered in parallel up to `max_connections`.
Keys of different categories are not guaranteed to be disjoint (chat ids span more than 2^33); a collision only
serializes unrelated updates (inferred, harmless). Unordered updates can be **reordered** on retry: a failed queue is
re-inserted with `wakeup_at = now + delay`, behind queues loaded earlier (probe, `max_connections=1`, 4 unordered
updates: delivery order 1, 2 (failed), 3, 2, 4).
Because the cap counts queues, all pending updates of the loaded chats can sit in `update_map_` (memory grows with a
deep per-chat backlog, bounded by TQueue limits).

#### 7.6 Sending (`send_updates` / `send_update`)

While a ready connection exists and `queues_.begin()->wakeup_at <= now`: pop that queue, take its head update, set
`last_send_time_`, build the request and assign it to the connection (`connection.event_id_`):

```
POST <url path+query, fragment included> HTTP/1.1
Host: <host[:port]>
Authorization: Basic base64(<userinfo as written in the URL>)      # only if the URL has user:pass@
X-Telegram-Bot-Api-Secret-Token: <secret_token>                    # only if set
Content-Type: application/json
Content-Length: N
Connection: keep-alive
Accept-Encoding: gzip, deflate

{"update_id":<TQueue event id>,\n<stored update JSON without braces>}
```

(probe: request line `POST /hook?x=1#frag HTTP/1.1`, body `{"update_id":396566155,\n"message":{...}}`.) Writes go
through `write_next_noflush` x2 + `write_ok` (switches the connection to reading). The whole header is built in a
4096-byte `HttpHeaderCreator`; on overflow `send_update` returns `Error(400, "URL is too long")` **after** the queue
was removed from `queues_`, so that queue is never retried (see Pitfalls).

#### 7.7 Answers (`handle`), retries, 410, methods in the answer

`HttpOutboundConnection` parses the answer with `HttpReader` (gzip/deflate decoded; `application/json` and
`x-www-form-urlencoded` bodies become args, max 1 MiB; `multipart/form-data` becomes args and files; any other
non-empty body, e.g. `text/plain`, is written to a temp file, which makes the connection migrate to scheduler 7 -
probe: "Slow HTTP connection: migrate to 7"; `slow_scheduler_id_` is then reset to -1, so the keep-alive connection
stays on scheduler 7 for the rest of its life, and `on_finish_migrate` restarts the 60 s idle timer) and calls
`WebhookActor::handle(response)` with link token = connection id.

Body framing (`HttpReader::read_next`): only `Content-Length` and `Transfer-Encoding: chunked` are supported (other
transfer encodings -> 501). An answer with neither is treated as having **no body**; with HTTP/1.1 keep-alive the
unread body bytes stay in the buffer and are parsed as the start of the *next* answer on that connection. Probe:
the first answer `HTTP/1.1 200 OK` + `Content-Type: text/plain` + body `hello` without `Content-Length` -> update 1
acknowledged, the answer for update 2 failed with `last_error_message: "Not Implemented"` (the server wrote
`HTTP/1.1 501 Not Implemented` back to the hook), the connection was closed and update 2 was resent on a new one.
Other parser facts that matter for answers: invalid JSON in a 2xx `application/json` answer is only logged
(`LOG(INFO)`), the update still counts as delivered; an args body (JSON/form) over 1 MiB, or too many multipart
files, makes the reader fail with 413 *before* `handle` is called, so the update is retried as a connection error
(a bot that always answers that way never gets the update acknowledged until it expires).

* Close the connection after this answer if: not a response, `keep_alive_ == false` (HTTP/1.0 or `Connection:
  close`), or the IP generation changed.
* **2xx**: if args contain `method` (lowercased) that is not `deletewebhook`, `setwebhook`, `close`, `logout` and
  does not start with `get`, a `Query` is built from the answer (containers, args, headers, files moved;
  `token` = decimal bot id `tqueue_id_ & ((1 << 54) - 1)`, `is_test_dc = tqueue_id_ >= 1 << 54`, method taken from the
  `method` arg by the `Query` constructor, `peer_address_` of the webhook, `is_internal = false`) with an **empty**
  promise and passed to `Callback::send` = `Client::send` (bypasses `ClientManager`; normal per-bot flood checks
  apply; the result is discarded). Then `on_update_ok`. Probe: answering `{"method":"fooBar"}` 6 times produced
  `tgbotapi_bot_requests_total{method="unknown",code="404"} 6`.
* **Non-2xx**: `"Wrong response from the webhook: <code> <reason>"` -> `on_webhook_error` (getWebhookInfo) and
  `on_update_error(retry_after = Retry-After header)`. `HttpQuery::get_retry_after` accepts only an integer number of
  seconds (an HTTP-date or garbage gives 0, negative values give 0), and it delays only **this update's queue**; other
  chats keep being delivered. HTTP 410: `first_error_410_time_` is set by the first 410; when a later 410 arrives more
  than 23 h after it (`WEBHOOK_DROP_TIMEOUT`) the actor closes itself (`send_closure_later(close)`) ->
  `webhook_closed(OK)` -> the webhook is deleted and erased from the DB. Every other parsed HTTP answer (2xx or another
  code) resets the timer; hangups and non-response messages do not.
* **Not a response** (the peer sent something that parses as a request): `"Wrong response from the webhook: <dump>"`,
  connection closed, update retried.
* **Hangup** (`handle(nullptr)` from `hangup_shared`, the connection actor died: refused, reset, TLS error, 60 s
  timeout, parse error): `"Webhook connection closed"` -> `on_update_error` for the in-flight update. The concrete
  reason (`"Connection refused"`, `"Read timeout expired"`, SSL errors) arrived earlier via `on_connection_error` ->
  `on_webhook_error`.

`on_update_ok`: metrics `Ok` with latency, `last_success_time_ = now`, `drop_event` (pop from its queue, push the next
head into `queues_`, `TQueue::forget` -> binlog erase through `ConcurrentBinlog` on scheduler 9; the queue's last
event is not erased but rewritten with empty data to keep the id sequence, see section 6).

`on_update_error` (metrics `ConnectionClosed` if the error starts with "Webhook connection closed", else `HttpError`):

```
retry_after = clamp(Retry-After, 0, 3600)
if retry_after == 0 and fail_count_ > 0: delay = min(rand[60,120], 2*delay); effective = delay
else: effective = retry_after          (first failure without Retry-After -> immediate resend)
if unix_now + effective > expires_at: LOG(WARNING) "Drop update", metrics dropped, drop_event
else: wakeup_at_ = now + effective; fail_count_++; queues_.emplace(...)
```

Effective delays without `Retry-After`: 0, 2, 4, 8, 16, 32, 64 (or the random cap), then ~60-120 s. Expiry comes from
the update's TQueue `expires_at` = `get_unix_time() + timeout` passed to `Client::add_update` (messages:
24 h after the message date or edit date, `add_message_update`; inline queries 30 s; callback, shipping,
pre-checkout queries and stop-draft 150 s; chosen inline results and custom events 600 s; polls, business
connections, paid media purchases, managed bots, subscriptions 86400 s; chat member/boost/reaction updates use a
computed `left_time`).

#### 7.8 getWebhookInfo

`process_get_webhook_info_query` calls `update_last_synchronization_error_date()` and answers `JsonWebhookInfo`:
`url` (raw string if not UTF-8), `has_custom_certificate`, `pending_update_count` = `TQueue::get_size` (includes
updates in flight), `last_error_date`/`last_error_message` (if any), `max_connections` (if > 0), `ip_address`
("<unknown>" if empty, only with a URL), `allowed_updates` (if not default), `last_synchronization_error_date`. The
secret token is never returned. `Client::webhook_error` additionally reports `setBotUpdatesStatus(pending, "Webhook
error. ...")` to Telegram when >= 200 updates are pending (at most every 30 s); `webhook_success` clears it.

#### 7.9 Persistence and restore

`Client::save_webhook` writes `webhooks_db.binlog` (`BinlogKeyValue<ConcurrentBinlog>`, scheduler 9), key
`bot_token_with_dc_` (`<token>` or `<token>:T`), value (probe-confirmed):

```
[cert/]#maxc<N>/[#ip<cached IP>/][#fix_ip/][#secret<token>/][#allow<decimal UpdateType bitmask>/]<url>
e.g.  #maxc2/#ip127.0.0.1/#secretAbc_-1/http://user:pw@127.0.0.1:32277/hook?x=1#frag
```

Saved on verification, on IP change, on an `allowed_updates` change through a not-modified `setWebhook`; erased in
`on_webhook_closed` (any delete/replace/failure) and on `logOut` (`on_closed`). `close` keeps it.

**An entry does not imply a webhook.** The not-modified branch also runs for `deleteWebhook` (or `setWebhook` with an
empty `url`) when no webhook is set, and calls `save_webhook()` if `allowed_updates` changed, which stores an entry
without a URL, e.g. `#maxc0/#allow1/` (probe: `deleteWebhook(allowed_updates=["message"])` on a polling bot ->
`"Webhook is already deleted"`, DB value `#maxc0/#allow1/`; after a server restart `getWebhookInfo` still shows
`allowed_updates: ["message"]` and `url: ""`). This is how `allowed_updates` of a polling bot survives restarts; such
bots are also created eagerly at server start by the restore loop. The restored query has `url=""`, so it takes the
same not-modified branch and never creates a `WebhookActor`.

`ClientManager::get_webhook_restore_query` parses the tags **in this fixed order** and the rest as the URL, building an
internal `setWebhook` (`certificate=previous`, `max_connections`, `ip_address`, `fix_ip_address=1`, `secret_token`,
`allowed_updates` as a number - accepted only for internal queries by `get_allowed_update_types`). It is sent:
at server start for every entry in `--filter` range (others are erased, "DROP WEBHOOK"); when a `Client` is created
lazily for any method except set/deleteWebhook; and (fork) in `finish_restart` before the delayed requests. The restored
actor is `from_db` -> verified immediately and connects to the cached `#ip` without waiting for DNS. Without a cached
IP (no `#ip` tag) it cannot connect until its first resolve, which `start_up` schedules at a random time within
30 minutes for `from_db` actors (code reading; normally `#ip` is present because `webhook_verified` saves it).

#### 7.10 Pause/resume for graceful restarts (fork)

`Client::restart` (phase Pausing) records `restart_webhook_generation_ = webhook_generation_` and sends
`WebhookActor::pause(promise)`. While `is_paused_`, `loop` still loads updates, resolves DNS and creates connections but
skips `send_updates`; `check_paused` (end of every `loop`, i.e. after each answer) resolves the promise when no
connection has an in-flight `event_id_`. -> `Client::on_webhook_paused(generation, ok)` sets `is_webhook_paused_` if the
restart generation still matches. `can_finish_restart_pause` requires `webhook_id_.empty() || is_webhook_paused_`, no
`webhook_set_query_`/`active_webhook_set_query_`. `check_restart` cancels the restart if `webhook_generation_` changed
("the webhook was changed"); `can_restart` refuses while a setWebhook is in progress; `cancel_restart` sends
`WebhookActor::resume` (fails a pending pause promise with 500 and runs `loop`). A second `pause` fails the previous
promise. On Closing, `on_closed` resets `webhook_id_` (hangup, nothing in flight), the new `Client` restores the
webhook from the DB (7.9) and continues from the TQueue head. Why: an update in flight when the actor dies is not
forgotten in the TQueue and would be delivered again by the next actor.

Hot handover (`--tdlib-restart-hot-handover`): the webhook is paused in the same way; at the commit the old instance
resets `webhook_id_` at once (`WebhookActor::hangup`, which releases the callback, so `webhook_closed` never erases
`webhooks_db` or unlinks `cert.pem`), and `finish_restart` sends the restore query to the new instance before the
delayed requests. Updates added by the old instance while it finishes its requests wake the webhook of the new one.

#### 7.11 Teardown paths

| Trigger | Client side | WebhookActor | In-flight updates |
|---|---|---|---|
| setWebhook change / deleteWebhook | `send_closure_later(move(webhook_id_), close)` | `close()`: `webhook_closed(OK)` (moves `callback_`), `stop()` | aborted; re-sent from TQueue head by the next actor |
| verification failure | `webhook_closed(error)` -> 400 bad webhook, DB erased | `on_error` before `was_checked_`, `stop_flag_` | none |
| 23 h of 410 | `webhook_closed(OK)` -> webhook deleted, DB erased | `close()` via `send_closure_later` | aborted |
| `close`/`logOut`/shutdown/restart Closing | `on_closed`: `webhook_id_.reset()` (`webhook_url_` kept; DB kept unless logOut) | `hangup()`: `callback_.release()`, `stop()` | aborted (restart: none, paused) |
| commit of a hot handover | `webhook_id_.reset()` in the old instance (DB and `cert.pem` kept, also if it logs out later) | `hangup()` | none, paused |
| connection dies | - | `hangup_shared` -> `handle(nullptr)` | retried |
| `WebhookActor` destroyed while `callback_` is still set (no normal path does this) | `Client::hangup_shared` -> `webhook_closed(Error("Unknown"))` -> treated like a close: fields reset, DB erased (no generation check) | - | aborted |

`~WebhookActor` frees `update_map_`, `queue_updates_`, `queues_`, `ssl_ctx_` on scheduler 2; `tear_down` subtracts the
remaining connections from `total_connection_count_`; `connections_` (ActorOwn) hang up their connection actors.

#### 7.12 Local mode vs non-local mode

| Aspect | Non-local | `--local` |
|---|---|---|
| URL scheme | HTTPS only | HTTP or HTTPS |
| Port | 443, 88, 80, 8443 | any |
| Target IP | IPv4, not reserved (also for `ip_address`) | any valid IPv4/IPv6 incl. loopback/private |
| `max_connections` | default 40, max 100 | default 100, max 100000 |
| Answer parsing, retries, reply methods | identical | identical |

Switching an existing `--dir` from local to non-local mode makes restored HTTP/local webhooks fail in `start_up`
before verification, so they are deleted from `webhooks_db.binlog` at the first start (code path: `on_error` ->
`webhook_closed(error)` -> `on_webhook_closed` erase; probe: after restarting a local-mode `--dir` without `--local`,
the log shows `Webhook closed: [Error : 0 : An HTTPS URL must be provided for webhook], webhook_query_type = verify`
and `getWebhookInfo` returns `url: ""`).

Both modes use `prefer_ipv6 = false` for DNS; in local mode an AAAA-only host or an IPv6 `ip_address`/URL literal
works, in non-local mode it fails with "IPv6-only addresses are not allowed". In local mode `Client::do_send` also
skips the per-bot flood checks for webhook-reply queries (they are skipped for all queries there).

### Actors, threads and lifetimes (which scheduler/thread, actor ownership ActorOwn/ActorShared/ActorId, who creates/destroys what, message passing via send_closure/promises)

| Actor / work | Scheduler | Created by | Owner / link |
|---|---|---|---|
| `Client` | 4 (client) | `ClientManager` | `ActorOwn` in `ClientInfo` |
| `WebhookActor` | 4 (inherits the Client's `ActorContext`, so logs carry the bot tag and CPU is attributed to the bot) | `Client::finish_set_webhook` via `td::create_actor` | `Client::webhook_id_` (`ActorOwn`); back link `ActorShared<Callback> callback_` with link token = `webhook_generation_` |
| `HttpOutboundConnection` "Connect:<id>" | created on 4; migrates to 7 when the answer must be saved to a file and then stays there | `WebhookActor::create_connection(fd)` | `Connection::actor_id_` (`ActorOwn`); back link `ActorShared<HttpOutboundConnection::Callback>(webhook, id)` |
| `HttpProxy` | 4 | `WebhookActor::create_connection()` | `pending_sockets_` (`ActorOwn<>`); reports through a plain `ActorId` in its callback |
| `GetHostByNameActor` | 0; resolvers on 8 | `main` | `ClientParameters::get_host_by_name_actor_id_` (`ActorId`) |
| SSL context creation, certificate copy/unlink | 10 (`run_on_scheduler`) | WebhookActor / Client | result via `send_closure` |
| TQueue forget/clear, webhooks_db writes | binlog work on 9 | `TQueue`/`ConcurrentBinlog` | shared via `SharedData` |
| freeing big containers, HTTP responses | 2 (`destroy_on_scheduler*`) | WebhookActor | - |

Message flow: `Client` -> `WebhookActor`: `update` (each queued update, `send_closure` to a possibly empty
`webhook_id_` is a silent no-op), `close` (later), `pause`/`resume` (fork). `WebhookActor` -> `Client`:
`webhook_verified`, `webhook_success`, `webhook_error`, `webhook_closed`, `send` (reply methods). Since both actors run
on scheduler 4, `send_closure` may execute the callee synchronously (TDLib immediate send when the target is idle);
code in callbacks must not assume it runs after the caller returns (the target must be idle with an empty mailbox,
`Scheduler::get_actor_sched_id_to_send_immediately`; `send_closure_later` always queues). `start_up` of a new actor is
always queued (`register_actor_impl` sends `Event::start()` with `send_later`), which is why
`finish_set_webhook` can store `webhook_set_query_` *after* `create_actor` and still get the immediate
`webhook_verified` of a `from_db` actor. Only `webhook_verified` checks the generation;
the others (and `Client::hangup_shared`) rely on the old actor having been closed or released before a new one is
created.

`SharedData::tqueue_`, `event_buffer_` and `query_list_` are single-thread structures; `WebhookActor` must stay on the
client scheduler.

### State and persistence (in-memory state, on-disk files, formats)

* In `Client`: the `webhook_*` fields listed above (not persisted except via `save_webhook`); last error, retry state
  and warnings are lost on server restart and on a graceful restart (new `Client`).
* In `WebhookActor`: the schedule (7.5), connections, DNS state (`ip_address_`, `ip_generation_`,
  `next_ip_address_resolve_time_`), `last_success_time_`, `first_error_410_time_`, `last_error_*` (for log lines),
  pause state (fork). Nothing is persisted; the TQueue is the source of truth (an update is removed only after 2xx or
  expiry/drop).
* Process-wide: `WebhookActor::total_connection_count_` (static atomic), exported as `active_webhook_connections` on
  `/` stats and `tgbotapi_webhook_connections` on `/metrics`.
* On disk: `<dir>/webhooks_db.binlog` (format in 7.9; contains secret tokens and URL credentials; append-only binlog,
  so erased values stay readable in the file until compaction); `<dir>/<token>[:T]/cert.pem`
  (`Client::get_webhook_certificate_path` = `dir_ + "cert.pem"`; `:` becomes `~` in `dir_` if the file system rejects
  colons, `allow_colon_in_filenames_`; custom certificate, unlinked in `Client::webhook_closed` on scheduler 10 before
  `on_webhook_closed`); webhook updates live in `<dir>/tqueue.binlog` (section 6).
  The `/` stats page prints each bot's webhook URL (including any `user:pass@`).

### Errors, limits and flood control

| Item | Value / behaviour | Where |
|---|---|---|
| setWebhook rate | 1 per second per bot for non-empty URL, external queries; 429 `WebhookChangeFlood` | `process_set_webhook_query` |
| Concurrent setWebhook | previous pending one: 409 (delayed 3 s if repeated, `fail_query_conflict`); during certificate copy: 429 | same |
| getUpdates with a webhook | 409 "Conflict: can't use getUpdates method while webhook is active; ..." (also while set/delete is pending) | `process_get_updates_query` |
| URL | `parse_url`, http/https only, default https; no length check (header limit 4096 B, see Pitfalls) | `do_set_webhook`, `HttpHeaderCreator` |
| secret_token | <= 256 bytes, base64url alphabet | `do_set_webhook` |
| certificate | <= 3 MiB (`MAX_CERTIFICATE_FILE_SIZE`); copy failure 500 | `do_set_webhook` |
| max_connections | clamp to [1, 100] (local [1, 100000]) | `get_webhook_max_connections` |
| Loaded queues | `2 * max_connections` distinct ordering keys | `load_updates` |
| New connections | pending mode: 1 conn, 1 per 2 s; active: burst 10, 20/s | `start_up`, `create_new_connections` |
| Answer timeout | 60 s idle timeout of `HttpConnectionBase` (`live_event` at `write_ok`), also closes idle keep-alive connections | `create_connection` |
| Answer body | args <= 1 MiB (else 413 -> connection error, update retried), multipart <= 50 files, other bodies to temp files (<= 4000 MiB); framing only by Content-Length or chunked | `HttpReader` |
| Retry | Retry-After (integer seconds only) clamped to 3600, per update queue; exponential 2..64 s then random 60-120 s; first failure immediate | `on_update_error`, `HttpQuery::get_retry_after` |
| Drop | when next attempt would be after `expires_at`; metric `tgbotapi_bot_webhook_dropped_updates_total` | `on_update_error` |
| 410 Gone | webhook deleted on a 410 that comes > 23 h after the first one, with no other HTTP answer in between | `handle` |
| DNS | re-resolve 30-33 min; resolver cache 29 min / errors 5 min | `on_resolved_ip_address`, `GetHostByNameActor` |
| Proxy CONNECT | 10 s timeout | `TransparentProxy` |
| Warnings | log at 50, 100, 200... pending; `setBotUpdatesStatus` at >= 200 pending, every 30 s | `load_updates`, `Client::webhook_error` |

Error strings seen by the bot: see 7.1-7.4 and 7.7. `getWebhookInfo.last_error_message` examples: "Wrong response from
the webhook: 500 Internal Server Error", "Connection refused" (probe), "Read timeout expired", "Not Implemented"
(probe, garbage instead of a status line), "Can't connect to the webhook", "Can't create an SSL context: ...", SSL
errors. "Webhook connection closed" itself is never shown: it is only the retry reason passed to `on_update_error`
(and the metric label source).
Note an oddity of `HttpConnectionBase`: on a parse error of the *answer* it writes an HTTP error status line back to
the webhook server before closing.

### Interfaces with other components (inbound/outbound calls)

Inbound:
* HTTP API -> `ClientManager::send` -> `Client::send` -> `on_cmd` -> `process_set_webhook_query` /
  `process_get_webhook_info_query`.
* `ClientManager::start_up` / `send` / `finish_restart` -> internal restore `setWebhook` (7.9).
* `Client::add_update_impl` -> `WebhookActor::update` (if `webhook_url_` set, else long-poll wakeup).
* `Client::restart` / `cancel_restart` -> `pause` / `resume`; `Client::on_closed` -> `webhook_id_.reset()`.

Outbound:
* `SharedData::tqueue_`: `get_head`, `get`, `forget`; `Client::clear_tqueue`: `clear`; `get_size` for pending counts.
* `SharedData::webhook_db_`: `set`/`erase` (Client), `get`/`get_all`/`erase` (ClientManager).
* `GetHostByNameActor::run`, `SslCtx::create`, `SslStream::create`, `SocketFd::open`, `HttpProxy`,
  `HttpOutboundConnection::write_next_noflush`/`write_ok`.
* `BotMetrics::on_webhook_result`, `on_webhook_update_dropped` (fork); `BotStatActor`/metrics for reply queries
  (through `Client::send`).
* TDLib: `setBotUpdatesStatus` (warnings), `setOption("xallowed_update_types")` (`update_allowed_update_types`).
* `ClientManager::get_stats` (`ServerBotInfo::webhook_*`) and `/metrics` read webhook data.

### Changes of this fork in this area (vs upstream e3e9dd8)

| File | Change |
|---|---|
| `WebhookActor.h/.cpp` | Constructor takes `std::shared_ptr<BotMetrics>`; `on_update_ok` -> `on_webhook_result(Ok, latency)`; `on_update_error` -> `on_webhook_result(ConnectionClosed or HttpError, latency)`, drop -> `on_webhook_update_dropped()`; new `pause(Promise)`, `resume()`, `check_paused()`, `get_sending_update_count()`, fields `is_paused_`, `pause_promise_`; `loop` skips `send_updates` while paused, returns right after `stop()`, ends with `check_paused()` |
| `Client.cpp/.h` | Restart integration (7.10): `restart`, `on_webhook_paused`, `cancel_restart`, `can_finish_restart_pause`, `check_restart` webhook-generation check, `can_restart` excludes active setWebhook; three `set_retry_after_error(1)` became `set_retry_after_error(1, QueryFailReason::WebhookChangeFlood)`; `metrics_` passed to `WebhookActor` |
| `ClientManager.cpp` | `finish_restart` re-sends the webhook restore query before delayed requests |
| `BotMetrics.*`, `ClientManagerMetrics.cpp` | `tgbotapi_bot_webhook_deliveries_total{result}`, `..._response_seconds_total`, `..._dropped_updates_total`, `tgbotapi_webhook_connections`, `tgbotapi_bot_info{webhook}`; reason `set_webhook_flood` |
| `test/restart/restart_test.py` | `Hook` test webhook; scenarios `webhook`, `webhook_change`, `metrics` ([VERIFICATION.md](../../VERIFICATION.md)) |

User docs: [RESTARTS.md](../../RESTARTS.md) "How a restart works", [METRICS.md](../../METRICS.md)
"Updates and webhook", README "Security" (local mode can target the internal network; `webhooks_db.binlog` holds
secrets).

### How to extend (concrete recipes: exactly which places to touch, in order, for typical modifications in this area)

**A. New persisted setWebhook parameter** (e.g. a per-bot answer timeout or extra header):
1. `Client.h`: add `webhook_<x>_`.
2. `Client::process_set_webhook_query`: compute `new_<x>` (empty for deleteWebhook) and add it to the "not modified"
   condition, otherwise changing only `<x>` answers "Webhook is already set".
3. Validation: errors returned from `Client::do_set_webhook` come after the old webhook was already closed (7.1);
   to keep the old webhook on invalid input, validate in `process_set_webhook_query` before `webhook_generation_++`.
4. `Client::finish_set_webhook`: assign from `query->arg(...)`; pass to the `WebhookActor` constructor
   (`WebhookActor.h/.cpp`: parameter, `const` member, use it).
5. `Client::on_webhook_closed`: reset it.
6. `Client::save_webhook`: emit `#<tag><value>/` **before** the URL; the value must not contain `/`.
7. `ClientManager::get_webhook_restore_query`: parse the tag at the same relative position (parsing is order-sensitive,
   `try_skip` in sequence); emit an arg with the same name as the public parameter (or handle `is_internal()` like
   `fix_ip_address`).
8. `JsonWebhookInfo::store` if it must be visible; README/docs.
9. Downgrade note: an older binary stops parsing at the first unknown `#tag` and takes the rest (`#x.../.../https://...`)
   as the URL; `parse_url` then fails ("URL host is empty"), the internal restore query fails with "invalid webhook
   URL" in `do_set_webhook` and the bot silently runs **without** its webhook, while the entry stays in the DB (no
   actor was created, so nothing erases it).
10. The internal restore query also goes through `process_set_webhook_query`/`do_set_webhook`, so the validation must
    accept the persisted form of the value (it skips the setWebhook rate limit and the flood checks of `do_send`).
11. Test: copy `scenario_webhook` in `test/restart/restart_test.py` (offline, `--local`, `Hook`).

**B. New outgoing HTTP header**: `WebhookActor::send_update` (`hc.add_header`). Mind the 4096-byte header buffer.

**C. Retry/backoff or drop policy**: `WebhookActor::on_update_error` (+ constants in `WebhookActor.h`). Keep
`queues_.emplace` for every non-dropped failure and `drop_event` otherwise; never leave an update out of both.
For a server option: field in `ClientParameters`, option in `telegram-bot-api.cpp` (unit suffix in the name, see
README), read via `parameters_`.

**D. Answer timeout / connection limits**: `create_connection(fd)` arguments (`idle_timeout` 60, `max_files` 50,
`max_post_size` 0), flood limits in `start_up`, `need_connections` logic in `create_new_connections`,
`max_loaded_updates_` in `start_up`.

**E. Allow/forbid methods in webhook answers**: the method filter in `WebhookActor::handle`. A reply query's `token()`
is only the bot id (today `Query::token()` is read only by `ClientManager::send` routing and the `Query` log printer,
and reply queries bypass `ClientManager`) and its promise is empty - new code must not rely on either.

**F. New update type with its own ordering**: in `Client`, call `add_update(type, json, timeout,
<id> + (static_cast<int64>(K) << 33))` with an unused `K` (upstream/master already uses 16 for widget queries; pick
well above to avoid merge collisions); 0 means unordered. `allowed_updates` persistence stores `1 << UpdateType` bits
(`#allow`), so only append to `UpdateType`.

**G. New delivery metric**: `BotMetrics.h` (enum value before `Size` + counters), `BotMetrics.cpp`
(`WEBHOOK_RESULT_NAMES` with its `static_assert(has_all_names...)`, `declare_metrics`, `write_metrics`), call from
`on_update_ok`/`on_update_error`/`handle`; `METRICS.md`; extend `scenario_metrics`.

**H. Fixing the long-URL stall** (if desired): reject in `do_set_webhook` when `HttpHeaderCreator` for the request
line + Host + auth + secret would exceed 4096, or in `send_update` re-insert the queue / close the webhook instead of
returning after `queues_.erase`.

### Pitfalls, invariants and upstream-merge hotspots

* **Failed setWebhook deletes the current webhook** (7.1, probe). Any "validate before replace" change must move
  checks from `do_set_webhook`/`WebhookActor::start_up` into `process_set_webhook_query`.
* **"Webhook was set" != reachable** (7.2, probe); tests must poll `getWebhookInfo` or the hook, not trust the answer.
* `Retry-After` from the bot's server is per update queue, not a global pause: other chats keep receiving updates.
* **Long URL stall** (probe): a URL whose request header exceeds 4096 bytes is accepted ("Webhook was set") but
  `send_update` fails with "URL is too long" after erasing the queue from `queues_`; no error is reported, nothing is
  delivered, `pending_update_count` stays (6 of 6 in the probe) until the webhook is changed. Because the header also
  contains `Content-Length`, a URL just under the limit can stall only the queues whose update body has a longer
  decimal length (inferred).
* **Restored HTTPS webhook without a usable SSL context** (missing/corrupt `cert.pem`) is verified but never connects
  and never retries (7.3); only `last_error_message` shows it.
* **Answers without `Content-Length`/chunked** poison the next answer on the same keep-alive connection (7.7, probe);
  a 2xx answer with a >1 MiB JSON/form body is never acknowledged (413 before `handle`).
* **A `webhooks_db` entry is not a webhook**: URL-less entries (`#maxc0/#allow<N>/`) exist for polling bots (7.9,
  probe); code that counts or migrates webhooks from the DB must skip an empty URL.
* Unordered updates (queue id 0) may be delivered out of order after a retry (7.5, probe).
* Invariant: a queue id is in `queues_` iff its head update is loaded and not in flight; `drop_event` CHECKs that the
  dropped event is the head of its queue; `connection.event_id_` non-empty iff a request is in flight on it. Breaking
  these hits `CHECK`s or wedges a chat.
* At-least-once delivery: anything aborted by `close`/`hangup`/shutdown is re-sent from `TQueue::get_head`; only
  graceful restarts pause first. Plain server shutdown can duplicate in-flight updates.
* The loaded cap counts queues, so one chat with a deep backlog loads all its updates into memory.
* `connections_` and `pending_sockets_` are `td::Container`s whose `size()` `create_new_connections` compares with
  `need`; it is exact only with td-patch 0002. With stock TDLib a slot retired after 16,777,215 connections (weeks for
  a busy bot whose webhook server closes every connection, at most 20 new connections/s) counts as a connection
  forever: one connection fewer is opened, none when `need` is 1 (pending mode, `max_connections` 1, one loaded
  queue), so delivery stops silently until the `WebhookActor` is recreated. `tear_down` subtracts it from
  `total_connection_count_` a second time (it was subtracted when the connection was erased), so
  `active_webhook_connections` and `tgbotapi_webhook_connections` become one too low per retired slot and the unsigned
  counter wraps below 0. Reproduced with a slot that overflows after 255 releases (VERIFICATION.md): 255 of 300 updates
  were delivered without an error, and the metric was -1 after `deleteWebhook`.
* `on_connection_error` only records the error; the retry happens on `hangup_shared` -> `handle(nullptr)`.
  `handle` is also called with a null response, so every new branch must handle `response == nullptr`.
* `handle` destroys the response on scheduler 2 and moves containers into the reply `Query`; temp files of a reply
  without a `method` are deleted by `~HttpFile` there.
* After verification DNS errors and reserved IPs are silently ignored (old IP kept) - good for SSRF, but a host that
  really moved to an IPv6-only address keeps failing without a clear error.
* Restored webhooks are verified without any network check, so a restore never fails because the endpoint is down,
  but a mode switch (local -> non-local) or `--filter` change deletes DB entries permanently.
* `webhook_success`/`webhook_error`/`webhook_closed`/`send` don't check the link token; correctness relies on the old
  actor being closed (`close` moves `callback_`) or released (`hangup`) before a new one sends anything.
* `send_closure` between Client and WebhookActor can run synchronously (same scheduler).
* `--proxy` is resolved once at start; HTTPS prefix is accepted but the proxy is always plain HTTP CONNECT without
  credentials.
* Custom certificate replaces the system trust store; a CA-signed leaf uploaded as `certificate` is probably not
  enough to verify a chain (unverified).
* The persisted `#allow` value is a numeric `UpdateType` bitmask: reordering `UpdateType` corrupts restored filters (also the
  TDLib option `xallowed_update_types`).
* Upstream-merge hotspots (upstream/master vs e3e9dd8): `run_on_scheduler` lambdas changed from `(td::Unit)` to `()`
  in `WebhookActor::start_up`, `Client::webhook_closed`, `Client::do_set_webhook` (comes with the TDLib update);
  `JsonWebhookInfo` switched to `json_store_bytes`; new update types with queue tag 16; the fork-modified `loop`,
  constructor signature (metrics) and `process_set_webhook_query`/`do_set_webhook` (`QueryFailReason`) conflict with
  any upstream edit there.

### Open questions

* Is the long-URL stall (`send_update` returning after `queues_.erase`) known upstream? Should the fork fix it (recipe
  H)? Not reported anywhere in logs above `VLOG(webhook)`.
* (Resolved by code reading) A partially received answer does **not** extend the 60 s timeout: in
  `HttpConnectionBase` `live_event()` is called only in `start_up`, `write_ok`, after a complete parse, after a parse
  error and in `on_finish_migrate` (so a migration to scheduler 7 does restart the timer). Not probed with a
  trickling server.
* (Resolved by probe, 7.7) Answers without `Content-Length`/chunked encoding: the body is ignored; with keep-alive the
  leftover bytes break the next answer on that connection; with HTTP/1.0 or `Connection: close` the connection is
  closed after the answer anyway, so only the body is lost.
* Webhook-reply queries bypass `ClientManager`: during a restart's Draining phase they are not delayed like HTTP
  requests. With the webhook paused no reply can arrive then, but a fork change that resumes sending earlier would
  break this assumption (unverified that no other path sends replies during Draining).
* CA-signed certificate uploaded as `certificate` (no `X509_V_FLAG_PARTIAL_CHAIN`) - expected to fail verification
  (unverified).

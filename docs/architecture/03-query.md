## 3. Query objects and the request lifecycle

### Purpose and scope

This section covers one Bot API request from the moment `HttpConnection` turns a parsed `td::HttpQuery` into a
`Query` until the JSON answer is written back, with the focus on the parts every new method or modification touches:

* `telegram-bot-api/Query.{h,cpp}`: `Query`, `PromiseDeleter`/`PromisedQueryPtr`, `answer_query`, `fail_query`,
  `JsonQueryOk`, `JsonQueryError`, `Query::set_retry_after_error`, query statistics, `QueryFailReason` (fork, defined
  in `BotMetrics.h`).
* Query producers: `HttpConnection::handle` (HTTP), `ClientManager::get_webhook_restore_query` (internal),
  `WebhookActor::handle` (method call returned in a webhook response).
* `Client` dispatch: `Client::send`/`send_delayed`/`do_send`, `cmd_queue_`, `loop`, `on_cmd`, the `methods_` table,
  the `process_*_query` contract, the `check_*`/`send_request`/`TdQueryCallback` continuation style, all containers
  that park queries, `fail_query_with_error` (TDLib error -> Bot API error), `fail_query_closing`,
  `fail_query_flood_limit_exceeded`, `fail_query_conflict`.
* Input files: multipart uploads, `attach://`, remote file ids/URLs, `file://` in `--local` mode, and how temp files
  live and die with the `Query`.
* An end-to-end trace of `sendMessage`.

Out of scope (see other sections): HTTP parsing limits, URL grammar, thread map, `HttpInboundConnection` mechanics
(section 1, `01-process-http.md`); token checks, per-IP/global flood control for new bots, restart queueing and
`on_query_abandoned` (section 2, `02-client-manager.md`); updates/getUpdates/webhook delivery and JSON object
serialization of Telegram types (later sections). Fork docs: README.md "Changes of this fork", METRICS.md (request
metrics and `reason` labels), RESTARTS.md (queries delayed during restarts).

Facts marked "(probe)" were confirmed against a Release build of cbd8511 with
`-v 3` logging (some of them with `--local` and a bot marked authorized by `restart-test-fake-auth`, without network);
everything else is from code at cbd8511.

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| telegram-bot-api/Query.h | `Query` (`td::ListNode`), `Query::State {Query, OK, Error}`, accessors `token/method/arg/has_arg/args/get_header/file/files/files_size/is_internal/is_test_dc`, `set_ok/set_error/set_retry_after_error`, fork `set_stat_method_id/set_fail_reason/get_stat_method_id` | The request object: owns all request bytes, the answer and the stats hooks |
| telegram-bot-api/Query.h | `PromiseDeleter`, `using PromisedQueryPtr = std::unique_ptr<Query, PromiseDeleter>` | "Answer on destruction" smart pointer: deleting it hands the `Query` to the producer's promise |
| telegram-bot-api/Query.h | `answer_query<Jsonable>(result, query, description)`, `fail_query(code, description, query, parameters)` | The two canonical ways to finish a query |
| telegram-bot-api/Query.h/.cpp | `JsonQueryOk<T>`, `JsonQueryError`, `JsonParameters`, global `empty_parameters` | Envelope `{"ok":...}` serialization |
| telegram-bot-api/Query.cpp | `Query::Query`, `~Query` (in .h), `get_peer_ip_address`, `query_size`, `files_size`, `files_max_size`, `send_request_stat`, `send_response_stat`, `operator<<(StringBuilder&, const Query&)` | Construction bookkeeping, IP, sizes, stats, log format |
| telegram-bot-api/BotMetrics.h (fork) | `enum class QueryFailReason` | Failure reason used only for metrics label `reason` |
| telegram-bot-api/Stats.h | `ServerBotStat::Request/Response` (fork extends `Response`), `BotStatActor::add_event`, `get_active_request_count`, `get_active_file_upload_*` | Per-bot and server request accounting; active counters drive server flood control and restarts |
| telegram-bot-api/HttpConnection.{h,cpp} | `HttpConnection::handle`, `on_query_finished`, `send_response`, `send_http_error`, fork `token_`/`method_`/`hangup` | Creates the query, receives it back, writes the HTTP answer |
| telegram-bot-api/ClientManager.cpp | `ClientManager::send`, `get_webhook_restore_query`, fork `send_restart_queries`, `fail_restart_queries` | Routing; internal queries; restart queue |
| telegram-bot-api/WebhookActor.cpp | `WebhookActor::handle` | Turns a 2xx webhook response with `method` into a `Query` sent to `Client::send` |
| telegram-bot-api/Client.h | `Client::send` (override of `WebhookActor::Callback::send`), `send_delayed`, `do_send`, `on_cmd`, static `methods_` (`FlatHashMap<string, Status (Client::*)(PromisedQueryPtr &)>`), `TdQueryCallback`, `handlers_` (`td::Container<unique_ptr<TdQueryCallback>>`), query-parking members | Dispatcher and state |
| telegram-bot-api/Client.cpp | `init_methods` (~L228), `get_method_stat_id` (~L434), `is_local_method` (~L479), `TdOn*Callback` classes (75 of them, e.g. `TdOnSendMessageCallback` ~L6952, `TdOnOkQueryCallback` ~L7297, `TdOnCheckChatCallback` ~L7359), `do_send` (~L8999), `loop` (~L9029), `check_user/check_chat/check_chat_access/check_message_topic/check_reply_parameters` (~L9132-9640), `send_request`/`do_send_request` (~L9720), `on_update` (~L9891), `on_result` (~L10313), `on_closed` (~L10332), `get_input_file` (~L11153-11200), `on_message_send_succeeded/failed` (~L14052), `on_cmd` (~L14140), `process_send_message_query` (~L14386), `do_send_message` (~L17762), `get_send_message_query_id` (~L17849), `fail_query_conflict/closing/flood_limit_exceeded`, `get_closing_error` (~L17924-17990), `fail_query_with_error` (~L83) | Line numbers at cbd8511 |
| td/tdnet/td/net/HttpQuery.h, HttpFile.{h,cpp}, HttpReader.cpp | `HttpQuery` (container_/args_/headers_/files_), `HttpFile` (temp file deleted in dtor), `HttpReader::parse_json_parameters`, `delete_temp_file` | Raw material of a `Query` |
| td/td/telegram/ClientActor.h, TdCallback.h | `td::ClientActor::request(id, Function)`, `td::TdCallback::on_result/on_error` | TDLib request API used by `Client` |

### How it works (step-by-step data/control flow)

#### 3.1 The `Query` object

Fields (Query.h): `state_` (`Query` -> `OK`/`Error`, one-way), `shared_data_`, `start_timestamp_` (`Time::now()` in
the constructor), `peer_ip_address_`, `stat_actor_` (`ActorId<BotStatActor>`, empty until `set_stat_actor`), fork
`stat_method_id_`, `fail_reason_`; request: `container_` (`vector<BufferSlice>` that owns every byte),
`token_` (`Slice`), `is_test_dc_`, `method_` (`MutableSlice`), `args_`/`headers_` (`vector<pair<MutableSlice,
MutableSlice>>`, all slices point into `container_`), `files_` (`vector<td::HttpFile>`), `is_internal_`; response:
`answer_` (`BufferSlice`), `http_status_code_`, `retry_after_`.

Constructor `Query::Query`:
1. Moves all buffers in; if `method` is empty uses `arg("method")` (so `POST /bot<token>/` with `method=...` works).
2. `td::to_lower_inplace(method_)`: lower-cases **the underlying buffer**; when the method came from the `method`
   argument, that argument's value is lower-cased too (probe: log shows `{[method:getme]}` for body
   `{"method":"GETME"}`).
3. Logs `Query <ptr>: <query>` at INFO (`operator<<`: `[bot<token padded>][time:..][method:..]{[k:v]...}` + files;
   keys > 128 and values > 4096 bytes are truncated; the token is logged in clear).
4. If `shared_data_` is set: `query_count_++`; unless the method is `getupdates`, `query_list_size_++` and the query is
   linked into the intrusive list `SharedData::query_list_` (walked by `ClientManager::dump_statistics` to print the
   oldest pending requests).

Destructor (`~Query` in Query.h), all of it only `if (shared_data_)`: `query_count_--`, `query_list_size_--` if
linked (`ListNode` base unlinks itself), then `Scheduler::destroy_on_scheduler(get_file_gc_scheduler_id() = 2,
container_, args_, headers_, files_, answer_)`: big buffers are freed and **`HttpFile` destructors unlink the temp
upload files** on scheduler 2. A `Query` built with a null `shared_data` (no producer in the code does this) is not
counted and frees its buffers/temp files synchronously in the destroying thread.

Argument model (all lookups are linear `std::find_if`, first match wins):

| Accessor | Returns | Notes |
|---|---|---|
| `has_arg(key)` | bool | true even for an empty value |
| `arg(key)` | `MutableSlice` (empty if missing) | mutable view into `container_`; helpers mutate it in place (below) |
| `args()` | all pairs, in arrival order | used only by `operator<<` (logging); `WebhookActor`/restore code build the vector before construction |
| `get_header(key)` | `Slice` | header names are lower-cased by `HttpReader` (section 1); used for `x-real-ip` |
| `file(key)` / `files()` | `const HttpFile *` / all | matched by multipart `field_name` |
| `files_size()` / private `files_max_size()`, `query_size()` | int64 | `query_size` = sum of `container_` buffer sizes (request bytes, excluding uploaded files) |
| `get_peer_ip_address()` | string | TCP peer if valid and not reserved, else header `x-real-ip` |

Where argument values come from (td `HttpReader`, details in section 1): URL query string, urlencoded body,
multipart non-file fields, and JSON bodies. For a JSON object body (`HttpReader::parse_json_parameters`) each
top-level string value is JSON-unescaped in place; **every non-string value is kept as raw JSON text**: objects,
arrays, numbers, `true`, and `null` become the strings `{...}`, `[...]`, `123`, `true`, `null` (probe: body
`{"chat_id":1,"reply_markup":{"inline_keyboard":[]},"disable_notification":true,"x":null}` logged as
`[chat_id:1][reply_markup:{"inline_keyboard":[]}][disable_notification:true][x:null]`). A JSON body that is a single
string becomes the argument `content`. This is why `Client` parses object-typed parameters with `json_decode(arg)`
regardless of the transport. Duplicate names: URL query-string arguments are appended before body arguments
(urlencoded, JSON and multipart alike), so with first-match lookup **the URL value wins** (probe: `?text=fromurl` plus
body `text=frombody` logged as `[text:fromurl][text:frombody]` for all three body types).

Value helpers in Client.cpp (static/const members taking `const Query *`): `to_bool` (~L10446: lower-cases the arg
**in place** (the trim only narrows its local slice), true for `true`/`yes`/`1` after trimming), `get_integer_arg(query, name, default, min, max)` (missing ->
default, garbage -> `to_integer` = 0, then clamped; never an error), `get_required_string_arg`, `get_user_id`,
`get_message_id`, `get_message_ids`, `get_user_ids`, `get_forum_topic_id`, `get_reply_markup` (json_decode of
`reply_markup`), `get_input_message_text`, `get_input_file`. `td::json_decode(MutableSlice)` decodes strings
**in place** (td `json_string_decode` writes into the source buffer), so a raw-JSON argument can be decoded only once.

#### 3.2 Answering: `PromisedQueryPtr`, `answer_query`, `fail_query`

```
PromisedQueryPtr = unique_ptr<Query, PromiseDeleter>
PromiseDeleter::operator()(Query *raw):  (called by unique_ptr::reset()/destructor when non-null)
    unique_ptr<Query> q(raw)
    if promise_ non-empty:
        if !q->is_ready(): q->set_retry_after_error(5, QueryFailReason::Dropped)   // never-answered query
        promise_.set_value(move(q))            // td::Promise::set_value also empties promise_
    else: q is simply destroyed (internal / webhook-originated queries)
~PromiseDeleter(): CHECK(!promise_)            // a deleter with a live promise must not die without a Query
```

| API | Effect |
|---|---|
| `answer_query(jsonable, move(query), description = {})` | `set_ok(json_encode<BufferSlice>(JsonQueryOk(result, description)))` then `query.reset()` -> HTTP 200 `{"ok":true,"result":<result>[,"description":"..."]}` |
| `fail_query(code, description, move(query), parameters = empty)` | `set_error(code, json_encode(JsonQueryError(code, description, parameters)))`, `query.reset()` -> HTTP `code`, `{"ok":false,"error_code":code,"description":"...",["parameters":{...}]}` |
| `query->set_retry_after_error(n, reason = None)` | `retry_after_ = n`, optional `fail_reason_`, then `set_error(429, {"ok":false,"error_code":429,"description":"Too Many Requests: retry after n","parameters":{"retry_after":n}})`. **Does not reset the pointer**: the answer is delivered when the owning `PromisedQueryPtr` goes out of scope |
| `Query::set_ok` / `set_error` | `CHECK(state_ == State::Query)`; store answer + code; `send_response_stat()` |

`JsonQueryError::store` writes `description` with `JsonRawString` (escaped byte-wise) when it is not valid UTF-8.
`parameters` is a `FlatHashMap<string, unique_ptr<VirtuallyJsonable>>`; in practice it carries `retry_after` or
`migrate_to_chat_id` (`check_chat_access`, group upgraded to supergroup). `json_encode` (td JsonBuilder.h) starts with
a 256 KiB (`1 << 18`) buffer from td's thread-local `StackAllocator` that grows on overflow
(`StringBuilder(..., use_buffer = true)`), so there is no answer size limit (individual serializers such as
`JsonUpdates` cap themselves).

The HTTP side (`HttpConnection`, section 1): the promise lambda does `send_closure(HttpConnection, on_query_finished,
unique_ptr<Query>)`; `on_query_finished` `LOG_CHECK`s the result is OK and calls `send_response(http_status_code(),
move(answer()), retry_after())`, which adds `Retry-After: n` only when `retry_after_ > 0` (i.e. only via
`set_retry_after_error`; a plain `fail_query(429, ...)` has neither the header nor `parameters`). Probe (per-IP flood
limit of a new bot): `HTTP/1.1 429`, `Retry-After: 3`,
`{"ok":false,"error_code":429,"description":"Too Many Requests: retry after 3","parameters":{"retry_after":3}}`.
The `Query` (with its temp files) is destroyed at the end of `on_query_finished`.

#### 3.3 Query producers

| Producer | Token / method | Promise | `is_internal` | Enters at | Stats |
|---|---|---|---|---|---|
| `HttpConnection::handle` | from URL `/bot<token>[/test]/<method>` (method may come from `arg("method")`) | lambda -> `HttpConnection::on_query_finished` | false | `ClientManager::send` | yes, once `Client::do_send` sets the stat actor |
| `ClientManager::get_webhook_restore_query` (~L769) | `<token>` from `webhooks_db` key (`:T` suffix -> test DC); method `setwebhook`; args rebuilt from the stored value (`cert/`, `#maxc`, `#ip`, `#fix_ip`, `#secret`, `#allow`, `url`); no headers, invalid `IPAddress()` | empty | **true** | three call sites: (a) `ClientManager::start_up` (~L755) for every `webhooks_db` entry -> `send_closure_later(ClientManager::send)`, i.e. through the normal token checks and Client creation; (b) `ClientManager::send` for a bot not in `token_to_id_` whose first method is not set/deleteWebhook -> `Client::send` queued before the triggering query; (c) fork, after a graceful restart (`finish_restart` path, ~L488) -> `Client::send` before `send_restart_queries` | no (no stat actor, no flood checks, no "too old" warning) |
| `WebhookActor::handle` (~L645) | token slice = bot user id only (`tqueue_id_ & (2^54-1)`), test DC = `tqueue_id_ >= 2^54`; method from response arg `method` (lower-cased in place), accepted unless empty, `setwebhook`, `deletewebhook`, `close`, `logout` or `get*`; carries the webhook **response's** args, headers, files and the webhook server's peer address | empty (answer discarded) | false | `send_closure(callback_, &Callback::send)` = `Client::send` directly (bypasses `ClientManager`, so no token check and no restart gating) | yes (counted under the bot's metrics, subject to server flood checks) |

Internal-query conventions (copy them when you create one): put every string into `containers` with
`add_string`, keep `MutableSlice`s pointing into those buffers, pass `shared_data`, `IPAddress()` and
`is_internal = true`, wrap with `PromiseDeleter(td::Promise<td::unique_ptr<Query>>())`.

#### 3.4 Dispatch inside `Client`

```
Client::send(q)            -> do_send(q, check_flood_limits = true)    // HTTP, webhook replies, restore queries
Client::send_delayed(q)    -> do_send(q, false)                        // fork: queries held during a TDLib restart
do_send:
  if !q->is_internal():
     q->set_stat_method_id(get_method_stat_id(method))                 // fork, metrics label
     q->set_stat_actor(stat_actor_)  -> BotStatActor::add_event<Request> (bot + server aggregate)
     if check_flood_limits && !local_mode && !is_local_method(method) && now > server start + 60 s:
        BotStatActor *stat = stat_actor_.get_actor_unsafe();  upm = 60 * minute update rate
        active requests > 1000 + upm                         -> fail_query_flood_limit_exceeded
        has files && active upload bytes > 2^32              -> fail_query_flood_limit_exceeded
        has files && active uploads > 100 + upm / 5          -> fail_query_flood_limit_exceeded
  cmd_queue_.push(q); loop()
loop: if was_authorized_ || logging_out_ || closing_: drain cmd_queue_ -> on_cmd(q)
      (before authorization queries wait in cmd_queue_; loop() is called again on
       authorizationStateReady / LoggingOut / Closing)
on_cmd(q, force = false):
  if TDLib alive && was_authorized_:
     "close":  if first_start_time_ > server start + 600 s and the bot is younger than 600 s
                  -> set_retry_after_error(rest, CloseFlood); else need_close_ = true, td_api::close
     "logout": clear_tqueue_ = true, td_api::logOut                  (both answered by TdOnOkQueryCallback)
  if logging_out_ || closing_ -> fail_query_closing(q)
  CHECK(was_authorized_)        // on_cmd is reachable only after authorization or while closing
  bot_user_ids_.unresolved_bot_usernames_.clear()
  it = methods_.find(method)   else fail_query(404, "Not Found: method not found")
  upload throttle (non-local, !force, files_size > 100000): see "Errors, limits"; may re-post
     on_cmd(q, force = true) through a SleepActor
  status = (this->*it->second)(q)
  if status is error -> fail_query_with_error(q, status.code(), status.message())
```

`is_local_method`: `close`, `logout`, `getme`, `getupdates`, `setwebhook`, `deletewebhook`, `getwebhookinfo`.
`methods_` has 188 entries including aliases (`kickchatmember` -> ban, `getchatmemberscount`,
`stopmessagelivelocation`, `setstickersetthumb`, `deletewebhook` -> `process_set_webhook_query`); `close`/`logout`
are not in it. Fork: `init_methods` then assigns metric ids 1..N to the sorted method names plus `close`/`logout`
(0 = `unknown`) in static `method_stat_ids_`/`method_stat_names_`.

**The `process_*_query(PromisedQueryPtr &query)` contract** (by-reference so validation errors can be returned
before the query is consumed):

| Outcome | What the function must do | What happens |
|---|---|---|
| synchronous validation error | `return td::Status::Error(400, "...")` without touching `query` | `on_cmd` -> `fail_query_with_error` (adds "Bad Request: " and lower-cases the first letter) |
| answered synchronously | `answer_query(..., std::move(query))` / `fail_query(...)` / `query->set_retry_after_error(...)`, then `return td::Status::OK()` | answer delivered when `on_cmd`'s by-value `query` dies (set_* case) or immediately (`reset`) |
| asynchronous | move `query` into a lambda / `TdQueryCallback` / container, `return td::Status::OK()` | someone must answer it later |
| `OK` returned, query neither moved nor answered | bug | `on_cmd` returns, `query` is destroyed -> `429 retry after 5`, reason `dropped` |
| error returned after answering or moving | bug | if `query` was moved or reset (`answer_query`, `fail_query`, moved into a lambda/callback), `on_cmd` passes a **null** `PromisedQueryPtr` to `fail_query_with_error`, which dereferences it (null-pointer crash, section 5); if it was answered in place (`set_retry_after_error`), `set_error` hits `CHECK(state_ == State::Query)` -> abort (row refined at synthesis) |

Continuation style: helpers take `PromisedQueryPtr query` by value plus an `OnSuccess` lambda with the query as its
last argument and either call `on_success(...)` synchronously (cache hit) or move both into a `TdOn*Callback` and
`send_request` a TDLib function. On failure they answer the query themselves. Main helpers: `check_user`,
`check_user_no_fail`, `check_chat` (`@username` -> `searchPublicChat`; numeric id from cache, else `getChat`;
`TdOnCheckChatCallback` maps errors with default message `chat not found`), `check_chat_access` (403/400 texts for
kicked/left/deleted/upgraded chats), `check_message_topic`, `check_reply_parameters`, `check_message(s)`,
`check_remote_file_id`, `check_business_connection(_chat_id)`, `check_bot_command_scope`, `resolve_sticker_set`,
`resolve_reply_markup_bot_usernames` / `resolve_inline_query_results_bot_usernames` (login-url bot usernames ->
`searchPublicChat`, queries parked in `pending_bot_resolve_queries_`), `get_chat_member`.

`send_request(f, handler)` (~L9720): if `closing_ || logging_out_` the handler is invoked **synchronously** with
`td_api::error(get_closing_error())`; else `do_send_request`: `id = handlers_.create(handler)`,
`send_closure(td_client_, &td::ClientActor::request, id, f)`. TDLib (scheduler 0) answers through the
`TdCallback` created in `Client::start_up`, which `send_closure_later`s `Client::on_result(id, result)` (both
`on_result` and `on_error`). `Client::on_result`: `id == 0` -> `on_update`; else take the handler from `handlers_`
(`CHECK` it exists), call `handler->on_result(result)`, erase it. A handler that returns without answering drops its
query (429/5, `dropped`) when the handler is destroyed. `do_send_request` is used directly for requests that must go
through even while closing (close/logOut, restart bookkeeping, fork statistics requests).

Where a query can be parked (each must be drained in `Client::on_closed`; fork restarts also wait for them in
`can_close_for_restart`):

| Member | Holds | Answered by | Drained on close |
|---|---|---|---|
| `cmd_queue_` | not yet dispatched queries | `loop` | `fail_query_closing` |
| `handlers_` (inside `TdOn*Callback`s) | queries waiting for a TDLib answer | the callback | TDLib answers every pending request before `authorizationStateClosed`: td/telegram/Td.cpp `Td::clear` -> `clear_requests` sends 500 "Request aborted" (401 "Unauthorized" when `destroy_flag_`, i.e. after logOut/key destruction), and requests arriving in `State::Close` get the same error at once; `Td::on_closed` sends `authorizationStateClosed` later through the same callback FIFO. Probe: a hanging `setMyName` answered `500 "Internal Server Error: request aborted"` on SIGTERM |
| `pending_send_message_queries_` (query_id -> `PendingSendMessageQuery{query, is_multisend, total/awaited_message_count, messages, error}`) + `yet_unsent_messages_` ((chat, temp msg id) -> query_id) + `yet_unsent_message_count_` (chat -> count) | send* queries after TDLib returned the temporary message(s) | `on_message_send_succeeded/failed` from `updateMessageSendSucceeded/Failed` | `fail_query_closing` |
| `yet_unsent_stories_` | postStory/repost queries | `on_story_send_succeeded/failed` | restart waits; not failed in `on_closed` (unverified whether TDLib always sends `updateStoryPostFailed` first) |
| `file_download_listeners_` (file_id -> queries) | getFile | `on_file_download` (from `updateFile` / download callback) | `fail_query_closing` |
| `pending_bot_resolve_queries_` | queries waiting for bot username resolution | `on_resolve_bot_username` | `fail_query_closing` |
| `long_poll_query_` | getUpdates long poll | `long_poll_wakeup`/`do_get_updates`; `abort_long_poll` -> 409 | forced wakeup |
| `webhook_set_query_` | set/deleteWebhook waiting for the old `WebhookActor` to close (`WebhookQueryType::Cancel`) or for the new one to verify (`Verify`) | `webhook_verified` ("Webhook was set"); `webhook_closed` -> `on_webhook_closed`: `Verify` -> 400 "Bad Request: bad webhook: ...", `Cancel` -> `do_set_webhook(query, true)`; a newer setWebhook fails it with 409 "Conflict: terminated by other setWebhook" via `fail_query_conflict` | `fail_query_closing` |
| `active_webhook_set_query_` | setWebhook while the certificate is copied on scheduler 10 | `on_webhook_certificate_copied` | `fail_query_closing` |
| `SleepActor` lambdas | delayed answers (flood 3 s, conflict 3 s, upload throttling) | the timer | independent of the `Client` (the upload-throttle lambda re-sends to `Client::on_cmd`; a dead `Client` drops it -> 429/5) |
| `ClientManager` `ClientInfo::restart_queries_` (fork, section 2) | queries arriving during a TDLib restart (max `MAX_RESTART_QUERIES` = 10000) | `send_restart_queries` -> `Client::send_delayed` | `fail_restart_queries` (429 retry 1, reason `restart_timeout` or `closing`); a full queue answers 429 retry 1 `restart_queue_full` at once |

#### 3.5 TDLib error -> Bot API error: `Client::fail_query_with_error` (~L83)

Inputs: `error_code`, `error_message` (TDLib `td_api::error` or a `td::Status` from a `process_*` function), optional
`default_message`. Steps:

1. `429`: parse `"Too Many Requests: retry after N"` (`get_retry_after_time`) -> `set_retry_after_error(N,
   TelegramFlood)`; unparsable -> `fail_query(500, original message)` + LOG(ERROR).
2. `code < 400` or `404` -> 400 (LOG(ERROR) if `< 200`, e.g. a `Status::Error("...")` without code = 0).
3. `403` whose message consists only of `[A-Z0-9_]` (a raw server constant) -> 400.
4. If the code is now 400: a non-empty `default_message` replaces the message (so the table below never matches when
   a default is given); then the table (the right column is the intermediate code/message; steps 5-6 then add the
   prefix, e.g. `USER_IS_BLOCKED` ends up as 403 "Forbidden: bot was blocked by the user"):

| TDLib message (400) | Bot API |
|---|---|
| `MESSAGE_NOT_MODIFIED` | 400 "message is not modified: specified new message content and reply markup are exactly the same as a current content and reply markup of the message" |
| `WC_CONVERT_URL_INVALID`, `EXTERNAL_URL_INVALID` | 400 "Wrong HTTP URL specified" |
| `WEBPAGE_CURL_FAILED` / `WEBPAGE_MEDIA_EMPTY` | 400 "Failed to get HTTP URL content" / "Wrong type of the web page content" |
| `MEDIA_GROUPED_INVALID` | 400 "Can't use the media of the specified type in the album" |
| `REPLY_MARKUP_TOO_LONG` | 400 "reply markup is too long" |
| `INPUT_USER_DEACTIVATED` | **403** "Forbidden: user is deactivated" |
| `USER_IS_BLOCKED` | **403** "bot was blocked by the user" |
| `USER_ADMIN_INVALID`, `File generation failed`, `CHAT_ABOUT_NOT_MODIFIED`, `PACK_SHORT_NAME_INVALID/OCCUPIED`, `STICKER_EMOJI_INVALID`, `QUERY_ID_INVALID`, `MESSAGE_DELETE_FORBIDDEN` | 400 with a human text |
| `RANK_CHANGE_FORBIDDEN`, `RANK_EMOJI_NOT_ALLOWED`, `RANK_INVALID` | 400 `TAG_...` for `setchatmembertag`, else `CUSTOM_TITLE_...` |

5. Prefix by final code: 400 "Bad Request", 401 "Unauthorized", 403 "Forbidden", 500 "Internal Server Error"
   (LOG(ERROR) unless the original message is `Request aborted`); **any other code** (406, 409, 420, ...) ->
   `fail_query(400, "Bad Request: " + message)` and LOG(ERROR) (except 406 `FROZEN_METHOD_INVALID`).
6. If the message already starts with the prefix it is used as is; otherwise `"<Prefix>: "` + message with the first
   letter lower-cased unless the second character is `_` or an upper-case letter (keeps `CHAT_ADMIN_REQUIRED`-style
   constants intact); an empty message gives just the prefix + LOG(ERROR).

Examples of the resulting texts: `Status::Error(400, "Message text is empty")` -> "Bad Request: message text is empty"
(probe); TDLib 500 "Request aborted" (pending requests of a closing instance) -> "Internal Server Error: request
aborted" without an ERROR log (probe); a TDLib request whose result is `nullptr` never reaches a callback as null:
td/telegram/Td.cpp `Td::send_result` replaces it by error 404 "Not Found", which becomes 400 "Bad Request: not Found".

`is_special_error_code(code)` = 401, 429 or >= 500: in multi-message sends (`on_message_send_failed`) such errors (and
406 / "Group send failed") are reported as is, other per-message errors are wrapped as `Failed to send message #k
with the error message "..."`.

Other error producers: `fail_query_closing` (reason `closing`, `get_closing_error`: logging out -> 401
"Unauthorized: invalid api-id/api-hash" if `API_ID_INVALID`, 429 retry after the authorization flood wait, 400
"Logged out" after `logOut`, else 401 "Unauthorized"; closing -> 500 "Internal Server Error: restart"; the text is
passed to `fail_query` **verbatim**, so `on_cmd`/`on_closed` answer "Logged out" while the same error delivered through
`send_request` -> handler -> `fail_query_with_error` becomes "Bad Request: logged out"),
`fail_query_conflict` (409, at most one per 3 s immediately, others delayed 3 s by a `SleepActor`),
`fail_query_flood_limit_exceeded` (`flood_limited_query_count_++`, answer **after 3 s** via `SleepActor` with 429
`retry_after` 60, reason `server_flood`).

#### 3.6 End-to-end trace: `sendMessage`

| # | Where (file : function) | Thread / scheduler | What happens |
|---|---|---|---|
| 1 | td `TcpListener` -> `HttpServer::accept` -> `HttpInboundConnection` (`HttpReader::read_next`) | 4 (6 if the body needs a temp file) | bytes -> `td::HttpQuery` (section 1) |
| 2 | `HttpInboundConnection::on_query` -> HttpConnection.cpp `HttpConnection::handle` | 4 | parse `/bot<token>[/test]/<method>`; fork sets `token_`, `method_`; `make_unique<Query>(...)`; `PromisedQueryPtr(query, PromiseDeleter(lambda))`; `send_closure(client_manager_, &ClientManager::send, q)` |
| 3 | ClientManager.cpp `ClientManager::send` | 4 | closing/token/filter checks, new-bot flood control + `create_client_actor` + webhook restore query, restart gating (section 2); `send_closure(client_, &Client::send, q)` |
| 4 | Client.cpp `Client::send` -> `do_send` | 4 | stat method id, `set_stat_actor` (Request event), server flood checks; `cmd_queue_.push`; `loop()` |
| 5 | `Client::loop` -> `Client::on_cmd` | 4 | wait for authorization; `methods_.find("sendmessage")` -> `process_send_message_query` |
| 6 | `process_send_message_query` (~L14386) | 4 | fast-path flood check (`yet_unsent_message_count_[chat_id] >= 310` -> `fail_query_flood_limit_exceeded`); `TRY_RESULT(get_input_message_text(query))` (`text` non-empty, `parse_mode`/`entities` -> `get_formatted_text`, `link_preview_options`); `do_send_message(inputMessageText, move(query))` |
| 7 | `do_send_message` (~L17762) | 4 | read `chat_id`, `message_thread_id`, `business_connection_id`, ephemeral params, `reply_parameters`, flags, `message_effect_id`, `direct_messages_topic_id`, suggested post, `reply_markup` (errors -> `fail_query_with_error(400, ...)`); `resolve_reply_markup_bot_usernames` |
| 8 | lambda: business path `check_business_connection_chat_id` -> `td_api::sendBusinessMessage` (`TdOnReturnBusinessMessageCallback`), else `check_reply_parameters` -> `check_message_topic` -> `check_chat(Write)` -> `check_chat_access` -> optional `getForumTopic`, reply `getMessage` | 4 (+ TDLib round-trips through `handlers_`) | each step may answer the query with an error and stop. `allow_paid_broadcast` is passed as `allow_unknown_user`: with it and no `message_thread_id`, a positive `chat_id` < 2^40 skips `check_chat` entirely (no `getChat`) |
| 9 | `on_success`: `yet_unsent_message_count_[chat_id]++` (>= 310 -> flood), `send_request(td_api::sendMessage(chat_id, topic, reply_to, send_options, reply_markup, content), TdOnSendMessageCallback(this, chat_id, query))` (or `sendEphemeralMessage`) | 4 | `handlers_.create`, `send_closure(td_client_, &td::ClientActor::request, id, f)` |
| 10 | td `ClientActor::request` -> `Td` -> td/telegram/Requests.cpp `Requests::on_request(id, td_api::sendMessage&)` -> `MessagesManager::send_message` | 0 (TDLib) | returns the temporary (pending) message synchronously via `Td::send_result`; network send continues in TDLib |
| 11 | `TdCallback::on_result` (in `Client::start_up`) -> `send_closure_later(Client::on_result)` | 0 -> 4 | fork: `TdCallback::check_context` first posts `Client::on_tdlib_context` when it sees a new TDLib actor context (CPU attribution, METRICS.md) |
| 12 | `Client::on_result` -> `TdOnSendMessageCallback::on_result` (~L6952) | 4 | error: decrement chat count, `fail_query_with_error`; ok: `get_send_message_query_id(query, false)` parks the query in `pending_send_message_queries_`, `on_sent_message` registers `yet_unsent_messages_[{chat, temp id}]` |
| 13 | TDLib `updateMessageSendSucceeded` (id 0) -> `Client::on_update` (~L9910) -> `on_message_send_succeeded` (~L14052) | 0 -> 4 | `add_message`, `extract_yet_unsent_message_query_id` (count--), `answer_query(JsonMessage(message_info, true, "sent message", this), move(query))`; failure path `updateMessageSendFailed` -> `on_message_send_failed` -> `fail_query_with_error` + `deleteMessages` of the failed message |
| 14 | `Query::set_ok` -> `send_response_stat` -> `BotStatActor::add_event<Response>` -> fork `BotMetrics::on_response` | 4 | stats/metrics, active request count-- |
| 15 | `query.reset()` -> `PromiseDeleter` -> lambda -> `send_closure(HttpConnection::on_query_finished)` | 4 | |
| 16 | `HttpConnection::send_response` | 4 | headers + body via `write_next_noflush`, `write_ok`; fork clears `token_`; `~Query` -> buffers/temp files freed on scheduler 2 |

For an upload (`sendDocument` multipart) the difference is in step 6 (`get_input_file(query, "document")` ->
`td_api::inputFileLocal(temp_file_name)`), step 5 (upload throttle) and the time between 12 and 13 (TDLib uploads the
file from the temp path on its own schedulers; the `Query` and thus the temp file stay alive in
`pending_send_message_queries_` until the send succeeds or fails).

#### 3.7 Input files

`Client::get_input_file(query, field_name, file_id, force_file)` (~L11173; the 3-argument overload uses
`file_id = arg(field_name)`):

```
if file_id non-empty:
   if --local and file_id starts with "file:/": path = get_local_file_path(rest)  -> inputFileLocal(path)
        get_local_file_path: "//abs" -> "/abs"; "/localhost/abs" -> "/abs"; then URL-decode ('+' kept)
        (so "file:///a/b" and "file://localhost/a/b" -> "/a/b"; "file:/a/b" -> relative "a/b")
        fork metrics: LocalPath with stat() size
   if file_id starts with "attach://": field_name = rest      (fall through to multipart lookup)
   else if !force_file: inputFileRemote(file_id)  (TDLib treats ids containing '.' as HTTP URLs;
        fork metrics: Url or FileId)
   (force_file && plain string: ignored -> multipart lookup under the original field name)
file = query->file(field_name)  -> inputFileLocal(file->temp_file_name)  (fork metrics: Upload with size)
else nullptr  (callers turn this into "There is no <x> in the request" etc.)
```

`force_file = true` is used where a file id or URL is not acceptable: thumbnails (`get_input_thumbnail`), chat/profile
photos (`get_input_chat_photo`, `setChatPhoto`), story content (`get_input_story_content`), `uploadStickerFile`, and
the legacy `tgs_sticker`/`webm_sticker` arguments; `InputSticker.sticker`, legacy `png_sticker` and
`setStickerSetThumbnail` accept file ids (`force_file = false`). Inside JSON objects (InputMedia, InputSticker, ...) the same function is called with
`field_name = Slice()` and the string from JSON, so only `attach://name` (or `file://` in local mode) can refer to an
upload. The webhook certificate is special: `get_webhook_certificate` takes file `certificate` or
`attach://...`, checks `MAX_CERTIFICATE_FILE_SIZE` (3 MiB) and copies it to `<bot dir>/cert.pem` on scheduler 10
(`td::copy_file`) because the temp file dies with the query.

Temp file lifetime: `HttpReader` creates `<temp-dir>/tdlib-server-tmpXXXXXX/<clean name>`; the `HttpFile` moves into
`Query::files_`; `~Query` ships `files_` to scheduler 2, where `HttpFile::~HttpFile` -> `HttpReader::delete_temp_file`
unlinks the file and removes the `tdlib-server-tmp*` directory (probe: after a synchronous 400 to a 200 KB
multipart `sendDocument`, both with `document=@file` and with `document=attach://xx`, `--temp-dir` was empty again).
TDLib gets only the path, so **the `Query` must outlive TDLib's use of the file**; every send/upload path parks the
query until TDLib reports completion.

#### 3.8 Local mode (`--local`) differences in this area

| Aspect | Non-local | `--local` |
|---|---|---|
| `file://` input files | treated as a remote file id/URL string | `inputFileLocal(<decoded path>)`; any path readable by the server process (no directory restriction in code) |
| Server flood control in `do_send` | active requests/uploads limits | skipped |
| Upload throttle in `on_cmd` (files > 100000 bytes) | applied | skipped |
| getFile size | `MAX_DOWNLOAD_FILE_SIZE` 20 MiB (`do_get_file`, `on_update_file`) -> 400 "file is too big" | unlimited |
| getFile `file_path` | relative to `<files-dir>/<token>/`, only if <= 20 MiB | absolute local path (`JsonRawString` if not UTF-8) |
| `max_connections` of setWebhook | 1..100 | 1..100000 |
| Global new-bot flood control | on after the first `ClientManager` timeout | off (section 2) |
| Upload size | no code limit except `HttpReader` 4000 MiB in either mode; the 50 MB limit of api.telegram.org is not in this code (unverified where it is enforced) | same |

#### 3.9 Query statistics and metrics

* `Query::set_stat_actor` (called once by `Client::do_send` for non-internal queries, or by the fork's
  `ClientManager` restart paths) sends `ServerBotStat::Request{query_size, file_count, files_size, files_max_size}`;
  `BotStatActor::add_event` forwards to the parent (server) `BotStatActor`; `on_event(Request)` increments
  `active_request_count_`, `active_file_upload_count_/bytes_`.
* `set_ok`/`set_error` -> `send_response_stat`: logs WARNING "Answer too old query ..." if answered >= 100 s after
  creation (not for internal queries); if a stat actor is set, sends `Response{ok, answer size, file_count,
  files_size}` + fork fields `method_id_`, `http_status_code_`, `fail_reason_`, `duration_`, `query_size_`;
  `BotStatActor::on_event(Response)` decrements the active counters (`CHECK >= 0`) and, for per-bot actors with
  `metrics_` set, calls `BotMetrics::on_response` (`tgbotapi_bot_requests_total{method,code,reason}`, duration,
  request/response bytes; `getupdates` excluded from the duration histogram). See METRICS.md.
* Queries answered before reaching `do_send` (ClientManager rejections, dropped while routed to a dead `Client`)
  have no stat actor and appear only in `tgbotapi_rejected_requests_total` (section 2) or nowhere.
* `QueryFailReason` values and who sets them: `TelegramFlood` (`fail_query_with_error` 429), `ServerFlood`
  (`fail_query_flood_limit_exceeded`), `WebhookChangeFlood` (setWebhook more than once a second / while a
  certificate is being copied), `CloseFlood` (`close` within 10 minutes of start), `Closing`
  (`fail_query_closing`; also `ClientManager::fail_restart_queries` from `cancel_restart`/`hangup_shared` when the
  server is closing or the `Client` stops while queries are delayed by a restart), `RestartQueueFull`, `RestartTimeout` (ClientManager restart queue), `Dropped` (`PromiseDeleter`). Labels
  in `BotMetrics.cpp` `FAIL_REASON_NAMES` (`static_assert` via `has_all_names` that the count equals
  `QueryFailReason::Size`); `WebhookChangeFlood` is labelled `set_webhook_flood`. Per-IP/global new-bot 429s from
  `ClientManager::send` have reason `none` and no stat actor (counted only in `tgbotapi_rejected_requests_total`).
* Input file metrics are recorded inside `get_input_file` at parse time (`BotMetrics::on_input_file`), i.e. also for
  requests that later fail.

### Actors, threads and lifetimes (which scheduler/thread, actor ownership ActorOwn/ActorShared/ActorId, who creates/destroys what, message passing via send_closure/promises)

* Everything in this section except TDLib runs on scheduler 4 (`SharedData::get_client_scheduler_id()`):
  `HttpConnection`, `ClientManager`, `Client`, `BotStatActor`s, `WebhookActor`, and the `SleepActor`s created by
  `Client` (`td::create_actor` on the current scheduler). TDLib (`td::ClientActor`) runs on scheduler 0; its answers
  cross threads via `send_closure_later` in the `TdCallback`.
* `Query` is not an actor; it is owned by exactly one `PromisedQueryPtr` at a time and travels by move inside
  `send_closure` closures, lambdas, callbacks and containers. It must be created and destroyed on scheduler 4:
  `SharedData::query_list_` is a non-thread-safe intrusive list, and `do_send` reads `BotStatActor` via
  `get_actor_unsafe()`. Only its buffers are destroyed on scheduler 2 (`destroy_on_scheduler`). Work that must run
  elsewhere (certificate copy on scheduler 10) captures copies of paths, never the query.
* Ownership chain of an HTTP query: `HttpConnection` -> `ClientManager::send` closure -> (`ClientInfo::restart_queries_`
  during restarts) -> `Client::send` closure -> `cmd_queue_` -> `on_cmd` parameter -> `process_*` / helper lambdas
  / `TdOn*Callback` in `handlers_` / parking containers -> `answer_query`/`fail_query` -> `PromiseDeleter` -> promise
  lambda closure -> `HttpConnection::on_query_finished` local.
* Drop semantics: whenever a closure carrying a `PromisedQueryPtr` is destroyed undelivered (target actor dead, e.g.
  `send_closure(client_, &Client::send, q)` to a stopped `Client` - ClientManager.cpp comments "will send 429 if the
  client is already closed"), or a holder is destroyed (callback, container, `Client` destructor), the deleter answers
  `429 retry after 5` with reason `dropped`. If the `HttpConnection` itself is gone, the answer closure is destroyed
  silently on scheduler 4 (fork counts the request as abandoned in `HttpConnection::hangup`, section 1/2).
* There is no per-request timeout in `Client`: a query waits as long as TDLib does. The HTTP connection's 500 s idle
  timeout (section 1) can kill the socket earlier; the `Query` still completes later and its stats are recorded.
* Requests on one HTTP connection are sequential (section 1), so at most one `Query` per `HttpConnection` is in
  flight; there is no limit per bot other than the flood rules below.

### State and persistence (in-memory state, on-disk files, formats)

* In memory only. Per process: `SharedData::query_count_` (all live `Query` objects incl. internal/webhook ones;
  `active_requests` on the stat page and a metric), `query_list_size_`/`query_list_` (all but getUpdates). Per bot:
  `BotStatActor` active counters and `TimedStat` windows; `BotMetrics` counters (fork, survive restarts of the TDLib
  instance); per `Client`: the parking containers listed in 3.4, `last_send_message_time_` (upload throttle),
  `yet_unsent_message_count_`, `next_get_updates_conflict_time_`, `next_allowed_set_webhook_time_`,
  `flood_limited_query_count_` (logged at most once per second from `on_result`).
* On disk: only the temp upload files (`--temp-dir`, removed with the query) and the copied webhook certificate
  `<working dir>/<token>[:T]/cert.pem` (`~` instead of `:` when colons are not allowed). Queries are never persisted:
  a crash or a non-graceful stop loses all in-flight requests (clients see a closed connection); the webhook restore
  query is rebuilt from `webhooks_db.binlog` (section 2).

### Errors, limits and flood control

| Rule | Where | Condition | Answer |
|---|---|---|---|
| Server flood: active requests | `Client::do_send` | non-local, method not local, server up > 60 s, not `send_delayed`, bot's active requests > 1000 + 60*update rate/min | after 3 s: 429 retry 60, `server_flood` |
| Server flood: upload bytes | `Client::do_send` | same + request has files + active upload bytes > 4 GiB | same |
| Server flood: upload count | `Client::do_send` | same + request has files + active uploads > 100 + upm/5 | same |
| Upload throttle per exact total size | `Client::on_cmd` | non-local, not re-posted, `files_size() > 100000` | a token bucket keyed by the exact byte size: min gap `clamp(size*1e-7, 0.2, 0.9)` s, burst 1 s; if the next slot is > 5 s ahead -> flood answer; else the query is delayed by a `SleepActor` and re-dispatched with `force = true` |
| Per-chat concurrent sends | `process_send_message_query` fast path and `do_send_message` `on_success` (`MAX_CONCURRENTLY_SENT_CHAT_MESSAGES = 310`) | yet-unsent messages in the chat >= 310 | flood answer |
| setWebhook frequency | `process_set_webhook_query`, `do_set_webhook` | non-internal set with URL within 1 s of the previous; or a certificate copy in progress | 429 retry 1, `set_webhook_flood` |
| `close` too early | `on_cmd` | bot started > 10 min after the server and is younger than 10 min (fork uses `first_start_time_`, so restarts don't reset it) | 429 retry rest, `close_flood` |
| getUpdates conflicts | `abort_long_poll`, `fail_query_conflict` | concurrent getUpdates, setWebhook, getUpdates with webhook set | 409, rate-limited to one immediate answer per 3 s |
| Unknown method | `on_cmd` | not in `methods_` | 404 "Not Found: method not found" |
| Telegram flood | `fail_query_with_error` | TDLib 429 "Too Many Requests: retry after N" | 429 retry N, `telegram_flood` |
| Closing / logged out | `on_cmd`, `send_request`, `on_closed` | see `get_closing_error` | 401/400/429/500 |
| Dropped | `PromiseDeleter` | query destroyed unanswered | 429 retry 5, `dropped` |
| Download size | `do_get_file`, `on_update_file` | non-local and > 20 MiB | 400 "Bad Request: file is too big" |
| Webhook certificate | `do_set_webhook` | > 3 MiB | 400 |

Per-IP/global new-bot limits, token validation and restart queue limits live in `ClientManager::send` (section 2).
HTTP-level limits (body size, file count, file size) are in section 1.

### Interfaces with other components (inbound/outbound calls)

Inbound to this area:

| From | Call |
|---|---|
| `HttpConnection::handle` | `ClientManager::send(PromisedQueryPtr)` (section 1) |
| `ClientManager` | `Client::send`, fork `Client::send_delayed`; internal restore query via `Client::send`; fork `query->set_stat_method_id/set_stat_actor/set_retry_after_error(1, RestartQueueFull/RestartTimeout/Closing)` (`ClientManager::send`, `fail_restart_queries`) |
| `WebhookActor::handle` | `Client::send` (as `WebhookActor::Callback`) |
| TDLib | `TdCallback::on_result/on_error` -> `Client::on_result` -> handlers / `on_update` |

Outbound:

| To | Call |
|---|---|
| TDLib | `td::ClientActor::request(id, td_api::Function)` via `Client::send_request/do_send_request` |
| `BotStatActor` (per bot, parent = server aggregate) | `add_event<ServerBotStat::Request/Response>` from `Query` |
| `BotMetrics` (fork) | `on_response` (via `BotStatActor`), `on_input_file`, `on_download_finished`, `on_updates_fetched` |
| `HttpConnection` | promise lambda -> `on_query_finished` |
| `WebhookActor` | created by `finish_set_webhook` with `query->is_internal()` as `from_db_flag` |
| Scheduler 2 / 10 | `destroy_on_scheduler` of query buffers; certificate copy via `run_on_scheduler` |

### Changes of this fork in this area (vs upstream e3e9dd8)

`git diff e3e9dd8 origin/master -- telegram-bot-api/Query.* telegram-bot-api/HttpConnection.* telegram-bot-api/Client.cpp`:

* Query.h/.cpp: includes `BotMetrics.h`; new fields `stat_method_id_`, `fail_reason_` with
  `set_stat_method_id`, `get_stat_method_id`, `set_fail_reason`; `set_retry_after_error(int, QueryFailReason = None)`;
  `PromiseDeleter` marks unanswered queries `Dropped`; `send_response_stat` fills the extended
  `ServerBotStat::Response` (method id, HTTP code, reason, duration, request size). Answer formats unchanged.
* Stats.h: `ServerBotStat::Response` metric fields; `BotStatActor::metrics_` + `set_metrics`, forwarding to
  `BotMetrics::on_response`; move assignment moves `metrics_`.
* HttpConnection: `token_`/`method_` remembered while a request is in flight; `hangup` reports
  `ClientManager::on_query_abandoned` (METRICS.md `tgbotapi_bot_abandoned_requests_total`).
* Client.cpp: `send` split into `send`/`send_delayed`/`do_send` (no flood checks for queries delayed by a restart);
  `do_send` sets the metric method id; `init_methods` builds `method_stat_ids_`/`method_stat_names_`;
  reasons added at `fail_query_with_error` (TelegramFlood), `fail_query_closing` (Closing),
  `fail_query_flood_limit_exceeded` (ServerFlood), setWebhook paths (WebhookChangeFlood), `close` (CloseFlood, and
  `first_start_time_` instead of `start_time_`); input-file and download metrics in `get_input_file`,
  `do_get_file`, `on_file_download`, `on_closed`; restart support (`can_close_for_restart` checks all parking
  containers; see RESTARTS.md); the `TdCallback` in `Client::start_up` gained `check_context` ->
  `Client::on_tdlib_context` (CPU attribution of the TDLib instance), the result path itself is unchanged.
* ClientManager: restart queue (`restart_queries_`, `send_restart_queries`, `fail_restart_queries`).
* Not changed: `answer_query`, `fail_query`, `JsonQueryOk/Error`, `fail_query_with_error` mapping table,
  `get_input_file` semantics, the output of `HttpConnection::send_response` (the fork only added `token_.clear()`).

### How to extend (concrete recipes: exactly which places to touch, in order, for typical modifications in this area)

**A. Add a new Bot API method backed by one TDLib request**
1. Client.h: declare `td::Status process_<name>_query(PromisedQueryPtr &query);` next to similar methods.
2. Client.cpp `init_methods`: `methods_.emplace("<name in lower case>", &Client::process_<name>_query);` (keep it
   before the fork's stat-id block at the end; the metric id is assigned automatically from the sorted names).
3. Client.cpp: implement it near related methods:
   * parse and validate everything synchronously first; return `td::Status::Error(400, "...")` (always with a code;
     "Bad Request: " is added and the first letter lower-cased unless the second character is upper-case or `_`)
     while `query` is untouched;
   * use `query->arg`, `get_integer_arg`, `get_required_string_arg`, `to_bool`, `get_user_id`, `get_input_file`; for
     JSON-typed parameters `json_decode(query->arg("x"))` once (it is destructive);
   * resolve entities with `check_chat`/`check_user`/`check_message`/... passing `std::move(query)` and a lambda
     `(..., PromisedQueryPtr query)`;
   * if it takes `reply_markup`, parse it with `get_reply_markup(query.get(), bot_user_ids_)` and wrap the rest in
     `resolve_reply_markup_bot_usernames(...)` as `do_send_message` does (see Pitfalls);
   * finish with `send_request(make_object<td_api::X>(...), td::make_unique<TdOnOkQueryCallback>(std::move(query)))`
     for methods returning `True`, or a dedicated callback (B); `return td::Status::OK();`.
4. If the method must bypass server flood control (cheap, local), add it to `Client::is_local_method`.
5. If it must never be callable from a webhook response, extend the method filter in `WebhookActor::handle`
   (currently `get*`, `setwebhook`, `deletewebhook`, `close`, `logout` are excluded).
6. Test offline with `restart-test-fake-auth` (authorized bot without network, see RESTARTS.md "Tests") - only
   validation and cache-hit paths can complete without Telegram; requests needing network hang until the client
   gives up (as `scenario_metrics` does with `http_timeout=1`).

**B. Add a dedicated TDLib result callback / JSON result**
1. Client.h: forward-declare `class TdOn<Name>Callback;` (and `class Json<Name>;`) in the existing lists.
2. Client.cpp: `class Client::TdOn<Name>Callback final : public TdQueryCallback` holding `PromisedQueryPtr query_`
   (and `Client *client_` if needed); in `on_result`: `if (result->get_id() == td_api::error::ID) return
   fail_query_with_error(std::move(query_), move_object_as<td_api::error>(result)[, "default text"]);`, then
   `CHECK(result->get_id() == td_api::<type>::ID)` and `answer_query(Json<Name>(..., client_), std::move(query_));`.
   Every path must answer `query_` exactly once.
3. `class Client::Json<Name> final : public td::Jsonable { void store(td::JsonValueScope *scope) const {...} }`; it
   may keep raw pointers/references because `answer_query` encodes synchronously.

**C. Add a mapping of a TDLib/server error to a Bot API error**: Client.cpp `fail_query_with_error`, in the
`error_code == 400` chain (set `error_code`/`error_message`; a full text starting with the prefix is kept as is). Keep
it next to upstream's entries (upstream master adds `STARGIFT_SLUG_INVALID` at the end of this chain).

**D. Add a new failure reason for metrics**
1. BotMetrics.h `QueryFailReason`: add before `Size`.
2. BotMetrics.cpp `FAIL_REASON_NAMES`: add the label at the same position (`static_assert` on the count).
3. Set it where the answer is produced: `query->set_retry_after_error(n, QueryFailReason::X)` or
   `query->set_fail_reason(X)` before `fail_query(...)`.
4. METRICS.md "Values of `reason`" table. Nothing checks it automatically: `test/test_docs.py` compares only metric
   names (`declare("tgbotapi_...")` in BotMetrics.cpp/ClientManagerMetrics.cpp), command-line options and
   `TELEGRAM_*` variables, not label values. Assert the new label in `test/restart/restart_test.py`
   `scenario_metrics` if it can be triggered offline.

**E. Add a new per-request limit**
* Bot-wide, before dispatch: `Client::do_send` inside the `check_flood_limits && !local_mode_ && ...` block (so
  restart-delayed queries and local mode are exempt); answer with `fail_query_flood_limit_exceeded` (3 s delay,
  429/60) or `set_retry_after_error(n, reason)` + `return`.
* Method-specific: in the `process_*` function; return a `Status` for 400s, use `set_retry_after_error` for 429s
  (never `fail_query(429, ...)`, which lacks `Retry-After` and `parameters`).

**F. Add a new input-file source or scheme**: `Client::get_input_file(query, field_name, file_id, force_file)`;
if it needs metrics, add `BotMetrics::InputFileType` + `INPUT_FILE_TYPE_NAMES` + METRICS.md. Make sure whatever backs
the file lives until TDLib finishes (park the query or copy the file, like the webhook certificate).

**G. Keep a query across several asynchronous steps (new parking container)**
1. Add the member (e.g. `td::FlatHashMap<int64, PromisedQueryPtr>`) to `Client`.
2. Answer or fail every entry in `Client::on_closed` with `fail_query_closing(std::move(...))` and erase it.
3. Add `container.empty()` to `Client::can_close_for_restart` (fork), otherwise a graceful restart can close TDLib
   under it (entries not drained in `on_closed` die with the old `Client` -> 429/5 `dropped`) - see RESTARTS.md.
   Non-internal queries are additionally covered by `can_finish_restart_pause` (`get_active_request_count() == 0`),
   but internal queries (no stat actor) and non-query state are covered only by this explicit check.
4. Optionally expose its size for metrics: add a field to `Client::CacheStats` (Client.h), fill it in
   `Client::get_cache_stats`, write it in ClientManagerMetrics.cpp next to `tgbotapi_bot_pending_sent_messages`
   (~L319), `declare` the new metric and document it in METRICS.md (`test/test_docs.py` fails otherwise).

**H. Create an internal query** (server-generated request handled like an API call): copy
`ClientManager::get_webhook_restore_query`; send it with `send_closure(client_info->client_, &Client::send, ...)` from
`ClientManager` (or through `ClientManager::send` if the bot's `Client` may not exist yet, as `start_up` does); it
gets no stats and no flood checks; its answer is discarded (logged at INFO). `is_internal()` also has method-specific
meaning today - grep it before reusing the flag: setWebhook skips the 1-second limit, accepts `certificate=previous`,
reads `fix_ip_address` via `has_arg`, passes `from_db_flag` to `WebhookActor` and `get_allowed_update_types(...,
is_internal)` additionally accepts the stored numeric bitmask instead of a JSON array.

**I. Read a request header or the client IP in a method**: `query->get_header("lower-case-name")`,
`query->get_peer_ip_address()`. Internal queries have no headers and an invalid peer address (empty IP). Queries from
webhook responses carry the **webhook server's** response headers and peer address (`WebhookActor::handle` moves
`response->headers_` and `response->peer_address_` into the `Query`; code reading), so do not treat them as client
identity.

### Pitfalls, invariants and upstream-merge hotspots

Invariants:
* Answer exactly once: `set_ok`/`set_error`/`set_retry_after_error` `CHECK` the state; a second answer aborts the
  process. Never return an error `Status` from `process_*` after answering or moving the query.
* Never `release()` a `PromisedQueryPtr` that has a promise (`~PromiseDeleter` `CHECK(!promise_)`), and never keep a
  raw `Query *` beyond the owner's lifetime (`query.get()` is only for synchronous helpers).
* `set_retry_after_error` and `fail_query_closing` (retry branch) do not reset the pointer; the answer leaves only
  when the owning `PromisedQueryPtr` dies. For locals and by-value parameters this is immediate; for members it is
  not: `on_closed` calls `fail_query_closing(std::move(webhook_set_query_))`, so in the 429 branch (logging out after
  an authorization flood wait) the setWebhook answer would wait until the member is reset or the `Client` dies
  (code reading; practical reachability unverified).
* `Query` construction/destruction and `set_stat_actor` only on scheduler 4; `set_stat_actor` at most once and before
  the answer, otherwise `active_request_count_` leaks - and the fork's restart waits for
  `get_active_request_count() == 0` (`can_finish_restart_pause`), so a leak blocks graceful restarts until the drain
  timeout cancels them.
* `Query` holds the temp upload files: answering early (e.g. returning 200 before TDLib finished) deletes the file
  under TDLib; holding queries long (3 s flood answers, long uploads) keeps disk space and memory.
* `arg()` values are mutable views: `to_bool` lower-cases in place, `json_decode` rewrites in place, `Query` lower-cases
  the `method` argument. Copy (`.str()`) before decoding if you need the raw text again (e.g. for logging).
* JSON bodies: `null` is the 4-character string `null` (non-empty, `has_arg` true) (probe); numbers/bools arrive as
  text; arrays/objects as raw JSON.
* `get_integer_arg` silently clamps invalid values instead of failing; a missing argument is not an error unless the
  method checks it.
* `fail_query_with_error`: codes other than 400/401/403/429/500 become 400 with an ERROR log; `Status::Error("...")`
  without code becomes 400 with an ERROR log "Receive error ... with code 0".
* In `send_request` while closing, a 429 closing error goes through `fail_query_with_error` and is labelled
  `telegram_flood`, not `closing` (cosmetic metric difference).
* `handlers_` ids are `td::Container` ids; `on_result` `CHECK`s the handler exists, so never answer a TDLib request id
  twice or forge ids.
* `bot_user_ids_.unresolved_bot_usernames_` is per-`Client` scratch state: `get_reply_markup(query, bot_user_ids_)`
  (and inline-result parsing) inserts login-url bot usernames, `resolve_reply_markup_bot_usernames` /
  `resolve_inline_query_results_bot_usernames` consume it, and `on_cmd` clears it before every method. A new method
  that parses a reply markup must call the matching `resolve_*` in the same `on_cmd` turn, before any asynchronous
  step; otherwise the set is cleared by the next `on_cmd` and the login-url buttons keep the temporary placeholder
  bot user ids (multiples of 1000 from `cur_temp_bot_user_id_`) that `fix_reply_markup_bot_user_ids` would replace.
* `fail_query_closing`, `fail_query_flood_limit_exceeded`, `fail_query_conflict` take `PromisedQueryPtr &&`: passing
  `std::move(member)` moves the member only if the function moves internally (flood/conflict always do;
  `fail_query_closing` only in its non-429 branch).
* Logs at INFO (`-v 3`) contain the bot token and all arguments of every request (`Query` constructor, `set_ok`,
  `set_error`), and the answer text.

Upstream-merge hotspots (upstream/master = Bot API 10.5; upstream did not touch Query.* or HttpConnection.*):
* `Client::init_methods`: upstream adds methods (6 hunks); the fork's stat-id block is at the end of the function -
  keep it last so new methods get ids.
* `fail_query_flood_limit_exceeded`, `fail_query_conflict`, `on_cmd` upload throttle: upstream switched
  `td::SleepActor` to plain lambdas (new TDLib actor API) while the fork changed the lambda body
  (`QueryFailReason::ServerFlood`); `on_closed` `run_on_scheduler` lambdas changed from `(td::Unit)` to `()` while
  the fork added metrics lines nearby. Re-apply fork reasons on the new signatures.
* `fail_query_with_error`: upstream adds a mapping at the end of the 400 chain; the fork changed only the 429 branch.
* `on_cmd`: `close` handling (fork `first_start_time_` + `CloseFlood`) next to upstream's SleepActor change;
  `process_get_me_query`: upstream adds a `my_bot_type_` check returning 500.
* `do_send_message`, `check_reply_parameters`, `check_chat*`, `resolve_*bot_usernames`: heavy upstream changes
  (no fork changes there) - conflicts only if new parking containers are added.
* `Client.h` forward-declaration lists and `methods_` signature are shared by all new methods.

### Open questions

* Does TDLib guarantee that the result of `sendMessage` (temporary message) is delivered before
  `updateMessageSendSucceeded/Failed`? `extract_yet_unsent_message_query_id` `CHECK`s it; both travel through the same
  `TdCallback` and `send_closure_later` FIFO, and success needs a network round-trip; td/telegram/Requests.cpp
  `Requests::on_request(id, td_api::sendMessage &)` posts `Td::send_result` to the Td actor's own mailbox during the
  request, i.e. before any network answer can be processed (unverified as a formal TDLib guarantee).
* Resolved: all `handlers_` are answered by TDLib before `authorizationStateClosed` (`Td::clear` -> `clear_requests`,
  see the parking table in 3.4; probe confirmed "Internal Server Error: request aborted" on shutdown).
* `yet_unsent_stories_` is not drained in `on_closed` (unlike `pending_send_message_queries_`); whether TDLib always
  emits `updateStoryPostFailed` before closing is unverified.
* Where the 50 MB upload limit of api.telegram.org is enforced for non-local servers (not in this code base;
  probably a front proxy) - unverified.
* Resolved by probe: URL query-string arguments precede body arguments, so the URL value of a duplicated name wins
  (3.1).
* Can a webhook response carry multipart files that end up in `Query::files()` (`WebhookActor::handle` moves
  `response->files_`)? Not checked in `HttpReader` response parsing (unverified).

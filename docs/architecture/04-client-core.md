## 4. Client core: lifecycle, TDLib bridge and caches

### Purpose and scope

`Client` (telegram-bot-api/Client.h, Client.cpp) is the per-bot actor. One `Client` exists per bot token (plus the
`/test` DC variant) at a time; it owns exactly one TDLib instance (`td::ClientActor`) and translates Bot API requests
into TDLib requests and TDLib updates into Bot API updates pushed to the shared `TQueue`.

This section covers the *core* of `Client`, not the ~190 method handlers or the JSON serializers:

* class layout (groups of members in Client.h);
* construction, the static method table and metric ids (`init_methods`);
* the TDLib bridge: `send_request`/`do_send_request`, request ids (`handlers_`), `on_result`, the `TdOn*Callback`
  pattern;
* lifecycle: `start_up`, the authorization state machine, `close`/`log_out`/`on_closed`/`finish_closing`/
  `timeout_expired`, the flags `was_authorized_`, `need_close_`, `closing_`, `logging_out_`, `clear_tqueue_`;
* TDLib instance creation (`setTdlibParameters`, options) and the per-bot directory layout;
* `on_update` and the caches it maintains (`users_`, `chats_`, `groups_`, `supergroups_`, `messages_`, ...), message
  unload, and the invariants that make serialization of updates possible;
* the fork's graceful-restart state machine inside `Client` (`restart`, `continue_restart`, `RestartState`) and the
  fork's metrics hooks in `Client`.

Out of scope (other sections): routing and restart orchestration in `ClientManager` (section 2,
[02-client-manager.md](02-client-manager.md)), `Query`/answers (section 3, [03-query.md](03-query.md)), individual
`process_*_query` handlers and argument parsers (`get_*` at ~L10446-L13000; section 5,
[05-client-methods.md](05-client-methods.md)), `add_*` update producers and `Json*` classes (section 6,
[06-client-updates.md](06-client-updates.md)), `WebhookActor` internals (section 7, [07-webhook.md](07-webhook.md)),
`BotMetrics`/`HeapSampler`/td-patches (section 8, [08-fork-infra.md](08-fork-infra.md)).
Fork user documentation: [RESTARTS.md](../../RESTARTS.md), [METRICS.md](../../METRICS.md),
README "Changes of this fork".

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| `telegram-bot-api/Client.h` | `Client` (derives `WebhookActor::Callback`, which derives `td::Actor`); nested `TdQueryCallback`, `UserInfo`, `GroupInfo`, `SupergroupInfo`, `ChatInfo`, `CommunityInfo`, `MessageInfo`, `BusinessConnection`, `MessageFullId`, `UpdateType`, `RestartState`, `CacheStats`, `New*Queue` structs, `PendingSendMessageQuery`, `BotUserIds` | Whole per-bot state |
| `telegram-bot-api/Client.cpp` ~L47-L70 | `Client::Client`, `Client::~Client` | Construction; caches (`messages_`, `users_`, `groups_`, `supergroups_`, `chats_`, `communities_`, `sticker_set_names_`; not `business_connections_`) destroyed on scheduler 2 |
| Client.cpp ~L72-L226 | `get_retry_after_time`, `fail_query_with_error` (2 overloads), `is_special_error_code` | TDLib error -> Bot API error mapping |
| Client.cpp ~L228-L483 | `init_methods` (static `methods_` table, 188 entries incl. aliases), `get_method_stat_id`/`get_method_stat_name`, `get_update_type_count`/`get_update_type_stat_name`, `get_cache_stats`, `is_local_method` | Dispatch table, metric ids (fork), cache sizes (fork) |
| Client.cpp ~L6796-L8633 | `TdOn*Callback` classes (~75) | Result handlers of TDLib requests |
| Client.cpp ~L8635-L8900 | `close`, `restart`, `continue_restart`, `is_restart_in_progress`, `can_finish_restart_pause`, `can_close_for_restart`, `check_restart`, `on_restart_network_disabled`, `on_webhook_paused`, `cancel_restart`, `update_tdlib_statistics`, `log_out`, `get_pending_update_count`, `update_last_synchronization_error_date`, `get_bot_info` | Lifecycle + restart state machine (fork) |
| Client.cpp ~L8901-L9037 | `start_up` (+ local `TdCallback`), `on_tdlib_context`, `send`, `send_delayed`, `do_send`, `raw_event`, `loop` | TDLib creation, inbound query intake |
| Client.cpp ~L9039-L9130 | `on_get_reply_message`, `on_get_edited_message`, `on_get_callback_query_message`, `get_sticker_set_names`, `on_get_sticker_set_name` | Continuations of the update pipeline |
| Client.cpp ~L9131-L9720 | `check_user*`, `check_chat*`, `check_message*`, `check_reply_parameters`, `resolve_*`, `get_chat_member` (templates) | Cache-first validation helpers used by handlers |
| Client.cpp ~L9720-L9737 | `send_request`, `do_send_request`, `execute` | TDLib bridge |
| Client.cpp ~L9739-L10312 | `on_update_file`, `on_update_authorization_state`, `allow_update_before_authorization`, `update_shared_unix_time_difference`, `on_update` | Authorization flow and update dispatch / cache maintenance |
| Client.cpp ~L10313-L10444 | `on_result`, `on_closed`, `finish_closing`, `timeout_expired`, `clear_tqueue` | Result routing, shutdown |
| Client.cpp ~L14029-L14209 | `decrease_yet_unsent_message_count`, `on_message_send_succeeded/failed`, `on_story_send_*`, `on_cmd` | Send tracking, per-query dispatch |
| Client.cpp ~L17912-L18120 | `abort_long_poll`, `fail_query_conflict`, `fail_query_closing`, `fail_query_flood_limit_exceeded`, `get_closing_error`, `JsonUpdates`, `do_get_updates`, `long_poll_wakeup` | Closing errors, long polling |
| Client.cpp ~L18122-L18370 | `add_user`, `add_user_info`, `get_user_info`, `add_group*`, `add_supergroup*`, `add_chat`, `get_chat`, `add_community*`, `get_chat_type`, `get_chat_description`, `add_business_connection` | Cache primitives |
| Client.cpp ~L18805-L18870 | `add_update`, `add_update_impl`, `add_new_message`, `add_message_update` | Push of a serialized update into `TQueue` |
| Client.cpp ~L19781-L20160 | `process_new_message_queue`, `delete_message`, `add_message`, `create_message`, `update_message_content`, `get_message`, `get_message_editable` | Message cache |
| `td/td/telegram/ClientActor.{h,cpp}` | `td::ClientActor` (`request`, static `execute`), `td::TdCallback` | TDLib entry point: creates the `Td` actor in `start_up` |
| `telegram-bot-api/ClientManager.cpp` | `create_client_actor`, `raw_event`, `hangup_shared`, `start_restart`, `on_restart_paused`, `on_restart_closing`, `finish_restart` | Owner of `Client` (section 2) |

Client.h member groups (in declaration order, private unless noted):

| Group | Members |
|---|---|
| Public API (called by `ClientManager`) | `send` (also `WebhookActor::Callback::send`), `send_delayed`, `close`, `restart`, `continue_restart`, `get_bot_info`, `can_restart`, `get_tdlib_update_count`, static metric-id helpers, `get_cache_stats`, `update_tdlib_statistics` |
| Constants | `USE_MESSAGE_DATABASE=false`, `MAX_DOWNLOAD_FILE_SIZE=20 MiB`, `MAX_CERTIFICATE_FILE_SIZE=3 MiB`, `MAX_CONCURRENTLY_SENT_CHAT_MESSAGES=310`, `MIN_PENDING_UPDATES_WARNING=200`, `GREAT_MINDS_SET_ID/NAME`, ... |
| Forward declarations | ~190 `Json*` classes, 64 non-templated `TdOn*Callback` classes (incl. `TdOnResolveBotUsernameCallback`, declared apart) + 11 templated `TdOnCheck*`/`TdOnGetChatMemberCallback`/`TdOnSearchStickerSetCallback` (75 definitions in Client.cpp) |
| Parsers (`get_*`, mostly static) | Query/JSON -> `td_api` objects |
| `process_*_query` | One per Bot API method (`td::Status (Client::*)(PromisedQueryPtr &)`) |
| Webhook callbacks | `webhook_verified/success/error/closed`, `hangup_shared`, `do_set_webhook`, `save_webhook`, ... |
| Lifecycle overrides | `start_up`, `raw_event`, `loop`, `timeout_expired` |
| Cache structs + accessors | `UserInfo`, `GroupInfo`, `SupergroupInfo`, `ChatInfo`, `CommunityInfo`, `MessageInfo`, `BusinessConnection` |
| Update pipeline | `add_new_*`, `process_new_*_queue`, `UpdateType` (append-only), `add_update*`, `DEFAULT_ALLOWED_UPDATE_TYPES` |
| State: lifecycle flags | `authorization_state_`, `was_authorized_`, `closing_`, `logging_out_`, `is_api_id_invalid_`, `need_close_`, `clear_tqueue_` |
| State: restart (fork) | `restart_state_`, `restart_promise_`, `restart_generation_`, `restart_webhook_generation_`, `restart_deadline_`, `restart_offline_check_time_`, `is_webhook_paused_`, `RESTART_*` constants |
| State: metrics (fork) | `tdlib_update_count_`, `cached_download_file_ids_`, `is_storage_statistics_request_active_`, `is_memory_object_counts_request_active_`, static `method_stat_ids_`/`method_stat_names_`, `metrics_`, `cpu_contexts_` |
| Identity | `parent_`, `bot_token_`, `bot_token_with_dc_`, `bot_token_id_`, `is_test_dc_`, `tqueue_id_`, `start_time_`, `first_start_time_` (fork), `my_id_`, `authorization_date_`, `next_authorization_time_`, special user ids |
| Caches | `messages_`, `users_`, `groups_`, `supergroups_`, `chats_`, `communities_`, `business_connections_` (`td::WaitFreeHashMap<K, unique_ptr<V>>`), `sticker_set_names_`, `last_send_message_time_` |
| In-flight bookkeeping | `file_download_listeners_`, `download_started_file_ids_`, `yet_unsent_messages_`, `yet_unsent_message_count_`, `yet_unsent_stories_`, `pending_send_message_queries_`, `new_message_queues_`, `new_business_message_queues_`, `new_guest_query_queues_`, `new_callback_query_queues_`, `new_business_callback_query_queues_`, `bot_user_ids_`, `pending_bot_resolve_queries_`, `awaiting_bot_resolve_queries_`, `temp_to_real_bot_user_id_` |
| TDLib bridge | `dir_`, `files_dir_`, `td_client_` (`ActorOwn<td::ClientActor>`), `context_` (unused), `cmd_queue_`, `pending_updates_`, `handlers_` (`td::Container<unique_ptr<TdQueryCallback>>`) |
| Long polling | `long_poll_*`, `long_poll_slot_` (`td::Slot`), `long_poll_query_` |
| Webhook | `webhook_id_` (`ActorOwn<WebhookActor>`), `webhook_set_query_`, `active_webhook_set_query_`, `webhook_url_`, ..., `webhook_generation_` |
| Diagnostics | `local_unix_time_difference_`, `disconnection_time_`, `last_update_creation_time_`, `delayed_*`, `flood_limited_query_count_`, ... |
| Shared config | `parameters_` (`shared_ptr<const ClientParameters>`), `stat_actor_` (`ActorId<BotStatActor>`) |

### How it works (step-by-step data/control flow)

#### Request/response path

```
HTTP -> ClientManager::send --send_closure--> Client::send / send_delayed            [sched 4]
          do_send: non-internal only: stat method id + stat actor, flood checks (send only); cmd_queue_.push; loop()
          loop(): only if was_authorized_ || logging_out_ || closing_ -> on_cmd(query) for each queued query
          on_cmd: close/logout special-cased; closing -> fail_query_closing; unknown -> 404 "Not Found: method
                  not found"; big uploads -> leaky bucket (below); methods_[method] -> process_*_query
          process_*_query returns td::Status (error -> fail_query_with_error(query, code, message))
          process_*_query -> check_*/resolve_* (cache first, else TDLib lookup) -> send_request(f, TdOnXCallback)
send_request: closing_||logging_out_ ? handler->on_result(error) synchronously : do_send_request
do_send_request: id = handlers_.create(handler); send_closure(td_client_, &ClientActor::request, id, f)
                                                                     |  ClientActor [sched 0] -> Td::request
TdCallback::on_result/on_error (in TDLib context) --send_closure_later--> Client::on_result(id, obj)  [sched 4]
on_result: id==0 -> on_update(obj); else handler = move(handlers_[id]); handler->on_result(obj); handlers_.erase(id)
TdOnXCallback::on_result: error -> fail_query_with_error(query, error[, default]) ; else CHECK(type), answer_query(Json...)
                          or continue (on_success lambda / another send_request / send_closure(actor_id, &Client::...))
```

Request ids: `td::Container` ids are `(slot << 32) | generation` with the generation starting at 256 and growing by
256 per reuse of the slot (td/tdutils/td/utils/Container.h), so an id is never 0; 0 is reserved by TDLib for updates.
The handler stays in `handlers_` (as a moved-from slot) while its `on_result` runs and is erased afterwards.
The fork's restart logic uses `handlers_.empty()` as "no TDLib request in flight". This is exact only with
`td-patches/0002-container-retired-slots.patch`: when a slot's 32-bit generation overflows (after 2^24-1 =
16,777,215 releases of the same slot) `Container::release` retires the slot without returning it to `empty_slots_`,
and stock `size()`/`empty()` count it as occupied forever (`ids()`/`for_each` list it with a default object). The
patch counts retired slots separately (`retired_slots_`), skips them in `ids()` and rejects their ids in
`decode_id`; slots are still never reused. Free slots are reused LIFO, so a bot issuing mostly sequential TDLib
requests concentrates reuses on one slot (simulated: first overflow after roughly 1-30 days of uptime at 100-3000
TDLib requests/s, assumed latencies). Without the patch, once any slot of a `Client` instance has been released 16.7M
times, `can_close_for_restart()` can never be true and every graceful restart of that instance is cancelled with
"active requests weren't finished in time" (reproduced in the server, VERIFICATION.md "Overflow of generations of
td::Container"; `container-test` fails without the patch). Request routing is unaffected either way. See Pitfalls.

`execute` (static) wraps `td::ClientActor::execute` for synchronous TDLib functions (used for `parseTextEntities`).

#### The `TdOn*Callback` pattern

Every TDLib request is paired with a heap-allocated `TdQueryCallback` subclass owned by `handlers_`. Families:

| Family | Examples | Behaviour |
|---|---|---|
| Fire-and-forget | `TdOnOkCallback`, `TdOnCancelDownloadFileCallback` | Log unexpected errors (`TdOnOkCallback` ignores 401/406/500) |
| Lifecycle | `TdOnAuthorizationCallback`, `TdOnInitCallback`, `TdOnRestartNetworkTypeCallback` (fork) | Drive the state machines below |
| Metrics (fork) | `TdOnGetStorageStatisticsFastCallback`, `TdOnGetMemoryObjectCountsCallback` | Clear `is_*_request_active_`, store into `metrics_` |
| Answer the query | `TdOnOkQueryCallback` (-> `true`), `TdOnReturnFileCallback`, `TdOnGetMyCommandsCallback`, ... | `fail_query_with_error` or `answer_query(Json...)` |
| "Result ignored, read caches" | `TdOnGetChatFullInfoCallback` (getChat: comment "we don't need the result, everything is already received through updates"), `TdOnCheckUserCallback`/`TdOnCheckChatCallback` (`CHECK(get_user_info/get_chat != nullptr)`) | Rely on TDLib having sent `updateUser`/`updateNewChat`/`update*FullInfo` before the result |
| Validation continuations (templates `<OnSuccess>`) | `TdOnCheckUserCallback`, `TdOnCheckChatCallback`, `TdOnCheckMessageCallback`, `TdOnCheckMessagesCallback`, `TdOnCheckForumTopicCallback`, `TdOnCheckBusinessConnectionCallback`, `TdOnCheckRemoteFileIdCallback`, `TdOnGetChatMemberCallback`, `TdOnSearchStickerSetCallback`, `*NoFailCallback` | On success put the result into caches (`add_message`, `add_business_connection`), `CHECK` the cache, call `on_success_(...)`; on error fail with a default message ("chat not found", ...) or (`NoFail`/`allow_empty`) continue anyway |
| Update pipeline | `TdOnGetReplyMessageCallback`, `TdOnGetCallbackQueryMessageCallback`, `TdOnGetStickerSetNameCallback` (via `MultiPromiseActorSafe`) | Resume a per-key queue state machine (`process_new_*_queue(key, state+1)`) |
| Update pipeline entry | `TdOnGetEditedMessageCallback` | `on_get_edited_message` -> `add_new_message(msg, is_edited=true)` (enters the per-chat queue) |
| Request-side resolution | `TdOnResolveBotUsernameCallback` | `on_resolve_bot_username` for `pending_bot_resolve_queries_` (bot usernames in reply markup / inline results of a *request*, not an update) |
| Send tracking | `TdOnSendMessageCallback`, `TdOnSendMessageAlbumCallback`, `TdOnForwardMessagesCallback`, `TdOnPostStoryCallback`, `TdOnDeleteFailedToSendMessageCallback` | Register yet-unsent messages; the final answer comes from `updateMessageSendSucceeded/Failed` |
| Multi-stage with async names | `TdOnGetChatPinnedMessageCallback`, `TdOnGetStickersCallback`, `TdOnGetGiftsCallback` | `get_sticker_set_names(ids, Promise)` then `send_closure(actor_id, &Client::return_*)` |

Callbacks hold a raw `Client *` (or `const Client *` when they only read caches); this is safe because the callback is
owned by and executed on the same `Client`.

#### Construction and `start_up` (~L8901)

1. `ClientManager::create_client_actor` creates `Client` with `td::create_actor<Client>("Client/<token>[/test]", ...)`
   on the ClientManager scheduler (4) and passes `actor_shared(ClientManager, client_info_id)` as `parent_`, the
   per-bot `BotStatActor` (`ClientInfo::stat_`, an object embedded in `ClientInfo` and registered with
   `register_actor`; it forwards into ClientManager's global `stat_`), the per-bot `BotMetrics` (outlives restarts) and
   `first_start_time` (fork).
2. Constructor: one-time static `init_methods()` (method table + metric ids), `CHECK(metrics_ != nullptr)`.
3. `start_up`: initializes timers (`start_time_`, warning times), seeds `sticker_set_names_[GREAT_MINDS_SET_ID]`,
   re-validates the token (`<id>:<base64url, >=24 chars>`; invalid -> `logging_out_ = true; finish_closing()`, i.e. the
   Client answers `401 Unauthorized` without TDLib and lingers 1800 s; probe: `bot123458:AAAA/getMe` twice -> both
   `401 Unauthorized` from the same Client, stats page `username <failed to authorize>`), sets
   `bot_token_with_dc_ = token + (test ? ":T" : "")`. The early return happens before steps 4-6, so such a Client has
   no actor context, no directories and no TDLib.
4. Creates its own `td::ActorContext` (`set_context`, `set_tag(<bot_token_id_>.<instance_number_>)` - the
   `#<bot id>.<n>` seen in every log line of the bot, including TDLib's, where `<n>` is the number of the TDLib
   instance of the bot from `BotMetrics::add_instance` (fork)), registers it for CPU accounting (fork).
5. Computes `dir_ = working_directory_ + bot_token_with_dc_ + "/"` and `files_dir_ = files_directory_ + same`, with
   `:` replaced by `~` if the file system can't store colons (`allow_colon_in_filenames_`, probed in `main`).
6. Creates `td::ClientActor` on scheduler 0 with a local `TdCallback` that forwards `on_result`/`on_error` with
   `send_closure_later` to `Client::on_result` and (fork) reports new TDLib actor contexts through
   `Client::on_tdlib_context` for CPU/memory attribution. `options.net_query_stats` is shared by all instances
   (`td::create_net_query_stats()` once in `main`).

#### Authorization flow (`on_update_authorization_state`, ~L9766)

TDLib sends `updateAuthorizationState` as an update (id 0). States handled:

| TDLib state | Client action |
|---|---|
| `WaitTdlibParameters` | `setOption(true)` for `disable_network_statistics`, `disable_time_adjustment_protection`, `ignore_file_names`, `ignore_inline_thumbnails`, `reuse_uploaded_photos_by_hash`, `store_all_files_in_files_directory`, `use_storage_optimizer`; fork: `setOption("message_unload_delay", integer or empty)`; then `setTdlibParameters{use_test_dc, database_directory=dir_, files_directory=files_dir_, use_message_database=false, api_id, api_hash, system_language_code="en", device_model="server", application_version=parameters_->version_}` with `TdOnInitCallback` (error -> `close()`) |
| `WaitPhoneNumber` | `setOption("online", true)`; `checkAuthenticationBotToken(bot_token_)` with `TdOnAuthorizationCallback` |
| `Ready` | if `my_id_` unknown or `users_[my_id_]` missing -> `getMe` with `TdOnAuthorizationCallback` (re-enters on success). Else, once: `was_authorized_ = true`; `send_event(parent_, Event::raw(this))`; publish unix time difference; replay `pending_updates_` through `on_update`; `log_in_date_`; fork `update_tdlib_statistics()`; then `loop()` (process queued requests) |
| `LoggingOut` | once: `update_last_synchronization_error_date()`, `logging_out_ = true`, `Event::raw(nullptr)` to parent if it was authorized and not closing; fork: `cancel_restart("logging out")` if a restart is in progress; `loop()` (queued requests now fail) |
| `Closing` | once: `update_last_synchronization_error_date()`, `closing_ = true`, `Event::raw(nullptr)` if authorized and not logging out; fork: `cancel_restart("closing")` if in progress; `loop()` |
| `Closed` | `on_closed()` |
| other | `log_out(500, "Unknown authorization state")` |

Notes on `WaitTdlibParameters`: all requests go through `send_request` (TDLib is alive and not closing yet).
`setOption` is a TDLib "pre-authentication request" (`Td::is_preauthentication_request` in td/telegram/Td.cpp), so
TDLib queues the options sent before `setTdlibParameters` and runs them after the database is opened, i.e. they
override persisted values. `use_file_database_`, `use_chat_info_database_` and `use_secret_chats_` are left at their
value-initialized `false` and `use_message_database_ = USE_MESSAGE_DATABASE = false`, so TDLib opens **no SQLite
database at all** (`TdDb::init_sqlite`: `if (!use_sqlite) { SqliteDb::destroy(...); return OK; }`); everything
persistent lives in the binlog.

`TdOnAuthorizationCallback` error handling: if the state was not `WaitPhoneNumber` and the error is not 401, retry
`on_update_authorization_state()`; otherwise `log_out(code, message)`. On success it re-enters
`on_update_authorization_state()` only when the state was not `WaitPhoneNumber` (the `getMe` case); after
`checkAuthenticationBotToken` the next step comes with the next `updateAuthorizationState`. `log_out` records
`is_api_id_invalid_` (`API_ID_INVALID`), `next_authorization_time_` (429 retry-after; `now+1` for >=500), then sends
`logOut` via `do_send_request` only if TDLib is alive and neither `logging_out_` nor `closing_`.

Before authorization `on_update` buffers every update except `updateAuthorizationState`, `updateUser` and
`updateOption` `my_id`/`unix_time` into `pending_updates_` (`allow_update_before_authorization`); queries wait in
`cmd_queue_` (probe: `getMe` with a fake token and no network stayed unanswered, stats page showed
`username <unauthorized>`, `active_request_count 1`, `tdlib_update_count 3` - the allowed pre-auth updates are
counted, buffered ones only when replayed). `pending_updates_` is replayed in order at `Ready`, so e.g. a buffered
`updateOption xallowed_update_types` is applied before any buffered message update is filtered by
`add_update_impl`.

#### Update handling and caches (`on_update`, ~L9891)

For every non-buffered update: `tdlib_update_count_++` and `metrics_->on_tdlib_update()` (fork), then a switch:

| Update | Effect |
|---|---|
| `updateUser` | `add_user(add_user_info(id), user)` - names, usernames, language, `have_access`, premium, type and bot flags |
| `updateUserFullInfo` | photo, bio, birthdate, business info, gift settings, rating, profile audio, personal chat, private forwards, ... into `UserInfo` |
| `updateBasicGroup` / `...FullInfo` | `GroupInfo` (member count, left/kicked/active, upgraded-to; description, invite link, photo) |
| `updateSupergroup` / `...FullInfo` | `SupergroupInfo` (usernames, status, channel/forum/DM flags; full-info fields: sticker sets, slow mode, linked chat, location, ...) |
| `updateCommunity` | `CommunityInfo::name` |
| `updateNewChat` | `ChatInfo` type + `user_id`/`group_id`/`supergroup_id` (union), title, photo, permissions, colors, reactions, protected content; secret chats ignored (type stays `Unknown`) |
| `updateChat{Title,Photo,Permissions,MessageAutoDeleteTime,EmojiStatus,AvailableReactions,AccentColors,HasProtectedContent}` | `add_chat(id)` + `CHECK(type != Unknown)` + field update |
| `updateOption` | `my_id` (empty only while logging out), `group_anonymous_bot_user_id`, `channel_bot_user_id`, `telegram_service_notifications_chat_id`, `authorization_date`, `xallowed_update_types` (persistent custom option -> `allowed_update_types_`), `unix_time` (-> `local_unix_time_difference_`, shared max in `SharedData::unix_time_difference_`) |
| `updateNewMessage` | `add_new_message` -> per-chat queue (below); messages with a `sending_state_` are ignored |
| `updateMessageSendSucceeded/Failed`, `updateStoryPost*` | complete pending send queries (`yet_unsent_messages_` -> `pending_send_message_queries_`) |
| `updateMessageContent`, `...SuggestedPostInfo`, `updateMessageEdited` | patch cached `MessageInfo` if present; `updateMessageEdited` also issues `getMessage` -> `on_get_edited_message` -> edited-message update |
| `updateDeleteMessages` | `delete_message` for each id (both permanent deletions and `from_cache` unloads); freed `MessageInfo`s destroyed on scheduler 2 |
| `updateFile` | `on_update_file` (getFile downloads) |
| `updateFileGenerationStart` | always `finishFileGeneration(error 400 "Wrong file_id")` |
| `updateConnectionState` | `disconnection_time_` bookkeeping for `last_synchronization_error_date_` |
| query/event updates (`updatePoll`, `updateNewInlineQuery`, `updateNewCallbackQuery`, `updateChatMember`, business, guest, custom, ...) | `add_*` -> `add_update(...)` (update emission is section 6, [06-client-updates.md](06-client-updates.md)) |
| anything else | ignored |

Cache primitives: `add_*_info(id)` creates-or-returns (`WaitFreeHashMap<int64, unique_ptr<T>>`, so pointers stay
valid across rehash); `get_*` returns `nullptr` if absent. Users, chats, groups, supergroups, communities, business
connections and sticker-set names are **never evicted**; they live until the `Client` is destroyed (which is why the
fork's restarts release memory). `messages_` is the only cache that shrinks. `*FullInfo` fields (bio, description,
invite link, sticker sets, ...) are filled lazily: TDLib sends `update*FullInfo` only after it loaded the full info,
typically because a request asked for it (`process_get_chat_query` sends `getUserFullInfo`/`getBasicGroupFullInfo`/
`getSupergroupFullInfo` and then serializes from the caches).

Message cache:
* `create_message` converts `td_api::message` into `MessageInfo` (only fields needed for JSON). `add_message` inserts
  or replaces: on replace it keeps the old `content` unless forced or the message is a poll, carries over suggested-post
  info and reply markup, and recomputes `is_content_changed`.
* `get_message(chat, id, force_cache)` hides cached polls unless `force_cache` (poll contents in the cache may be
  stale), `get_message_editable` doesn't.
* Message unload: TDLib (bots, no message DB) unloads messages after `message_unload_delay` (TDLib default 1800 s for
  bots; fork option `--message-unload-delay-seconds`) and sends `updateDeleteMessages(is_permanent=false,
  from_cache=true)` for every unloaded message that was returned to the client (`get_message_object` sets
  `is_update_sent` for bots) - see `MessagesManager::unload_dialog`. `Client` treats it like a deletion, so
  `messages_` mirrors TDLib's memory. If a deleted id is still in `yet_unsent_messages_`, `delete_message` fails the
  pending send (500, or 403 "bot is not a member" for left/banned supergroups). TDLib unloads only messages older
  than `message_unload_delay - 2` s and checks every `delay/4 .. delay/2` s per chat
  (`MessagesManager::get_next_unload_dialog_delay`), so the effective lifetime is between the delay and ~1.5x it.
* `delete_message` reads `std::move(messages_[{chat_id, message_id}])`: `WaitFreeHashMap::operator[]` inserts an empty
  entry for an id that is not cached and the function only erases non-null entries, so every deletion/unload of an
  uncached message (e.g. deletions of old channel posts the bot never received) leaves a `nullptr` entry in
  `messages_` until the `Client` dies. Functionally harmless (`get_message` uses `get_pointer`), but it costs memory
  and inflates `get_cache_stats().message_count` (`tgbotapi_bot_cached_objects{type="message"}`). Pre-existing
  upstream code (same line in e3e9dd8).
* Business messages (`process_new_business_message_queue`), guest queries and business callback queries are
  **not** stored in `messages_`: their `MessageInfo` is created by `create_business_message`/`create_message`,
  serialized and dropped.

Update emission invariants (why the per-key queues exist): JSON serialization (`JsonMessage`, `JsonChat`, `JsonUser`,
`JsonSticker`, ...) is synchronous and reads only caches. Therefore, before an update is pushed:
* the chat (`chats_`), its group/supergroup and the sender user must be cached - guaranteed by TDLib sending
  `updateNewChat`/`updateUser`/`updateSupergroup` before any object referencing them (relied upon by many
  `CHECK(... != nullptr)  // it must have already been received through updates`);
* the replied-to message in the same chat must be in `messages_` (state 0 of `process_new_message_queue`:
  `getRepliedMessage`; if TDLib returns no message, the update is emitted without it);
* names of all sticker sets referenced by the message and its reply should be in `sticker_set_names_` (state 1:
  `get_sticker_set_names` via `MultiPromiseActorSafe`). This is best effort: `set_ignore_errors(true)`, a
  `STICKERSET_INVALID` answer caches an empty name, other errors cache nothing, and `JsonSticker`/`JsonChat` simply
  omit `set_name`/`sticker_set_name` when the name is empty;
* for callback queries also the message itself (`getCallbackQueryMessage`), then its reply, then sticker sets
  (states 0-3 of `process_new_callback_query_queue`);
* business-message and guest-query queues have only the sticker-set step (no reply lookup).
Missing users/chats are fatal (`CHECK`), missing replies/sticker-set names only degrade the JSON.
Each queue (`new_message_queues_[chat_id]`, `new_business_message_queues_[connection_id]`,
`new_guest_query_queues_[chat_id]`, `new_callback_query_queues_[user_id]`,
`new_business_callback_query_queues_[user_id]`) has `has_active_request_`; while a lookup is in flight newer items of
the same key wait, so per-key order is preserved. The queue entry is erased when drained (or dropped when
`logging_out_ || closing_`), so a non-empty map means "partially handled updates" (`CacheStats::
pending_update_chat_count`, exported by telegram-bot-api/ClientManagerMetrics.cpp as
`tgbotapi_bot_pending_update_chats`).

#### Closing, logging out and stopping

```
close()            [ClientManager::close at server shutdown; TdOnInitCallback error] cancel_restart if in progress;
                   need_close_=true; td empty ? set_timeout_in(0) : (!closing_ ? do_send_request(close) : nothing)
restart close      [check_restart, Offline -> Closing] need_close_=true; do_send_request(close) directly (not close())
"close" method     (authorized)  10-min CloseFlood check; need_close_=true; do_send_request(close, TdOnOkQueryCallback)
"logout" method    (authorized)  clear_tqueue_=true; do_send_request(logOut, TdOnOkQueryCallback)
auth failure       log_out(code,msg) -> logOut
TDLib: LoggingOut/Closing -> flags, raw(nullptr) to parent -> Td::clear() answers every pending request
       (clear_requests: 500 "Request aborted", or 401 "Unauthorized" after logOut/destroy) -> Td::on_closed()
       sends authorizationStateClosed -> on_closed()
on_closed():  td_client_.reset(); fail webhook set queries; if webhook_url_ set: webhook_id_.reset()
              (WebhookActor::hangup releases its callback, so webhooks_db is NOT erased); answer long poll; fail
              cmd_queue_, pending sends (+ clear yet_unsent_messages_/counts), bot-username resolves, downloads
              (fail_query_closing; fork: DownloadResult::Closing); if logging_out_: erase webhooks_db entry,
              rmrf(dir_, files_dir_) on scheduler 2, then finish_closing(); else finish_closing()
              (yet_unsent_stories_ is NOT failed here; its queries die with ~Client -> PromiseDeleter)
finish_closing(): if clear_tqueue_ && logging_out_: clear TQueue; if need_close_: stop();
              else keep the actor alive (answering closing errors) for
              next_authorization_time_ ? min(left, 1800) : (authorized >30 min ago ? 1 : 1800) seconds
timeout_expired(): restart in progress -> check_restart(); td_client_ alive -> ignore (fork); else stop()
stop() -> ~Client (unregister CPU contexts, destroy caches on scheduler 2) -> parent_ ActorShared dropped
       -> ClientManager::hangup_shared(id)
```

The keep-alive window makes repeated requests with a bad token cheap: they get `401`/`429 retry after` from the stopped
TDLib-less `Client` instead of creating a new TDLib instance each time. `authorization_date_` comes from the TDLib
option `authorization_date`, which TDLib sets only at login (td/telegram/AuthManager.cpp) and stores with its other
options, so for a long-lived bot it is the original login date, not the `Client` start (unverified that it is
re-sent after every TDLib start).

TDLib answers all pending requests before `authorizationStateClosed` (`Td::close_impl` -> ... -> `Td::clear` ->
`Td::clear_requests`; requests arriving in `State::Close` are answered immediately), and `Requests::on_request(close)`
answers `ok` before closing. Since results and updates travel through the same `TdCallback` -> `send_closure_later`
stream, `handlers_` is expected to be empty in `on_closed` (ordering inferred). A query whose `PromisedQueryPtr` is
destroyed unanswered (e.g. a leftover in `yet_unsent_stories_` at `~Client`) is answered by `PromiseDeleter` with
`429 retry after 5` (`QueryFailReason::Dropped`, telegram-bot-api/Query.h).

#### Graceful restart inside `Client` (fork, ~L8647-L8823)

`ClientManager` drives two calls (section 2; user docs in RESTARTS.md). `Client` side:

```
None --restart(drain_timeout, P)--> Pausing      [requires can_restart(); WebhookActor::pause(promise)]
Pausing: deadline? cancel. long poll? answer it now. can_finish_restart_pause()? -> Paused, P.ok  else poll 50 ms
Paused --continue_restart(P2)--> Draining
Draining: deadline? cancel. can_close_for_restart()? -> GoingOffline: do_send_request(setNetworkType(None))
          (5 s timeout via set_timeout_at) else poll 50 ms
GoingOffline --answer ok--> Offline (wait 0.5 s)     --error/timeout--> cancel
Offline (after 0.5 s): can_close_for_restart()? -> Closing: cancel_timeout, P2.ok, need_close_=true,
                       do_send_request(td_api::close) (Client::close() is NOT called)
                       else send_request(setNetworkType(Other)), back to Draining (deadline checked)
Closing: normal close path; stop() -> ClientManager::hangup_shared -> finish_restart creates a new Client
cancel_restart(reason): state None, generation++, is_webhook_paused_=false, cancel_timeout,
                        setNetworkType(Other) if it was GoingOffline/Offline, WebhookActor::resume,
                        P.set_error(500, reason) (no-op if P was already resolved, e.g. in Paused)
```

`is_restart_in_progress()` is true for Pausing..Offline but **false for Closing**, so once the instance is being
closed for a restart nothing can cancel it any more and `timeout_expired` falls through to the normal path.
`on_webhook_paused` only sets `is_webhook_paused_`; the 50 ms poll notices it. `drain_timeout` is
`--tdlib-restart-drain-timeout-seconds` (`ClientParameters::tdlib_restart_drain_timeout_`, default 30 s) and covers
Pausing and Draining (the Offline->Draining fallback also checks it). If the cancel happens while Paused, the ClientManager
learns it from `continue_restart` failing with `400 "Restart was cancelled"`.

* `can_restart()`: TDLib alive, authorized, not closing/logging out/`need_close_`, no restart in progress, no
  `setWebhook` in progress.
* `can_finish_restart_pause()`: no long poll, no webhook set query, webhook absent or paused (all in-flight webhook
  deliveries answered), `BotStatActor::get_active_request_count() == 0`.
* `can_close_for_restart()`: additionally empty `cmd_queue_`, `handlers_`, `pending_updates_`,
  `pending_send_message_queries_`, `yet_unsent_messages_`, `yet_unsent_stories_`, `file_download_listeners_`,
  `pending_bot_resolve_queries_` and all five `new_*_queues_`, and `delayed_upload_query_count_ == 0` (queries with
  files, which the upload throttle of `on_cmd` holds in a `SleepActor`; otherwise only the active-request count of
  `BotStatActor` covers them, which `can_finish_restart_pause` skips in a hot handover). `handlers_.empty()` relies on
  td-patch 0002 (slot retirement after 2^24-1 releases), see "Request/response path".
* During Pausing the ClientManager still forwards every query except `getUpdates` to the Client (only Draining and
  Closing hold all queries in `restart_queries_`), and `WebhookActor` sends methods returned in webhook responses
  directly to `Client::send`; both are counted by `BotStatActor` and therefore delay the pause.
* `restart_generation_` (bumped on start and cancel) makes stale `on_webhook_paused` /
  `on_restart_network_disabled` answers no-ops; `restart_webhook_generation_` vs `webhook_generation_` cancels the
  restart if the webhook changes (`process_set_webhook_query` bumps `webhook_generation_`).
* Cancelled by `close()`, `LoggingOut`/`Closing` states, deadline, failed/slow network disable, webhook change.
* Pending updates: updates already in `TQueue` are untouched (shared by `tqueue_id_`, persisted). Updates received
  from Telegram during Draining are handled (network still on); the 0.5 s Offline window catches updates already in
  flight; updates not yet fetched are fetched by the new instance from its persisted update state (td.binlog;
  `Td::close_impl` calls `updates_manager_->timeout_expired()` "save PTS and QTS" and flushes the DB).
  The webhook pause guarantees no update is being delivered when the instance closes, so none is sent twice. The new
  `Client` gets the webhook back through `ClientManager::finish_restart` (internal `setWebhook` from
  `webhooks_db`, whose value also carries `#allow<mask>`), and `allowed_updates` from the persistent TDLib option
  `xallowed_update_types`.

#### Hot handover inside `Client` (fork, `--tdlib-restart-hot-handover`; constants in `Handover.h`)

```
None --prepare_restart(P0)--> Preparing   [getOption("session_count"); requests are not delayed]
Preparing: has_hot_option_error_ -> cancel_restart (P0 error; retried with the backoff of failed restarts, never cold)
           otherwise is_hot_restart_ = true (with the flag every restart is hot); session_count < 2 or no answer in
           5 s -> log "Skip temporary key", state None, P0.ok (no temporary keys without PFS);
           otherwise setOption(xprepare_successor_key=true); wait for updateOption
           xsuccessor_key_ready=true received after that answer, or 10 s; on a timeout or an error reset the option;
           state None, P0.ok
           with session continuation instead of the key prepare_first_session_handover: setOption(xfirst_main_session)
           and setOption(xrelay_updates=true); wait up to drain_timeout for the facts xfirst_main_session_idle and the
           answer to xrelay_updates (the clean point of the relay, on_relay_clean); nothing is delayed or paused
           meanwhile; P0.ok, but the state stays Preparing until restart(), so that a close meanwhile cancels as usual
restart (hot): as above, but can_finish_restart_pause() ignores the active request count
continue_restart (hot): cut deadline = now + 2 s
Draining (hot): -> GoingOffline at once; the answer to network-off -> start_hot_retirement at once, no quiet wait ->
Retiring: setOption(xkeep_temp_auth_keys=true), setOption(xinvoke_without_updates=true); its answer is the cut:
          is_update_buffering_ (the updates with QTS, is_dropped_by_retirement, go to pending_updates_; all others
          and the answers of TDLib are handled at once, in their order); setDatabaseEncryptionKey("") (binlog barrier);
          copy_database_and_switch on scheduler 10 of webhook certificates, which has no long tasks
          (is_copying_ defers cancel_restart; the deadline is checked when the task starts and before the pointer is
          written); a changed database is copied once more after a new barrier
commit:   is_retired_, state Closing, dedup start, log "Hand over bot ...", process_pending_updates() through the gate,
          webhook_id_.reset() (WebhookActor::hangup keeps the webhook), setNetworkType(Other), P2.ok
retired:  check_retired_close (the gate, report RC2 step 3) re-checks its facts every 50 ms from timeout_expired:
          never while is_request_target_; then the lifetime of 3600 s closes it as a logged failure; when
          can_close_for_restart(), with session continuation setOption(xrelay_updates=true) once and the close after
          its answer (on_retired_relay_clean: TDLib holds no update from a result of its requests), without it at
          once; close_retired -> TDLib close with the network on;
          finish_closing stops the Client; on_closed logs the closing drops (get_closing_drop_line), skips the rmrf and
          the webhook erase of logOut
cancel_restart (hot, before the commit): reset the options of TDLib (xinvoke and xkeep after the cut, always
          xprepare_successor_key), network on also after Retiring, replay pending_updates_ normally
```

* The start policy in `authorizationStateWaitTdlibParameters` sets `xreserved_main_session_count` (1 with the flag),
  `xsingle_main_session` and `xkeep_temp_auth_keys` (true only for a successor), `xinvoke_without_updates`,
  `xprepare_successor_key` and `xsuccessor_key_ready` (empty) before `setTdlibParameters`, also without the flag,
  because the options are persistent; an error sets `has_hot_option_error_`. `database_directory` is `database_dir_`:
  `dir_` or `dir_ + "1/"` if `dir_ + "db"` contains `1`. `start_up` reads that file: if it exists but can't be read or
  contains anything but `0` or `1`, it logs an error and stops the `Client` at once (`need_close_`), so the request
  gets `429 retry after 5` and a later one starts the bot again.
  With `xcontinue_main_sessions` TDLib reserves no main session of a bot, whose `session_count` is 2, so it uses both.
* A successor (`is_successor_`) gets `on_predecessor_closed` from `ClientManager`: it clears `xsingle_main_session`,
  then `xkeep_temp_auth_keys`, so it uses all its main sessions and its watchdog keeps the keys it took over.
* `set_successor` gives the old instance the `ActorId` of the new one; updates added by the retired instance wake the
  new instance up through `wakeup_updates` (all Clients run on one scheduler).

### Actors, threads and lifetimes (which scheduler/thread, actor ownership ActorOwn/ActorShared/ActorId, who creates/destroys what, message passing via send_closure/promises)

| Actor / object | Scheduler | Owner / link | Created | Destroyed |
|---|---|---|---|---|
| `Client` | 4 (client thread, with `ClientManager`) | `ClientInfo::client_` (`ActorOwn<Client>` in ClientManager); `Client::parent_` is `ActorShared<>` to ClientManager with link token = ClientInfo id | `ClientManager::create_client_actor` (first request, webhook restore at start, `finish_restart`) | `stop()` from `finish_closing`/`timeout_expired`; ClientManager `release()`s its `ActorOwn` in `hangup_shared` |
| `td::ClientActor` "TdClientActor" | 0 (main thread) | `Client::td_client_` (`ActorOwn`) | `Client::start_up` | `td_client_.reset()` in `on_closed` |
| `Td` and TDLib internal actors | `Td` on 0; `td::Global::Global` (td/telegram/Global.cpp) derives the others from Td's scheduler: database scheduler 1, GC scheduler 2 (the reason `SharedData::get_file_gc_scheduler_id()` is 2), slow-net scheduler 3 (also used to open the binlog-only `TdDb`). Network: TDLib creates no threads of its own here; `NetQueryDispatcher` puts the main MTProto sessions (`SessionMultiProxy ...:main`, `DcAuthManager`) on `G()->get_main_session_scheduler_id()`, which is the database scheduler 1 because `use_sqlite_pmc()` is false for bots, and upload/download sessions on slow-net scheduler 3 (td/telegram/net/NetQueryDispatcher.cpp, Global.h; section 1; corrected at synthesis) | `ClientActor::td_` | `ClientActor::start_up` | with `ClientActor` after close |
| `WebhookActor` | 4 (`td::create_actor` from Client) | `Client::webhook_id_` (`ActorOwn`); back link `ActorShared<Callback>(Client, webhook_generation_)` | `finish_set_webhook` | `close` (sends `webhook_closed` with moved callback), `hangup` (releases callback silently), own errors |
| `SleepActor`s | 4 | fire-and-forget (`.release()`) | delayed file queries (`on_cmd`), `fail_query_flood_limit_exceeded`, `fail_query_conflict` | after firing |
| `MultiPromiseActorSafe` | 4 | local | `get_sticker_set_names` | after all promises |
| `BotStatActor` | 4 | `ClientInfo::stat_` (object embedded in `ClientInfo`, registered via `register_actor`; Client holds an `ActorId`) | ClientManager (`ClientInfo` ctor) | with ClientInfo (survives restarts) |
| `BotMetrics` | n/a (shared_ptr, outlives Clients) | `ClientInfo::metrics_` and `Client::metrics_` | ClientManager | with ClientInfo |

Message passing:
* Inbound: `send_closure(client, &Client::send | send_delayed | close | restart | continue_restart |
  update_tdlib_statistics)` from ClientManager; `WebhookActor::Callback` methods from `WebhookActor`;
  `Client::send` also directly from `WebhookActor` for a method returned in a 2xx webhook response (not `get*`,
  `setWebhook`, `deleteWebhook`, `close`, `logOut`), bypassing ClientManager.
* Synchronous cross-actor reads via `get_actor_unsafe()` (same scheduler only): ClientManager calls `can_restart`,
  `get_tdlib_update_count`, `get_bot_info`, `get_cache_stats`; Client calls `stat_actor_.get_actor_unsafe()` for flood
  checks and `get_active_request_count()`.
* To TDLib: `send_closure(td_client_, &ClientActor::request, id, f)`; from TDLib: `send_closure_later` to
  `on_result`/`on_tdlib_context`.
* Events to parent: `td::send_event(parent_, Event::raw(this))` once authorized, `Event::raw(nullptr)` once
  logging out/closing after authorization (ClientManager counts active clients per `tqueue_id`).
* `raw_event` (any raw event to the Client) = long-poll timer fired: `long_poll_slot_` (`td::Slot`) delivers
  `EventCreator::raw(actor_id(), 0)`; `raw_event` calls `long_poll_wakeup(true)`.
* The actor timeout (`set_timeout_in/at`) is shared by two users: restart polling and the post-close stop timer;
  `timeout_expired` disambiguates.
* Heavy memory is freed off-thread: `~Client`, `updateDeleteMessages`, `clear_tqueue` and negative-offset
  `getUpdates` use `Scheduler::destroy_on_scheduler(SharedData::get_file_gc_scheduler_id() /*2*/, ...)`; `rmrf` of the
  bot directories runs via `run_on_scheduler` on scheduler 2, webhook certificate copy/unlink and the database copy of
  hot handovers on scheduler 10.

Lifetime facts:
* Two `Client`s never share a database directory: during a restart the new `Client` is created only in
  `ClientManager::hangup_shared` after the old one stopped (TDLib's binlog lock would fail otherwise). Two `Client`s may
  share a `tqueue_id` (same bot id, different tokens, e.g. old token kept alive after revocation): `token_to_id_` is
  keyed by token, while `ClientManager::get_tqueue_id` is `user_id + (is_test_dc << 54)` and `active_client_count_`
  counts authorized Clients per `tqueue_id`.
* A `Client` whose TDLib was closed without `need_close_` lingers up to 1800 s with `td_client_` empty.

### State and persistence (in-memory state, on-disk files, formats)

In memory (per `Client`): the caches and in-flight maps listed above; `pending_updates_` (TDLib updates received
before authorization); `cmd_queue_`; `handlers_`; long poll and webhook state; restart state.

On disk, per bot (paths observed with a probe; `:` becomes `~` when colons are unsupported):

| Path | Content | Written by |
|---|---|---|
| `<dir>/<token>/` (`<token>:T/` for test DC) | TDLib database directory: only `td.binlog` (`td_test.binlog` for test DC; observed in a probe; name from `get_binlog_path` in td/telegram/TdDb.cpp). No SQLite file: all `use_*_database_` flags are false, and `TdDb::init_sqlite` deletes a stale `db.sqlite`. The binlog holds TDLib's options (config pmc, incl. `x*` options), authorization state (`auth*` keys), update state (`updates.pts`/`updates.qts`). Plus `cert.pem` of a self-signed webhook certificate | TDLib; `do_set_webhook` (copy on scheduler 10) |
| `<files-dir>/<token>/` (`--files-dir`, defaults to `--dir`, so usually the same directory as above) | downloaded/uploaded files (`store_all_files_in_files_directory`) | TDLib |
| `<dir>/tqueue.binlog` | shared `TQueue`; this bot's queue id = `tqueue_id_` | `add_update_impl` (push), `clear_tqueue`, `do_get_updates` (negative offset clears; `get(..., forget_previous=true, ...)` drops acknowledged events), `WebhookActor` |
| `<dir>/webhooks_db.binlog` | key `bot_token_with_dc_`, value `[cert/]#maxc<N>/[#ip<ip>/][#fix_ip/][#secret<s>/][#allow<mask>/]<url>` | `save_webhook`, erased in `on_webhook_closed` and on log out |

Persistent TDLib options set by `Client`: `xallowed_update_types` (custom `x*` option stored in TDLib's config pmc,
i.e. in `td.binlog`; empty = default mask) and `message_unload_delay` (fork; explicitly reset to empty when the
server option is not given, because TDLib persists it). On log out both bot directories are removed and the webhook
entry erased; the TQueue is cleared only for the `logOut` method (`clear_tqueue_`).

### Errors, limits and flood control

| Where | Rule | Result |
|---|---|---|
| `do_send` (only `send`, not `send_delayed`; not local mode, not `is_local_method`, >60 s after server start) | active requests > `1000 + updates/min`; active upload bytes > 4 GiB (with files); active uploads > `100 + updates/min / 5` (with files); `updates/min` = `get_minute_update_count*60` | `fail_query_flood_limit_exceeded`: after 3 s `429 retry after 60` (`ServerFlood`) |
| `on_cmd` (files > 100000 bytes, not local, not forced) | per-total-size leaky bucket `last_send_message_time_[size]`, min delay `clamp(size*1e-7, 0.2, 0.9)` | query delayed by a `SleepActor`; > 5 s ahead -> flood error |
| `process_send_message_query` fast path, `do_send_message`, forward/copy/album paths | `MAX_CONCURRENTLY_SENT_CHAT_MESSAGES` (310) unsent messages per chat (`yet_unsent_message_count_`) | `fail_query_flood_limit_exceeded` |
| `on_cmd` `close` | within 10 min of `first_start_time_` for bots started >10 min after server start | `429` (`CloseFlood`) |
| setWebhook / getUpdates | 1 setWebhook/s; concurrent getUpdates/conflicts delayed 3 s | `429 retry after 1` (`WebhookChangeFlood`), `409` |
| `on_cmd` | method not in `methods_` (and not `close`/`logout`) | `404 Not Found: method not found` |
| `fail_query_with_error` | TDLib 429 with "retry after N" -> `set_retry_after_error(N, TelegramFlood)`, 429 without it -> 500; <400 and 404 -> 400; 403 with server-style message (`[A-Z0-9_]` only) -> 400; for 400 the caller's `default_message` replaces the TDLib text, then known messages are rewritten (e.g. `MESSAGE_NOT_MODIFIED`, `USER_IS_BLOCKED` -> 403); codes other than 400/401/403/500 -> `400 Bad Request: <msg>` | Bot API error |
| `get_closing_error` (`fail_query_closing`, reason `Closing`) | logging out: `401 Unauthorized: invalid api-id/api-hash`, or `429 retry after` (`next_authorization_time_`), or `400 Logged out` (logOut method), or `401 Unauthorized`; closing: `500 Internal Server Error: restart` | |
| `add_update_impl` | serialized update > 256 KiB stack buffer; TQueue push failure | update dropped (`UpdateResult::Failed`) |
| `JsonUpdates` | ~4 MiB of update payload per getUpdates answer | remainder returned later |
| downloads | > 20 MiB (non-local) | `400 file is too big` |
| restart | `drain_timeout` (default 30 s) for Pausing+Draining, `RESTART_CHECK_INTERVAL` 50 ms poll, `RESTART_NETWORK_TIMEOUT` 5 s for `setNetworkType(None)`, `RESTART_OFFLINE_DELAY` 0.5 s offline window; `restart()` when `!can_restart()` -> `400 The bot can't be restarted now` | cancel with `500 <reason>` to ClientManager |
| dropped query | `PromisedQueryPtr` destroyed unanswered | `429 retry after 5` (`QueryFailReason::Dropped`) |

### Interfaces with other components (inbound/outbound calls)

Inbound:
* `ClientManager`: `send`, `send_delayed` (fork), `close`, `restart`/`continue_restart` (fork), `update_tdlib_statistics`
  (fork, periodic: `run_periodic_tasks` every second, each authorized bot once per `TDLIB_STATISTICS_PERIOD` calls),
  synchronous getters (`can_restart`, `get_tdlib_update_count`, `get_bot_info`; `get_cache_stats` from
  telegram-bot-api/ClientManagerMetrics.cpp `add_bot_metrics`). Static helpers `get_method_stat_name`,
  `get_update_type_count`, `get_update_type_stat_name` are used by telegram-bot-api/BotMetrics.cpp.
* `WebhookActor`: `webhook_verified`, `webhook_success`, `webhook_error`, `webhook_closed`, `send`, `hangup_shared`.
* TDLib (`td::TdCallback` in `start_up`): `on_result`, `on_tdlib_context`.

Outbound:
* TDLib: `ClientActor::request` (via `do_send_request`), `ClientActor::execute`.
* `TQueue` (`parameters_->shared_data_->tqueue_`): `push`, `get`, `clear`, `get_head/get_tail/get_size`.
* `webhook_db_`: `set`, `erase`.
* `WebhookActor`: `update`, `close`, `pause`/`resume` (fork).
* `BotStatActor`: `add_event<ServerBotStat::Update>`; `Query::set_stat_actor` makes queries report requests/responses.
* `BotMetrics` (fork): see below. `HeapSampler::PartGuard` around `TQueue::push`.
* Parent `ClientManager`: raw events and `hangup_shared` (implicit, by `parent_` destruction).

### Changes of this fork in this area (vs upstream e3e9dd8)

From `git diff e3e9dd8 origin/master -- telegram-bot-api/Client.{h,cpp}` (Client.cpp +449/-17, Client.h +111/-1):

* **Constructor**: extra `std::shared_ptr<BotMetrics> metrics`, `double first_start_time`; destructor unregisters CPU
  contexts.
* **Graceful restart**: `restart`, `continue_restart`, `can_restart`, `is_restart_in_progress`,
  `can_finish_restart_pause`, `can_close_for_restart`, `check_restart`, `on_restart_network_disabled`,
  `on_webhook_paused`, `cancel_restart`, `TdOnRestartNetworkTypeCallback`, `RestartState` members; hooks in `close`,
  `LoggingOut`/`Closing` handling and `timeout_expired` (which now ignores the timeout while TDLib is alive).
* **`send_delayed`/`do_send`**: queries delayed by a restart skip the flood checks; `do_send` sets the method stat id.
* **`first_start_time_`** replaces `start_time_` in the 10-minute `close` flood check, so restarts don't reset it.
* **`message_unload_delay`** TDLib option from `--message-unload-delay-seconds`.
* **Metrics hooks**: CPU contexts (`register_context` in `start_up`, `on_tdlib_context`), `on_tdlib_update`,
  `tdlib_update_count_` (restart memory estimate without heap sampling), `update_tdlib_statistics` with
  `getStorageStatisticsFast` (allowed for bots only by the TDLib patch) + `getMemoryObjectCounts` (added by the patch;
  td-patches/0001-memory-object-counts.patch, td-patches/README.md),
  `TdOnDownloadFileCallback` marks files that were already downloaded (`cached_download_file_ids_`), `do_get_file`
  counts speculative "too big" rejections,
  `on_update(type, Queued|Filtered|Failed)`, `HeapSampler::PartGuard(Updates)` around `TQueue::push`,
  `on_updates_fetched`, `on_download_finished(Completed|Cached|TooBig|Error|Closing)` with `cached_download_file_ids_`,
  `on_input_file(Upload|LocalPath|FileId|Url)` in `get_input_file`, `metrics_` passed to `WebhookActor`,
  `QueryFailReason` on every `set_retry_after_error`/`fail_query_closing`, static `method_stat_ids_`/`method_stat_names_`
  built in `init_methods`, `get_cache_stats`.

### How to extend (concrete recipes: exactly which places to touch, in order, for typical modifications in this area)

**A. Cache a new field of a TDLib object** (e.g. a new `supergroupFullInfo` field):
1. Add the field to the struct in Client.h (`UserInfo`, `SupergroupInfo`, `ChatInfo`, ...).
2. Fill it in `on_update` (full-info cases) or in the static `add_user`/`add_group`/`add_supergroup` (base objects);
   for a `td_api::chat` field set it in the `updateNewChat` case *and* add a `case` for its `updateChat*` update that
   calls `add_chat(id)` and `CHECK(chat_info->type != ChatInfo::Type::Unknown)`.
3. Read it in the serializer. Do not add eviction: many `CHECK`s assume cached objects persist. Full-info fields are
   present only after TDLib loaded the full info (see `process_get_chat_query`), so a serializer used outside
   `getChat` must tolerate the default value.
4. Big fields inside `UserInfo`/`ChatInfo`/... are freed with their container on scheduler 2 by `~Client`; a new
   top-level cache container must be added to the `destroy_on_scheduler` list in `~Client` (note that
   `business_connections_` is currently not in it).

**B. Handle a new TDLib update that becomes a Bot API update**:
1. Append a value to `UpdateType` right before `Size` (append-only: bit positions are persisted in
   `xallowed_update_types` and webhooks_db `#allow`; `static_assert(UpdateType::Size <= BotMetrics::MAX_UPDATE_TYPES)`,
   64). Merge hazard: upstream/master already appends `WidgetQuery`, `SharedWidgetQuery` after `StopMessageDraft`
   (bits 29, 30). A fork-only type added at bit 29 now would change meaning after the merge and corrupt persisted
   masks, so either merge upstream first or reserve the upstream values before the fork's.
2. Add its name to `get_update_type_name` (the `default: UNREACHABLE()` there crashes otherwise). Nothing else is
   needed for parsing: `get_allowed_update_types` loops over all `UpdateType` values and compares names, and
   `getWebhookInfo` lists them the same way (`JsonUpdateTypes`, which hides `CustomEvent`/`CustomQuery`).
   `DEFAULT_ALLOWED_UPDATE_TYPES` includes every type except the explicitly subtracted `ChatMember`,
   `MessageReaction`, `MessageReactionCount`; subtract the new one there if it must be opt-in. Bots whose stored mask is the default (stored as empty) get the new type automatically; bots with an
   explicit mask do not.
3. Add a `case` in `on_update` calling a new `add_*` method; declare it in Client.h.
4. In `add_*`, if serialization needs only caches TDLib guarantees, call `add_update(type, JsonX(...), timeout,
   webhook_queue_id)`. If it needs a message/sticker-set name that may be missing, use a keyed queue with
   `has_active_request_` + state machine like `process_new_callback_query_queue`. `webhook_queue_id` follows the
   convention `<key id> + (k << 33)` with a per-kind `k`; the fork uses k = 1..15 (12 twice) and upstream/master adds
   k = 16 for widget queries, so pick an unused `k` (17+) for a fork-only kind (delivery semantics of the queue id:
   section 7).
5. If you add a queue/map holding partially handled updates or queries: add it to `can_close_for_restart`, to
   `get_cache_stats` (`pending_update_chat_count`), and fail/clear it in `on_closed`; respect
   `logging_out_ || closing_` at the start of the processing function.

**C. Add a TDLib request with a new result handler**:
1. Forward-declare `class TdOnXCallback;` in Client.h (templated ones next to `TdOnCheck*`).
2. Define it in the `TdOn*` region (~L6796-L8633) before first use: store `Client *`/`const Client *`, `PromisedQueryPtr`,
   continuation; in `on_result`: `if (error) return fail_query_with_error(std::move(query_), move_object_as<td_api::error>(result)[, "default"]);`
   then `CHECK(result->get_id() == td_api::T::ID)` and `answer_query(...)`.
3. Call it via `send_request` (handles closing synchronously); use `do_send_request` only for lifecycle/maintenance
   requests that must reach TDLib while closing (it `CHECK`s that `td_client_` is alive).
4. Check that TDLib allows the function for bots: many `Requests::on_request` overloads in td/telegram/Requests.cpp
   start with `CHECK_IS_USER()` and answer `400 "The method is not available to bots"` (the fork had to patch TDLib
   for `getStorageStatisticsFast`). Lifting such a restriction is a TDLib patch (td-patches/, section 8).

**D. Add a TDLib option or change TDLib parameters**: in `on_update_authorization_state`,
`authorizationStateWaitTdlibParameters` branch, before `setTdlibParameters`. If the option is persistent in TDLib,
send an explicit `optionValueEmpty` when not configured (pattern of `message_unload_delay`). Add the value to
`ClientParameters` and parse it in `telegram-bot-api.cpp` (with an `options.add_check` range check, as for
`message-unload-delay-seconds`). TDLib queues these `setOption`s until its database is opened (pre-authentication
requests), so they take effect before authorization. Options are per TDLib instance, so a changed value takes
effect for running bots only at their next TDLib start (server restart or fork graceful restart). Note that
`setTdlibParameters` fields such as `use_file_database_` are not persisted options: enabling one would create
`db.sqlite` in every bot directory.

**E. Track a new Client-side metric**: add a method to `BotMetrics`, call it from `Client` through `metrics_`; for
values that come from TDLib, add a request with an `is_*_request_active_` guard in `update_tdlib_statistics` (it is
already skipped while unauthorized/closing/restarting) and a `TdOn*Callback` that clears the guard.

**F. Change restart conditions**: preconditions in `can_restart`; pause condition in `can_finish_restart_pause`;
close condition in `can_close_for_restart`; transitions/timeouts in `check_restart`; every path that closes or logs out
must call `cancel_restart` while `is_restart_in_progress()`. `handlers_.empty()` and the `empty()` of any new
`td::Container` are exact only with td-patch 0002 (see the overflow note in "Request/response path").

**G. Add a new Bot API method** (wiring only): declare `process_x_query` in Client.h, add
`methods_.emplace("lowercasename", &Client::process_x_query)` in `init_methods` (the metric id is derived
automatically: ids are assigned to the sorted method names, so they shift when a method is added; they are not
persisted, `BotMetrics` keeps a `std::map` keyed by id, so this is harmless); add it to `is_local_method` only if it
must bypass the `do_send` flood checks (today: `close`, `logout`, `getme`, `getupdates`, `setwebhook`,
`deletewebhook`, `getwebhookinfo`). Return `td::Status::Error(code, msg)` from `process_x_query` for synchronous
argument errors (converted by `on_cmd` through `fail_query_with_error`).

### Pitfalls, invariants and upstream-merge hotspots

* `get_unix_time()` `CHECK`s `was_authorized_`; guard any use on paths reachable before authorization
  (`finish_closing` relies on short-circuit evaluation).
* `send_request` calls the handler **synchronously** with the closing error when `closing_ || logging_out_`; code after
  `send_request` must not use references into containers the callback may modify (callers use `return send_request(...)`).
* Caches are filled only from updates/results; TDLib ordering (object updates before references, results ordered after
  preceding updates through the single `send_closure_later` stream) is what makes `CHECK(user_info != nullptr)` safe
  (ordering across threads inferred, not verified in the actor internals). Never skip `updateUser`/`updateNewChat`/
  `updateSupergroup` etc., never evict them.
* Updates other than the four allowed kinds are buffered in `pending_updates_` until authorization; anything needed
  during the auth flow must be added to `allow_update_before_authorization`.
* `add_message` replaces the `MessageInfo` object: a `const MessageInfo *` obtained earlier for the same id dangles
  afterwards. `get_message` returns `nullptr` for cached polls unless `force_cache`.
* `delete_message`'s `only_from_cache` parameter is unused; unloads and real deletions are handled identically.
* `get_actor_unsafe()` calls between `ClientManager` and `Client`/`BotStatActor` are only safe because all live on
  scheduler 4; moving `Client`s to other schedulers requires replacing them with messages.
* The actor timeout is shared by restart polling and the stop-after-close timer; `cancel_timeout()` in restart code
  is safe only because `can_restart()` requires a live TDLib (no stop timer pending).
* `need_close_` decides between "stop after Closed" and "linger"; keep `Client::close` idempotent (it sends `close`
  to TDLib only while `!closing_`, and only arms the stop timer when TDLib is already gone).
* `UpdateType` is append-only; `methods_`/`method_stat_ids_` are process-wide statics initialized once.
* Big containers must be destroyed on scheduler 2 (`destroy_on_scheduler`) to avoid stalling scheduler 4.
* Restart correctness depends on `can_close_for_restart` listing every structure that waits for TDLib or holds
  partially handled updates; a new one omitted there can be lost when the instance closes.
* Restart liveness depends on `handlers_.empty()` becoming true, which stock `td::Container` does not guarantee: a
  slot whose generation overflows after 16,777,215 releases is retired and keeps `size() > 0` forever. Such an
  instance could never be gracefully restarted (every attempt is cancelled after `drain_timeout` while the bot's
  queries wait; ClientManager retries with backoff). `td-patches/0002-container-retired-slots.patch` fixes it; keep it
  on every TDLib bump until TDLib has an equivalent fix (`container-test` checks it). Upstream does not use
  `handlers_.empty()`, but upstream's `WebhookActor` relies on `connections_.size()` the same way (07-webhook.md).
* `delete_message` on an uncached id leaves a `nullptr` entry in `messages_` (`operator[]`), see Message cache; do not
  copy the `std::move(map[key])` idiom into new code that may see unknown keys - use `get_pointer` + `erase`.
* Invariant of `yet_unsent_message_count_` (not in `can_close_for_restart`): it is incremented immediately before the
  `send_request` of a send/forward/album and decremented on the callback error, for `nullptr` entries of
  `forwardMessages` results (`TdOnForwardMessagesCallback`), and per message in `extract_yet_unsent_message_query_id`
  (`updateMessageSendSucceeded/Failed`); `TdOnSendMessageAlbumCallback` `CHECK`s the result size. So a non-zero count
  always has a matching entry in `handlers_` or `yet_unsent_messages_`, and new send paths must keep this pairing.
* Upstream-merge hotspots (upstream/master = Bot API 10.5, 56 commits ahead):
  * `UpdateType` enum tail and `webhook_queue_id` offsets (upstream adds `WidgetQuery`/`SharedWidgetQuery` and
    `k = 16`), see recipe B;
  * `start_up` local `TdCallback` (fork `check_context`), `on_tdlib_context`;
  * `on_update_authorization_state` (fork `message_unload_delay`, `update_tdlib_statistics`, `cancel_restart`);
  * head of `on_update` (`tdlib_update_count_`); upstream adds widget-query updates and new `UserInfo`/
    `SupergroupInfo` fields (`ton_wallet_card`, `share_theme`);
  * `add_user` becomes non-static upstream and stores `my_bot_type_` for `my_id_` (bot flags removed from
    `UserInfo`), `process_get_me_query` checks `my_bot_type_`;
  * newer TDLib in upstream changes `SleepActor` and `run_on_scheduler` lambdas (no `td::Unit`/`Result` argument): fork
    hunks in `fail_query_flood_limit_exceeded` (`ServerFlood`), `on_cmd` (`first_start_time_`, `CloseFlood`),
    `on_closed` (download metrics) and `webhook_closed` conflict textually;
  * `timeout_expired`, `close`, `do_send`/`send_delayed`, `add_update_impl` (metrics + `HeapSampler::PartGuard`),
    `do_get_file`/`on_file_download`/`get_input_file` (metrics), Client.h private member block (restart and metrics
    state), and the constructor signature used by `ClientManager::create_client_actor`.

### Open questions

* (Mostly resolved) TDLib answers every pending request before `authorizationStateClosed` (`Td::clear` ->
  `Td::clear_requests`), so `on_closed` not clearing `handlers_` is fine; what remains unverified is the cross-thread
  ordering guarantee between those answers and the `Closed` update (both go through `TdCallback` on scheduler 0 and
  `send_closure_later` to scheduler 4). Leftovers would be answered by `PromiseDeleter` (`429 retry after 5`).
* After `logOut`, TDLib does not seem to reset `authorization_date` (it is only set at login in AuthManager), so the
  post-logout linger is probably 1 s for bots logged in >30 min ago and 1800 s otherwise (unverified at runtime).
* (Resolved, see Pitfalls) `yet_unsent_message_count_` is paired with `handlers_`/`yet_unsent_messages_` entries.
* During Draining, `add_update_impl` -> `long_poll_wakeup(false)` sends `setBotUpdatesStatus` (via `send_request`,
  i.e. a `handlers_` entry) for long-polling bots with >= 200 pending updates once per `BOT_UPDATES_WARNING_DELAY`
  (30 s), briefly extending the drain (code path confirmed; impact harmless).
* (Estimated by a simulation with assumed latencies; fixed by td-patch 0002) The `handlers_` slot retirement is
  reachable. A discrete-event model of `handlers_` (Poisson arrivals, one create per TDLib request, erase after the
  result handler, LIFO reuse, 30-99% of requests answered locally in 0.2-2 ms, the rest with a median of 80 ms; not in
  the repository) gives the hottest slot about 0.4 of all creations at 1-5 requests/s and less at higher rates, so a
  bot with 100-3000 TDLib requests/s overflows a slot after roughly 1-30 days of instance uptime (order of magnitude).
* Should `on_closed` also fail `yet_unsent_stories_` with the closing error like pending message sends (today they
  are answered `429 retry after 5` by `PromiseDeleter` at `~Client`, unless TDLib sends `updateStoryPostFailed`
  before closing - unverified)? Upstream behaviour, not changed by the fork.
* `Client::context_` (`td::ActorContext`) is unused. (Answered at synthesis: TDLib network placement is mapped from
  code in section 1 - main sessions on scheduler 1, file transfers on 3, no TDLib-owned threads; per-thread CPU with
  real bots is still unmeasured.)

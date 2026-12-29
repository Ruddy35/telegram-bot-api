## 6. Updates pipeline and JSON serialization

### Purpose and scope

This section covers how a TDLib update becomes a Bot API update and how it reaches the bot, plus the JSON layer that
every Bot API object goes through:

* the `Json*` serializer classes in `telegram-bot-api/Client.cpp` (~L484-L6795 and `JsonUpdates` ~L17989 at cbd8511):
  the `td::JsonBuilder` model, conventions, and how to add a field or a new object type;
* the update pipeline: `Client::on_update` dispatch of update-producing TDLib updates, the per-key pre-processing queues
  (`new_*_queues_`), `add_update`/`add_update_impl`, the `allowed_updates` bitmask, update type names and the fork's
  update metric ids, expiry timeouts and webhook ordering keys;
* the `td::TQueue` contract (td/tddb/td/db/TQueue.{h,cpp}): ids, `push`/`get`/`forget`/`clear`/`run_gc`, limits,
  binlog format;
* consumers: `getUpdates` long polling (`process_get_updates_query`, `do_get_updates`, `long_poll_wakeup`, 409
  conflicts) and the Client side of webhooks (`setWebhook`/`deleteWebhook`/`getWebhookInfo`, the `WebhookActor`
  callbacks, how `WebhookActor` pulls from the queue).

Out of scope: cache maintenance in `on_update` and lifecycle (section 4, [04-client-core.md](04-client-core.md)),
`TQueue`/`webhooks_db` creation and webhook restore at startup, restart orchestration (section 2,
[02-client-manager.md](02-client-manager.md)), `Query`, `answer_query`, `JsonQueryOk` (section 3,
[03-query.md](03-query.md)), HTTP/TLS details of `WebhookActor` connections. Fork user docs:
[METRICS.md](../../METRICS.md) (update and webhook metrics), [RESTARTS.md](../../RESTARTS.md) (no loss or
duplication of updates during restarts).

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| `td/tdutils/td/utils/JsonBuilder.h` | `Jsonable`, `VirtuallyJsonable`, `JsonBuilder`, `JsonValueScope`, `JsonObjectScope`, `JsonArrayScope`, `JsonTrue`/`JsonFalse`/`JsonBool`/`JsonInt`/`JsonLong`/`JsonFloat`/`JsonString`/`JsonRawString`/`JsonRaw`, `json_object`, `json_array`, `json_encode` | Streaming JSON writer used by every serializer |
| `telegram-bot-api/Client.h` ~L147-L333 | 187 forward declarations `class JsonXxx;` (nested in `Client`), plus `class JsonUpdates;` at ~L1191 (188 in total) | Every serializer is a private nested class of `Client` |
| `telegram-bot-api/Client.cpp` ~L484-L6795 | 187 `class Client::JsonXxx final : public td::Jsonable` (the 188th, `JsonUpdates`, is at ~L17989); out-of-line `JsonRichMessageButton::store` (~L986), `JsonRichBlock::store` (~L4565), `JsonMessage::store` (~L4807-L5494) | Bot API object serializers (updates and method results) |
| Client.cpp ~L18360-L18664 | `json_store_file`, `json_store_thumbnail`, `json_store_callback_query_payload`, `json_store_administrator_rights`, `json_store_permissions`, `json_store_rarity`, `json_store_style`, `json_store_inline_keyboard_button_type`, `json_store_horizontal_alignment`, `json_store_message_sender` | Helpers that add several fields to an already open `td::JsonObjectScope` |
| Client.h ~L1589-L1659 | `enum class UpdateType` (29 values + `Size`), `DEFAULT_ALLOWED_UPDATE_TYPES` | Update types; bit positions are persisted |
| Client.cpp ~L449-L460 | `get_update_type_count`, `get_update_type_stat_name` (fork) | Metric ids = `UpdateType` ordinals |
| Client.cpp ~L9891-L10311 | `on_update` (message cases `updateNewMessage`/`updateMessageContent`/`updateMessageEdited` ~L9905-L9950; other update-producing cases ~L10216-L10296; `xallowed_update_types` option ~L10197) | TDLib update dispatch |
| Client.cpp ~L9039-L9129 | `on_get_reply_message`, `on_get_edited_message`, `on_get_callback_query_message`, `get_sticker_set_names`, `on_get_sticker_set_name` | Continuations of the pre-processing queues |
| Client.cpp ~L18666-L18856 | `get_update_type_name`, `get_allowed_update_types`, `update_allowed_update_types`, `UpdateJsonable<T>`, `add_update<T>`, `add_update_impl` | Filtering, serialization, push to `TQueue`, consumer wakeup |
| Client.cpp ~L18858-L19248 | `add_new_message`, `add_message_update`, `add_update_poll`, ..., `add_new_guest_query`, `process_new_callback_query_queue`, `process_new_business_callback_query_queue` | One producer per Bot API update kind |
| Client.cpp ~L19263-L19487 | `need_skip_update_message`, `get_same_chat_reply_to_message_id` | Which message updates are sent; which replied message must be prefetched |
| Client.cpp ~L19758-L20135 | `get_message_sticker_set_ids`, `process_new_message_queue`, `process_new_business_message_queue`, `process_new_guest_query_queue`, `delete_message`, `add_message`, `create_message`, `create_business_message`, `update_message_content`, `on_update_message_edited` | Message pre-processing and the message cache used by `JsonMessage` |
| Client.cpp ~L17331-L17749 | `process_get_updates_query`, `process_set_webhook_query`, `process_get_webhook_info_query`, `webhook_verified`, `save_webhook`, `webhook_success`, `webhook_error`, `webhook_closed`, `on_webhook_closed`, `do_set_webhook`, `on_webhook_certificate_copied`, `finish_set_webhook` | Consumer selection and webhook management |
| Client.cpp ~L17912-L18120 | `abort_long_poll`, `fail_query_conflict`, `JsonUpdates`, `do_get_updates`, `long_poll_wakeup` | Long polling |
| Client.cpp ~L6664-L6723 | `JsonUpdateTypes`, `JsonWebhookInfo` | `getWebhookInfo` result |
| `telegram-bot-api/WebhookActor.h` | `WebhookActor` (+ `Callback`), `JsonUpdate` | Webhook delivery; `JsonUpdate` wraps a stored update for both consumers |
| `telegram-bot-api/WebhookActor.cpp` | `load_updates`, `drop_event`, `on_update_ok`, `on_update_error`, `send_update`, `handle`, `pause`/`resume`/`check_paused` (fork) | Pulls from `TQueue`, per-key ordering, retries |
| `td/tddb/td/db/TQueue.{h,cpp}` | `TQueue`, `TQueue::EventId`, `Event`, `RawEvent`, `TQueueImpl`, `TQueueBinlog<BinlogT>`, `TQueueLogEvent` | Persistent per-bot update queue |
| `telegram-bot-api/ClientParameters.h` | `SharedData::tqueue_`, `webhook_db_`, `event_buffer_[1000]`, `get_unix_time` | Shared, single-threaded queue state |
| `telegram-bot-api/BotMetrics.{h,cpp}` | `on_update`, `on_updates_fetched`, `on_webhook_result`, `on_webhook_update_dropped`, `MAX_UPDATE_TYPES=64` | Fork metrics of the pipeline |
| `test/restart/fake_updates.cpp` | `restart-test-fake-updates` | Test tool writing fake `"message":{...}` events into `tqueue.binlog` |

### How it works (step-by-step data/control flow)

#### 6.1 Overview

```
TDLib --updateXxx--> Client::on_result(id 0) -> on_update(switch)            [scheduler 4]
  | (before authorization: kept in pending_updates_, see section 4)
  |-- message-like updates --> new_*_queues_[key] (FIFO, one async step at a time):
  |      prefetch replied/callback message, sticker set names --> need_skip_update_message
  |      --> add_message_update / add_update(CallbackQuery|GuestMessage|BusinessMessage ...)
  |-- other updates --> add_update_xxx --> add_update(type, JsonXxx(...), timeout, webhook_queue_id)
  v
add_update_impl: mask check -> serialize `"<type name>":<json>` -> TQueue::push(tqueue_id_, data,
                 unix_now + timeout, extra = webhook_queue_id) -> wake ONE consumer:
     webhook_url_ empty  -> long_poll_wakeup(false)   (getUpdates)
     else                -> send_closure(webhook_id_, &WebhookActor::update)
getUpdates: do_get_updates -> TQueue::get(from = offset, forget_previous = true) -> JsonUpdates
webhook:    WebhookActor::load_updates -> TQueue::get(forget_previous = false) -> FIFO per extra
            -> POST JsonUpdate -> 2xx -> TQueue::forget(event)
Both consumers emit {"update_id":<event id>,\n<stored data>}.
```

#### 6.2 JSON serialization model

* A serializer is `class Client::JsonXxx final : public td::Jsonable` with a constructor that stores **raw pointers or
  references** (`const td_api::xxx *`, `const td::string &`, `const MessageInfo *`, `const Client *`) and a
  `void store(td::JsonValueScope *scope) const`. `JsonValueScope::operator<<` calls `store` for any `Jsonable`
  (JsonBuilder.h `JsonValueScope`). Nothing is copied; serialization must run synchronously inside the full-expression
  that built the object (`answer_query(JsonXxx(...), ...)`, `add_update(..., JsonXxx(...), ...)`).
* Inside `store`: `auto object = scope->enter_object();` then `object("field", value)`, or
  `auto array = scope->enter_array(); array << value;`. The scope closes `}`/`]` in its destructor. A value is one of:
  `int32` (`JsonInt`), `int64` (`JsonLong`), `double` (`JsonFloat`), `td::Slice`/`const char *`/`td::string`
  (`JsonString`), `td::JsonTrue()`, `td::JsonBool(b)` (`operator<<(bool)` is deleted, so a plain `bool` does not
  compile), another `Jsonable`, `td::json_object([&](auto &o) {...})`, `td::json_array(vector, lambda)`,
  `td::JsonRaw(slice)` (pre-serialized JSON, inserted verbatim), `td::JsonRawString(bytes)` (quoted, escaped, no UTF-8
  validation: bytes >= 0x80 are copied as is, so the response then carries the raw invalid bytes).
* A `JsonValueScope` accepts exactly one non-`Jsonable` value (`CHECK(!was_)` in `JsonValueScope::operator<<`); a
  `store` must write one value (one `enter_object()`/`enter_array()` or one scalar) into `scope`.
* `JsonString` re-encodes UTF-8 and `CHECK`s on invalid UTF-8 (JsonBuilder.cpp `operator<<(..., const JsonString &)`).
  Every string that may contain arbitrary bytes is therefore guarded: `td::check_utf8(x) ? object(k, x) :
  object(k, td::JsonRawString(x))` (callback data in `json_store_callback_query_payload`, invoice payloads in
  `JsonShippingQuery`/`JsonPreCheckoutQuery`, local file paths in `json_store_file`, webhook URL/error in
  `JsonWebhookInfo`); invalid inline keyboard callback data is replaced by `"INVALID"`
  (`json_store_inline_keyboard_button_type`). The guard is needed for TL `bytes` fields (e.g.
  `callbackQueryPayloadData.data`, `updateNewPreCheckoutQuery.invoice_payload`); TL `string` fields are not guarded
  consistently (e.g. `JsonBotSubscriptionUpdated` writes `updateUserSubscription.payload` directly), relying on TDLib
  returning valid UTF-8 for `string` (unverified). When in doubt, guard.
* Bot API conventions used throughout: optional fields are emitted only when non-default (`if (x != 0)`,
  `if (!s.empty())`, `if (flag) object(k, td::JsonTrue())`); always-present booleans use `td::JsonBool`; 64-bit
  identifiers that may exceed 2^53 are strings (`td::to_string(inline_query_id_)`, `custom_emoji_id`, `media_group_id`,
  `effect_id`, `chat_instance`); message ids are converted with `as_client_message_id[_unchecked]` (TDLib id >> 20;
  `as_client_message_id` `CHECK`s that the id is a server id, i.e. a multiple of 2^20, `_unchecked` returns 0
  otherwise); user and chat ids are numbers.
* Serializers read the `Client` caches at `store` time: `JsonUser` tolerates a missing user (empty `first_name`),
  `JsonChat` does `CHECK(chat_info != nullptr)`, `JsonCommunity` `CHECK`s too, `JsonMessage` reads replied messages
  through `get_reply_to_message_info`, `JsonSticker` uses `sticker_set_names_` (hence the sticker-set prefetch).
* Fields shared by several objects are factored into `json_store_*` member helpers taking a `td::JsonObjectScope &`
  (e.g. `json_store_file` writes `file_id`, `file_unique_id`, `file_size`, and `file_path` only with `with_path = true`
  and a completed download; it writes nothing for `file->id_ == 0`). Classes that need a class
  defined later declare `store` in-class and define it after the dependencies (`JsonMessage::store` ~L4807 is after all
  content serializers; `JsonChat` embeds `JsonMessage` for `pinned_message`).
* Switches over TDLib constructor ids end with `default: UNREACHABLE();` in most serializers (76 `UNREACHABLE` in
  Client.cpp); `JsonExternalReplyInfo` logs an error instead.
* Top-level encoding: `td::json_encode<T>(value)` (JsonBuilder.h) starts with a 256 KiB stack buffer and grows on the
  heap (`StringBuilder(..., use_buffer = true)`), so "JSON buffer overflow" is practically unreachable.

#### 6.3 `add_update` / `add_update_impl` (~L18791-L18856)

1. `add_update<T>(type, const T &update, timeout, webhook_queue_id)` wraps the serializer into
   `UpdateJsonable<T>` (a `td::VirtuallyJsonable`) to type-erase it and calls `add_update_impl`.
2. `update_last_synchronization_error_date()`; `last_update_creation_time_ = now`.
3. If bit `type` of `allowed_update_types_` is 0: debug log, `metrics_->on_update(type, Filtered)`, return.
4. `BotStatActor::add_event<ServerBotStat::Update>`: statistics page, and the per-minute update count raises the
   active-request flood threshold in `Client::do_send` (`1000 + updates per minute`); filtered updates do not count.
5. Serialize into a `td::JsonBuilder` over a 256 KiB `StackAllocator` buffer with `use_buffer = true` (grows on the
   heap): `jb.enter_value() << get_update_type_name(type); ":"; jb.enter_value() << update;` - the stored record
   is a **key:value fragment without braces**, e.g. `"message":{"message_id":1,...}` (confirmed by a probe). A
   `StringBuilder` error logs "JSON buffer overflow" and counts `Failed` (practically unreachable).
6. `TQueue::push(tqueue_id_, data, get_unix_time() + timeout, webhook_queue_id, EventId())` inside
   `HeapSampler::PartGuard(MemoryPart::Updates)` (fork: queue memory is accounted separately from TDLib memory).
7. Success: `on_update(type, Queued)`, then `wakeup_updates()`: `long_poll_wakeup(false)` if no webhook URL, else
   `WebhookActor::update`; a retired instance of a hot handover wakes up the new instance instead
   (`send_closure(successor_, &Client::wakeup_updates)`), because only the new one has the long polling request and
   the webhook. Failure (`Data is too big` > 512 KiB, `Queue is full`, `Queue size is too big`, `Queue
   identifier is invalid`, or "already expired" only when `unix_now + timeout <= 0`): `on_update(type, Failed)` and
   only a `LOG(DEBUG)` - the update is silently lost at the default verbosity. A `timeout <= 0` with a positive
   `expires_at` is **accepted** (counted `Queued`) and then dropped by the next `TQueue::get` once
   `expires_at < unix_now`, so producers must skip non-positive timeouts themselves.

`JsonUpdate` (WebhookActor.h) turns a record back into an object: `{"update_id":<id>` + `JsonRaw(",\n")` +
`JsonRaw(data)` + `}`; output observed: `{"update_id":576533257,\n"message":{...}}`.

#### 6.4 Update types and `allowed_updates`

* `UpdateType` (Client.h ~L1589, comment "append only before Size"): Message 0, EditedMessage 1, ChannelPost 2,
  EditedChannelPost 3, InlineQuery 4, ChosenInlineResult 5, CallbackQuery 6, CustomEvent 7, CustomQuery 8,
  ShippingQuery 9, PreCheckoutQuery 10, Poll 11, PollAnswer 12, MyChatMember 13, ChatMember 14, ChatJoinRequest 15,
  ChatBoostUpdated 16, ChatBoostRemoved 17, MessageReaction 18, MessageReactionCount 19, BusinessConnection 20,
  BusinessMessage 21, EditedBusinessMessage 22, BusinessMessagesDeleted 23, PurchasedPaidMedia 24, ManagedBot 25,
  GuestMessage 26, Subscription 27, StopMessageDraft 28.
* `get_update_type_name` (~L18666) maps each to the Bot API name (`chat_boost`, `removed_chat_boost`,
  `deleted_business_messages`, `stopped_message_generation`, ...); `default: UNREACHABLE()`. The same name is the JSON
  key of the update, the `allowed_updates` token, the `getWebhookInfo.allowed_updates` item and the `type` label of
  `tgbotapi_bot_updates_total` (fork `get_update_type_stat_name`).
* `allowed_update_types_` is a `uint64` bitmask over ordinals. `DEFAULT_ALLOWED_UPDATE_TYPES` = all bits below `Size`
  minus `ChatMember`, `MessageReaction`, `MessageReactionCount`.
* `get_allowed_update_types(arg, is_internal)` (~L18732): empty arg or invalid JSON -> 0 ("no change"); a JSON number
  is accepted only for internal queries (webhook restore, value > 0); an array with a non-string element -> 0; names are
  lowercased and matched against all types, unknown names are silently ignored; an array giving no known type
  (including `[]`) -> DEFAULT.
* `update_allowed_update_types(query)` (~L18774) is called by `getUpdates`, by `setWebhook` (also in the "webhook is
  not modified" path, which then calls `save_webhook`) and by `finish_set_webhook`. On change it sets the mask and
  persists it as TDLib option `xallowed_update_types` (`setOption`; `optionValueEmpty` for DEFAULT, else the integer).
  TDLib stores `x*` options in its config pmc and re-emits `updateOption` on start, which `on_update` (~L10197) applies,
  so the filter survives server restarts and the fork's TDLib restarts also for long-polling bots.
* Filtering happens at enqueue time only; already queued updates are not re-filtered.
* Consequence for a newly added type: bots whose stored mask is DEFAULT (`optionValueEmpty`, no `#allow`) get the new
  type automatically if it is in the new DEFAULT; bots with an explicit stored mask have its bit 0 and do not receive
  it until they pass `allowed_updates` again.
* `JsonUpdateTypes` lists set bits except `custom_event`/`custom_query`; `getWebhookInfo` shows `allowed_updates` only
  when the mask is not DEFAULT.

#### 6.5 Producers: expiry and webhook ordering key

`timeout` becomes `expires_at = unix_now + timeout`; `webhook_queue_id` becomes `TQueue` `extra` and is used only by
`WebhookActor` to serialize deliveries with the same key (0 = no ordering).

| Update type(s) | Producer (Client.cpp) | timeout, s | webhook_queue_id |
|---|---|---|---|
| message, edited_message, channel_post, edited_channel_post | `process_new_message_queue` -> `add_message_update` | `date_or_edit_date + 86400 - now` | `chat_id` |
| inline_query | `add_new_inline_query` | 30 | `user_id + (1 << 33)` |
| chosen_inline_result | `add_new_chosen_inline_result` | 600 | `user_id + (2 << 33)` |
| callback_query (chat, business, inline) | `process_new_callback_query_queue`, `process_new_business_callback_query_queue`, `add_new_inline_callback_query` | 150 | `user_id + (3 << 33)` |
| shipping_query, pre_checkout_query | `add_new_shipping_query`, `add_new_pre_checkout_query` | 150 | `user_id + (4 << 33)` |
| my_chat_member / chat_member | `add_update_chat_member` (only user members; `is_my = user_id == my_id_`) | `date + 86400 - now` | `chat_id + (5 << 33)` / `user_id + (6 << 33)` |
| chat_join_request | `add_update_chat_join_request` | `date + 86400 - now` | `user_id + (6 << 33)` |
| chat_boost / removed_chat_boost (`expiration_date_ == 0`) | `add_update_chat_boost` | `start_date + 86400 - now` | `chat_id + (7 << 33)` |
| message_reaction / message_reaction_count | `add_update_message_reaction[_count]` | `date + 86400 - now` | `chat_id + (8 << 33)` / `(9 << 33)` |
| business_connection | `add_update_business_connection` | 86400 | `user_id + (10 << 33)` |
| business_message, edited_business_message, deleted_business_messages | `process_new_business_message_queue`, `add_update_business_messages_deleted` | message rule / 86400 | `chat_id + (11 << 33)` |
| purchased_paid_media / guest_message | `add_update_purchased_paid_media` / `process_new_guest_query_queue` | 86400 / message rule | `user_id + (12 << 33)` / `chat_id + (12 << 33)` |
| managed_bot, subscription | `add_update_managed_bot`, `add_update_subscription` | 86400 | `user_id + (13 << 33)`, `(14 << 33)` |
| stopped_message_generation | `add_update_stopped_message_generation` | 150 | `chat_id + (15 << 33)` |
| poll, poll_answer | `add_update_poll`, `add_update_poll_answer` | 86400 | `poll_id` |
| custom_event, custom_query | `add_new_custom_event`, `add_new_custom_query` | 600, query timeout or 86400 | 0 |

Producers with a date skip updates with `left_time <= 0` (debug log); message-like updates never reach
`add_message_update` with `left_time <= 0` because `need_skip_update_message` drops messages with date or edit date
`<= now - 86400`. Upstream master (Bot API 10.5) already uses shift 16 for widget queries
(`do_add_new_widget_query`, timeout 150, `sender_user_id + (16 << 33)`).

#### 6.6 Message-like updates: per-key queues

`add_new_message(message, is_edited)` (~L18858): ignores messages with `sending_state_` (yet unsent outgoing messages
are tracked by `yet_unsent_messages_`, see section 4), converts with `create_message` and enqueues into
`new_message_queues_[chat_id]`, then `process_new_message_queue(chat_id, 0)`.

Hot handovers (fork, `--tdlib-restart-hot-handover`, `telegram-bot-api/Handover.cpp`):

* Buffer: from the cut (the answer to `setOption(xinvoke_without_updates)`) until the commit or the cancel the old
  instance keeps the updates with QTS (`is_dropped_by_retirement`, the ones of the gate below) in `pending_updates_`,
  then replays them: after the commit the gate drops them, after a cancel they are delivered. All other updates belong to
  the old instance in both cases, so it handles them at once: TDLib sends the updates about a chat or a user
  (`updateNewChat`, `updateUser`, ...) before the answer, which needs them, and the answers aren't kept. Until v10.3.8
  every update except `updateAuthorizationState` was kept, so an answer about a chat, which the instance didn't know,
  failed a `CHECK` between the cut and the commit (VERIFICATION.md, "Answers of TDLib in the cut").
* Gate: after the commit `on_update` of the retired instance drops, before counting, all updates with QTS
  (`get_retired_update_action`, unit-tested by `handover-test` against the cases of `on_update`), because the new
  instance receives them from the cut; it counts them by type for the log line of its close
  (`get_retired_drop_description`); a `static_assert` on `UpdateType::Size` reminds to classify a new update. Messages
  of all chats are handled: Telegram delivers each update through one randomly chosen active main session, so the old
  instance receives some messages, which the new one never receives (design of hot handovers, section 6.7).
* Dedup: messages of all chats in `process_new_message_queue` (right before `add_message_update`) and polls in
  `add_update_poll` can be received by both instances; `HandoverDedup` (one per bot, shared by its instances)
  skips an update delivered by the other instance. An instance remembers only an update, which it adds to the update
  queue at that moment (`need_deduplicate_update` checks its own `allowed_update_types_`), so an update, which the old
  instance filters out with stale `allowed_updates` or never finishes, is delivered by the new one. Keys contain only
  fields, which don't depend on the instance: `m<chat_id>:<message_id>:<edit_date>:<content type>` and
  `p<poll_id>:<is_closed>:<total_voter_count>:<voter counts>`; chosen inline results, stopped drafts and custom
  events go through the same cross-instance keys (`is_duplicate_query`).
* Queued at most once: after the dedup and before `add_message_update` a `message` of a private chat or a basic group
  (`get_common_box_message_id`, the predicate of the detector) is skipped as `already_queued`, if the bit of its first
  receipt in `MessageGapDetector` says that an instance queued it; the bit is read before the dedup, which doesn't
  remember such a copy (`can_remember` false), so that it doesn't make the other instance skip a later update with
  the same key, for example the edit; the bit is set only after a successful push. A missing range, which can consist
  of the bot's own sends, which TDLib didn't confirm (`MessageGapDetector::on_outgoing_message`), gets the cause
  `outgoing_unconfirmed` instead of `unseen`.
* Queries: callback (also inline and business), inline, shipping, pre-checkout and custom queries pass
  `add_query_update`, which skips a query queued in the last 120 seconds (at most 4096, `HandoverDedup`), shared by
  the instances and independent of the overlap, and remembers a query after a successful push; `add_update_poll`
  skips the state of the last queued update of a poll (`is_poll_state_queued`), and doesn't let the dedup remember it;
  `ClientManager::run_periodic_tasks` forgets older entries every second; the keys of chosen inline results, stopped
  drafts and custom events are built only when the dedup is active and expire 60 seconds after the old instance
  closed; skips are counted by
  `BotMetrics::on_repeated_query` and logged as `Skip repeated ...` (only with `--tdlib-restart-hot-handover`, which
  creates `HandoverDedup`).

`process_new_message_queue(chat_id, state)` (~L19781) - per-chat FIFO, one outstanding request per chat
(`has_active_request_`); a call with state 0 while a request is active returns, so later messages wait behind:

```
state 0: replied message (get_same_chat_reply_to_message_id) not cached?
           -> getRepliedMessage -> TdOnGetReplyMessageCallback -> on_get_reply_message (add_message) -> state 1
state 1: sticker sets of the message and the replied message without cached names?
           -> get_sticker_set_names (getStickerSetName per set, MultiPromiseActorSafe) -> state 2
state 2: add_message (cache, merge with the cached copy) -> pop -> need_skip_update_message ? skip
           : update type = (channel ? ChannelPost : Message) [Edited if is_edited] -> add_message_update
queue empty -> erase map entry; logging_out_/closing_ -> erase without sending
```

* The sticker step is entered whenever the message (or the replied message) contains stickers, even if all names
  are cached: `get_sticker_set_names` then fulfils the promise synchronously ("fast pass"), but the continuation is a
  `send_closure` to the running `Client`, which td queues into the mailbox (`Scheduler::get_actor_sched_id_to_send_immediately`
  requires `!is_running()`), so the queue resumes after the current event with `has_active_request_` still set. Missing
  names are fetched with one `getStickerSetName` per set through a `MultiPromiseActorSafe` with `set_ignore_errors(true)`
  (`STICKERSET_INVALID` caches an empty name; other errors are just ignored).
* `get_same_chat_reply_to_message_id` also returns message ids referenced by content (pinned message, game score,
  payment, giveaway completed, checklist tasks, suggested post events, poll options, ...) and the implicit reply to a
  thread/forum topic start; `get_message(..., force_cache = false)` ignores cached polls, so replied polls are
  refetched (inferred purpose: fresh poll state).
* `need_skip_update_message` (~L19263) drops: outgoing messages except a fixed list of service contents (chat
  title/photo changes, pins, video chats, forum topics, giveaways, refunds, suggested posts, poll options; this check
  and the "edit without change" check below apply only when `chat_id != 0`, i.e. not to business and guest messages,
  which are passed with `chat_id = 0`); messages
  with date or edit date more than 86400 s ago; supergroup messages after the bot left (except its own removal) or
  older than the join date or `authorization_date_`; channel creation messages; self-destructing and imported
  messages; contents that have no Bot API representation (game score, payment, calls, expired media, gifts of premium
  or stars, ...); edits that did not change content (`is_content_changed == false`).
* Edits: `updateMessageContent` replaces cached content and sets `is_content_changed`; `updateMessageEdited` sets
  `edit_date`, merges `reply_markup` (sets the flag only if the inline keyboard really changed) and sends `getMessage`;
  `TdOnGetEditedMessageCallback` -> `add_new_message(msg, true)`. `add_message` keeps the cached (already updated)
  content unless the new content is a poll, swaps in suggested post info and reply markup, takes every other field from
  the new `td_api::message`, and sets `is_content_changed = force || old->is_content_changed || sender_tag changed`;
  `add_message_update` resets `is_content_changed = false` (a `mutable` field) right before serializing. Because
  `add_message` runs before `need_skip_update_message`, the "edit without change" check reads the merged flag.
* `add_message_update` (~L18871) also aggregates "very old update" errors (delay > 600 s relative to
  `max(message date, webhook set time)`) into one `LOG(ERROR)` per run of type/chat.
* Business messages: `new_business_message_queues_[connection_id]`, only the sticker step; the replied message is
  embedded (`business_reply_to_message`); `MessageInfo` is not put into `messages_` and is destroyed after emission.
* Guest queries: `new_guest_query_queues_[chat_id]`, sticker step only; `reference_messages` embedded,
  `guest_query_id` set.
* Callback queries: `new_callback_query_queues_[sender_user_id]`, states 0 (load the message by
  `getCallbackQueryMessage` if not cached) -> 1 (replied message) -> 2 (sticker sets) -> 3 emit. Emitted only if the
  message is known or its id is a valid server message id; otherwise not sent. If the message is unavailable,
  `JsonInaccessibleMessage` is used. Business callback queries: `new_business_callback_query_queues_[user_id]`,
  sticker step only, `chat_id`/`message_id` 0. Inline callback queries are emitted immediately.

#### 6.7 `TQueue` semantics (td/tddb/td/db/TQueue.cpp `TQueueImpl`)

* One `TQueue` for the whole server (`SharedData::tqueue_`), queues keyed by `tqueue_id = bot user id +
  (is_test_dc << 54)` (`ClientManager::get_tqueue_id`). Per queue: `std::map<EventId, RawEvent>`, `tail_id`,
  `total_event_length`, `gc_at`.
* `EventId` is an `int32` in `[0, 2e9)`. The first id of a new queue is random in `[2000001, 1e9]`; ids then increase
  by 1. If the tail reaches `MAX_ID`, `push` pops **all** events and restarts with a new random id.
* `push(queue_id, data, expires_at, extra, hint)` fails on empty data, `data.size() > 512 KiB`, `queue_id == 0`,
  `>= 100000` events, total length `> 128 MiB`, `expires_at <= 0`; writes a binlog event through the callback.
* `get(queue_id, from, forget_previous, now, span)`: unknown queue -> 0 events; errors if `from > tail + 10` ("in
  the future") or `from < head - 100000` ("in the past"); with `forget_previous` pops all events `< from`; walks from
  `from`, popping expired/empty events, filling up to `span.size()` `Event{id, expires_at, data Slice, extra}`; returns
  the number of remaining events (including the returned ones). `data` slices point into the queue and are valid only
  until the next mutation.
* `forget(queue_id, id)` pops one event. `clear(queue_id, keep_count)` removes all but the newest `keep_count` events
  and returns them for deferred destruction (binlog erasure via `pop_batch`); with `keep_count == 0` the newest event
  is kept as a tombstone (data cleared and rewritten) so the tail id survives. `get_head` = first event id or tail;
  `get_size` excludes a trailing tombstone. Expiry is `expires_at < unix_now` (an event expiring "now" is still
  returned).
* Tombstone: popping the newest event clears its data and **rewrites** it in the binlog instead of erasing it, so
  `tail_id` (and therefore update ids) survives server restarts (probe: ids continued from the old tail after a server
  restart).
* `run_gc(now)` pops expired events of queues whose `gc_at` passed, at most 50 ms per call; called from
  `ClientManager::timeout_expired` 600 s after start, then every 60 s (1 s while unfinished); deleted counts feed
  `tgbotapi_tqueue_expired_updates_total`.

#### 6.8 `getUpdates` long polling

`process_get_updates_query` (~L17331):

1. Webhook set or being set (`webhook_url_`, `webhook_set_query_`, `active_webhook_set_query_`) -> 409 "Conflict:
   can't use getUpdates method while webhook is active; use deleteWebhook to delete the webhook first".
2. `offset` (default 0), `limit` clamped to `[1, 100]` (default 100), `timeout` clamped to `[0, 50]`
   (`get_integer_arg` clamps, it does not fail).
3. `update_allowed_update_types(query)`.
4. Busy-loop protection: the same `offset` as the previous call started < 3 s ago and `timeout < 3` -> `timeout = 3`;
   the same `offset` < 0.5 s ago -> `limit = 1` (both confirmed by probes).
5. `do_get_updates(offset, limit, timeout, query)` (~L18009):
   * `offset < 0`: `TQueue::clear(tqueue_id_, -offset)` (keep the newest `-offset`), deleted events destroyed on
     scheduler 2; `offset <= 0` -> `offset = head`.
   * `TQueue::get(from = offset, forget_previous = true)` into the shared `event_buffer_` truncated to `limit`; this is
     the confirmation: all updates with id `< offset` are deleted. An invalid offset (out of range) falls back to
     `from = head` (nothing extra is deleted).
   * Pending-count warnings (`last_pending_update_count_` doubling from 200).
   * No updates and `timeout > 0`: `abort_long_poll(false)` (the previous parked request gets 409 "terminated by
     other getUpdates request"), park the query in `long_poll_query_`, remember offset/limit, arm `long_poll_slot_` at
     `now + timeout`.
   * Otherwise: `previous_get_updates_finish_time_ = now`, `next_bot_updates_warning_time_ = now + 30`, clear the
     bot updates warning (`setBotUpdatesStatus(0, "")`) if `was_bot_updates_warning_` and `total_size ==
     updates.size()`, where `total_size` was already reduced by `updates.size()` (literal upstream condition: "remaining
     count equals returned count", true in practice when both are 0; the intent "all pending updates were returned" is
     inferred), `metrics_->on_updates_fetched(n)`, `answer_query(JsonUpdates(updates))`.
     `JsonUpdates` stops after ~4 MiB (`left_len = 1 << 22`, 50 bytes overhead per update); updates cut off this way
     are not deleted (only `offset` deletes) and come first in the next response.
6. Wakeup: `long_poll_wakeup(false)` after a push re-arms the slot at `min(now + 1 ms, hard)`, with the hard deadline
   cut to `first wakeup + 2 ms` (batching of bursts). The slot fires `Client::raw_event` -> `long_poll_wakeup(true)`
   -> `do_get_updates(offset, limit, 0, query)`. Timeout expiry takes the same path and returns `[]`.
7. Without a parked request `long_poll_wakeup(false)` sends `setBotUpdatesStatus(pending, "The getUpdates method is not
   called for too long")` when `pending >= 200` and `now > next_bot_updates_warning_time_`, which is set to `now + 30`
   by every warning, every answered `getUpdates`, every `setWebhook`/`deleteWebhook` call and `webhook_success`.

409 rate limit (`fail_query_conflict`): at most one immediate 409 per 3 s per bot; others are answered after 3 s via a
detached `td::SleepActor`. Other 409 sources: "terminated by setWebhook request" (`abort_long_poll(true)` when a URL
is set) and "terminated by other setWebhook" (a pending `setWebhook` replaced by a newer one).

#### 6.9 Webhooks (Client side)

* `setWebhook`/`deleteWebhook` both map to `process_set_webhook_query` (~L17357). Non-internal `setWebhook` with a URL
  is limited to 1 per second (429 `WebhookChangeFlood`). A pending `setWebhook` that waits for verification/close
  (`webhook_set_query_`) is failed with 409 "terminated by other setWebhook"; one that is copying its certificate
  (`active_webhook_set_query_`) makes the new call fail with 429 retry_after 1. Unchanged parameters (URL,
  max_connections, fix_ip and IP, secret, no `drop_pending_updates`, and no certificate on either side - a webhook
  with a certificate is always re-created) -> "Webhook is already set/deleted" (allowed_updates may still change and
  is then saved). Otherwise: abort long poll if a URL is given, `webhook_generation_++`, close the
  old `WebhookActor` (`send_closure_later(std::move(webhook_id_), &WebhookActor::close)`) and wait for
  `webhook_closed` (`WebhookQueryType::Cancel` -> `do_set_webhook(query, true)`), or call `do_set_webhook` directly.
* `do_set_webhook`: `drop_pending_updates` -> `clear_tqueue()` (requires no `WebhookActor`); URL parsed with HTTPS
  default; `secret_token` <= 256 base64url chars; certificate <= 3 MiB copied to `<bot dir>/cert.pem` on scheduler 10;
  `finish_set_webhook` creates `WebhookActor(actor_shared(this, webhook_generation_), tqueue_id_, url, cert,
  max_connections, from_db = query->is_internal(), ip, fix_ip, secret, parameters_, metrics_)` and waits:
  `webhook_verified` -> "Webhook was set" + `save_webhook`; `webhook_closed` in `Verify` mode -> 400 "Bad Request: bad
  webhook: ...".
* `max_connections`: default `--max-webhook-connections` (40, or 100 in `--local`), range `[1, 100]` (100000 in
  `--local`).
* `WebhookActor` pull model (WebhookActor.cpp): `update()` marks the queue non-empty and runs `loop`
  (`load_updates`, `resolve_ip_address`, `create_new_connections`, `send_updates` unless paused);
  `load_updates` reads from `tqueue_offset_` (initially the head; reset to the head if `get` fails) with
  `forget_previous = false` and copies each event into `Update::json_`, grouped by `extra` into FIFO queues
  (`queue_updates_`; `extra == 0` -> unique queue id from `1 << 60`). `max_loaded_updates_ = 2 * max_connections`
  caps the number of **distinct queues** (`queue_updates_.size()`), not of loaded updates: each call reads at most
  `min(1000, max_loaded_updates_ - queue_updates_.size())` events, and `update_map_` is not bounded otherwise, so with
  few keys every `loop` loads more of the backlog into WebhookActor memory (inferred from the code). A queue has at
  most one update in flight; on 2xx `on_update_ok` -> `drop_event` -> `TQueue::forget` and the next update of that
  queue becomes ready; on error `on_update_error`: immediate first retry (or `Retry-After`, clamped to 3600 s), then
  delay 2, 4, 8, ... s capped at a random 60-120 s (`WEBHOOK_MAX_RESEND_TIMEOUT`); dropped when the next attempt
  would be after `expires_at` (`tgbotapi_bot_webhook_dropped_updates_total`). Probe with `extra = 0`: updates 2 and 3
  were delivered before the retry of update 1, i.e. there is no global order for webhooks.
* Connections: `need = min(queue_updates_.size(), max_connections)`, 1 until the webhook is verified, at most 1 while
  there was no success in the last 10 s; each `Callback::webhook_error` is sent only after verification
  (`was_checked_`). `load_updates` calls `Callback::webhook_success` when everything pending was loaded and the last
  delivery succeeded.
* A 2xx response may carry a Bot API call (`method` argument, except `get*`, `setWebhook`, `deleteWebhook`, `close`,
  `logout`); it is executed through `Callback::send` -> `Client::send` -> `do_send(query, true)` (Client flood checks
  apply, `ClientManager::send` and its restart holding are bypassed) with an empty promise, i.e. without an answer.
* `webhook_error(status)` stores `last_webhook_error_date_`/`last_webhook_error_` (shown by `getWebhookInfo`) and may
  send `setBotUpdatesStatus(pending, "Webhook error. ...")`; `webhook_success` clears the warning.
  `webhook_closed`/`on_webhook_closed` reset all webhook fields and erase the `webhooks_db` entry.
* Persisted value (`save_webhook`), parsed back by `ClientManager::get_webhook_restore_query`:
  `[cert/][#maxc<N>/][#ip<addr>/][#fix_ip/][#secret<token>/][#allow<mask>/]<url>` (`save_webhook` always writes
  `#maxc`; the parser treats every tag as optional, tag values end at the next `/`, the rest is the URL), key =
  `bot_token_with_dc_` = token (+ `:T` for test DC). `webhook_verified` re-saves when the resolved IP changes.
  Probe: `#maxc3/#ip127.0.0.1/#secretabc_DEF-1/#allow16385/http://127.0.0.1:26426/hook` (16385 = message + chat_member).

### Actors, threads and lifetimes (which scheduler/thread, actor ownership ActorOwn/ActorShared/ActorId, who creates/destroys what, message passing via send_closure/promises)

* Scheduler 4 (`SharedData::get_client_scheduler_id`) runs `ClientManager`, every `Client` and every `WebhookActor`
  (created with `td::create_actor` from `Client::finish_set_webhook`, i.e. on the creator's scheduler). `TQueue`,
  `event_buffer_` and `webhooks_db_` are used only from this thread ("not thread-safe, must be used from a single
  thread" in ClientParameters.h); binlog I/O is delegated through `ConcurrentBinlog` to scheduler 9.
* `WebhookActor` HTTP connections (`td::HttpOutboundConnection`) are created on scheduler 4 with
  `slow_scheduler_id = 7` and migrate there when they become slow (`HttpConnectionBase`); certificate copy/unlink and
  SSL context creation run on scheduler 10; deleted `TQueue` events, deleted messages and `WebhookActor` maps are destroyed
  on scheduler 2 (`destroy_on_scheduler(get_file_gc_scheduler_id(), ...)`).
* Ownership: `Client::webhook_id_` is `td::ActorOwn<WebhookActor>`; `WebhookActor::callback_` is
  `td::ActorShared<Callback>` with link token `webhook_generation_` (`webhook_verified` ignores stale actors via
  `get_link_token()`); dropping the `ActorShared` calls `Client::hangup_shared` -> `webhook_closed(Error("Unknown"))`.
  `on_closed` resets `webhook_id_` (actor `hangup` releases `callback_` and stops, so no callback); `on_webhook_closed`
  only `release()`s `webhook_id_`, because the actor stops itself after moving `callback_` into the `webhook_closed`
  closure (`close` calls `stop()`, `on_error` sets `stop_flag_` and `loop` stops). `webhook_closed` comes from
  `WebhookActor::close` (also used for the 23 h HTTP 410 case), `WebhookActor::on_error` (only before verification)
  or `Client::hangup_shared`; `webhook_success`/`webhook_error`/`webhook_closed` do not check the link token.
* The parked long poll is a `PromisedQueryPtr long_poll_query_`; `td::Slot long_poll_slot_` delivers a raw event to
  `Client::raw_event`. Delayed 409s use released `td::SleepActor`s holding the query.
* Pre-processing continuations: `TdQueryCallback` objects in `handlers_` (`TdOnGetReplyMessageCallback`,
  `TdOnGetEditedMessageCallback`, `TdOnGetCallbackQueryMessageCallback`, `TdOnGetStickerSetNameCallback`) and
  promise lambdas capturing `actor_id(this)` that `send_closure` back to `process_*_queue(key, next_state)`.

### State and persistence (in-memory state, on-disk files, formats)

| State | Where | Persistence |
|---|---|---|
| Pending updates (serialized JSON fragments) | `SharedData::tqueue_` | `<dir>/tqueue.binlog`: `TQueueLogEvent` type 2314 (`queue_id int64, event_id int32, expires_at int32, data string`) or 2315 with trailing `extra int64`; replayed in `ClientManager::start_up` |
| Allowed update mask | `Client::allowed_update_types_` | TDLib option `xallowed_update_types` in the bot's `td.binlog`; `#allow<mask>` in `webhooks_db.binlog` |
| Webhook parameters | `webhook_url_`, `webhook_max_connections_`, `webhook_ip_address_`, `webhook_fix_ip_address_`, `webhook_secret_token_`, `has_webhook_certificate_` | `<dir>/webhooks_db.binlog` (format above); `<bot dir>/cert.pem` |
| Last webhook error | `last_webhook_error_date_`, `last_webhook_error_` | memory only (reset by webhook re-creation) |
| Long poll | `long_poll_query_`, `long_poll_offset_`, `long_poll_limit_`, `long_poll_hard_timeout_`, `long_poll_was_wakeup_`, `previous_get_updates_*`, `next_get_updates_conflict_time_` | memory |
| Pre-processing queues | `new_message_queues_`, `new_business_message_queues_`, `new_guest_query_queues_`, `new_callback_query_queues_`, `new_business_callback_query_queues_` (Client.h ~L1753-L1807) | memory; lost on server crash (TDLib re-delivers only what it has not acknowledged, unverified) |
| Webhook in-flight state | `WebhookActor::update_map_`, `queue_updates_`, `queues_`, `tqueue_offset_` | memory; unacknowledged events stay in `TQueue` and are resent |
| Message cache for serialization | `Client::messages_` (`MessageInfo`, Client.h ~L1336) | memory (section 4) |

Queued JSON is a snapshot taken at enqueue time; later cache changes (renames, edits) do not affect it.

### Errors, limits and flood control

| Limit / behaviour | Value | Code |
|---|---|---|
| Update size | 512 KiB per event, else `Data is too big` (update lost, `failed` metric) | `TQueueImpl::MAX_EVENT_LENGTH` |
| Queue size | 100000 events, 128 MiB per bot | `MAX_QUEUE_EVENTS`, `MAX_TOTAL_EVENT_LENGTH` |
| getUpdates response | `limit <= 100`, ~4 MiB | `process_get_updates_query`, `JsonUpdates` |
| Long poll timeout | <= 50 s; forced to 3 s / limit 1 on fast repeats | `LONG_POLL_MAX_TIMEOUT` |
| 409 conflicts | immediate at most once per 3 s, others after 3 s | `fail_query_conflict` |
| setWebhook rate | 1 per second with a URL, 429 retry_after 1 | `process_set_webhook_query` |
| Webhook retries | first immediately, then 2x up to 60-120 s, Retry-After <= 3600 s; drop at expiry; close after 23 h of HTTP 410 | `WebhookActor::on_update_error`, `handle`, `WEBHOOK_DROP_TIMEOUT` |
| Webhook new connections | at most `min(loaded queues, max_connections)`; 1 until verified; while no success in the last 10 s at most 1 connection, created at most 1 per 2 s, else 10 per 0.5 s | `WebhookActor::create_new_connections`, `start_up` |
| Webhook loaded updates | `2 * max_connections` distinct ordering queues, <= 1000 events per `load_updates` call (number of loaded events not capped) | `WebhookActor::load_updates` |
| Webhook ports (non-local) | 443, 80, 88, 8443; HTTPS only | `WebhookActor::start_up` |
| Pending-update warnings to Telegram | `setBotUpdatesStatus` when >= 200 pending, every 30 s | `long_poll_wakeup`, `webhook_error` |
| Number of update types | `UpdateType::Size <= 64` asserted for metrics; `DEFAULT_ALLOWED_UPDATE_TYPES` shifts by `Size`, so `Size` must stay `< 64` (with `Size == 64` the `constexpr` initializer does not compile: GCC "right operand of shift expression ... is greater than or equal to the precision 64", checked with a standalone test) | `get_update_type_count`, Client.h ~L1655 |

### Interfaces with other components (inbound/outbound calls)

Inbound:

* TDLib -> `Client::on_result(0, update)` -> `on_update` (section 4).
* HTTP (via `ClientManager::send` -> `Client::send` -> `on_cmd`): `getUpdates`, `setWebhook`, `deleteWebhook`,
  `getWebhookInfo`; they are `is_local_method`, so `Client::do_send` never fails them by the active-request flood
  check.
* `ClientManager`: internal webhook restore `setWebhook` query (`is_internal()`, numeric `allowed_updates`,
  `certificate=previous`, `fix_ip_address`); during a restart `ClientManager::send` holds `getUpdates` requests
  from the `ClientInfo` state `Pausing` on and all other requests from `Draining` on (entered in
  `ClientManager::on_restart_paused` when the `Client` reports `Paused`) in `restart_queries_` (429
  `RestartQueueFull` when full; section 2; wording corrected at synthesis).
* `WebhookActor` -> `Client`: `webhook_verified`, `webhook_success`, `webhook_error`, `webhook_closed`, `send` (calls
  from webhook responses).

Outbound:

* `TQueue`: `push` (producers), `get`/`clear`/`get_head`/`get_tail`/`get_size` (consumers, `get_bot_info`,
  `JsonWebhookInfo`), `forget` (`WebhookActor`), `clear(.., 0)` (`clear_tqueue` on logout with `clear_tqueue_` and on
  `drop_pending_updates`).
* `WebhookActor::update/close/pause/resume`.
* TDLib: `setOption("xallowed_update_types")`, `setBotUpdatesStatus`, `getRepliedMessage`, `getCallbackQueryMessage`,
  `getMessage`, `getStickerSetName`.
* `BotMetrics` (`on_update`, `on_updates_fetched`, `on_webhook_result`, `on_webhook_update_dropped`), `BotStatActor`
  (`ServerBotStat::Update`), `webhooks_db_`.
* `Client::get_bot_info` exposes head/tail update ids and pending count to the statistics page and
  `tgbotapi_bot_pending_updates`.

### Changes of this fork in this area (vs upstream e3e9dd8)

* Metrics: `add_update_impl` counts `Filtered`/`Queued`/`Failed` per update type; `do_get_updates` counts fetched
  updates; `WebhookActor` counts `Ok`/`HttpError`/`ConnectionClosed` with response time and dropped updates
  (`metrics_` is passed to the `WebhookActor` constructor in `finish_set_webhook`). Public static
  `get_update_type_count`/`get_update_type_stat_name` with `static_assert(Size <= BotMetrics::MAX_UPDATE_TYPES)`.
* `HeapSampler::PartGuard(MemoryPart::Updates)` around `TQueue::push`.
* `get_cache_stats().pending_update_chat_count` = sum of the sizes of the five `new_*_queues_` maps
  (`tgbotapi_bot_pending_update_chats`).
* Graceful restarts: `WebhookActor::pause`/`resume`/`check_paused`/`get_sending_update_count`, and `loop` does not send
  while paused; `Client::restart` pauses the webhook, `check_restart` answers a parked long poll immediately
  (`long_poll_wakeup(true)`) in `Pausing`; `can_finish_restart_pause` requires no `long_poll_query_`, no webhook set
  query, a paused webhook and no active requests; `can_close_for_restart` additionally requires empty `cmd_queue_`,
  `handlers_`, `pending_updates_`, `pending_send_message_queries_`, `yet_unsent_messages_`/`yet_unsent_stories_`,
  `file_download_listeners_`, `pending_bot_resolve_queries_` and all five `new_*_queues_`; a changed
  `webhook_generation_` cancels the restart. See
  [RESTARTS.md](../../RESTARTS.md).
* `QueryFailReason` tags on 429s in this area (`WebhookChangeFlood`, `ServerFlood`, `Closing`).
* No change to `UpdateType`, `get_update_type_name`, serializers, `TQueue` or `do_get_updates` semantics.

### How to extend (concrete recipes: exactly which places to touch, in order, for typical modifications in this area)

**R1. A new update type** (TDLib update `td_api::updateFoo` -> Bot API update `foo`):

1. Check the TDLib scheme (`td/td/generate/scheme/td_api.tl`) that `updateFoo` exists and is sent to bot accounts; a
   new TDLib object requires a TDLib bump (see td-patches/README.md).
2. Client.h ~L1589: append `Foo` to `enum class UpdateType` immediately before `Size`. Never reorder or remove values
   (bit positions are persisted; see pitfalls). Keep `Size < 64`.
3. Client.cpp `get_update_type_name` (~L18666): `case UpdateType::Foo: return td::Slice("foo");` (lowercase, unique).
4. If the type must be opt-in, subtract its bit in `DEFAULT_ALLOWED_UPDATE_TYPES` (Client.h ~L1655). If it is
   internal (not a Bot API type, like `custom_event`/`custom_query`), also exclude it in `JsonUpdateTypes`. Remember
   that bots with an explicit stored mask will not receive the new type until they resend `allowed_updates` (6.4).
5. Client.h: declare `class JsonFoo;` in the Json forward-declaration block (~L147-L333) and
   `void add_update_foo(object_ptr<td_api::updateFoo> &&update);` near the other producers (~L1537-L1586).
6. Client.cpp Json region: define `class Client::JsonFoo final : public td::Jsonable` with
   `JsonFoo(const td_api::updateFoo *update, const Client *client)` and `store` (pattern: `JsonManagedBotUpdated`
   ~L4008, `JsonMessageGenerationStopped` ~L4049). Define it after every serializer it uses inline.
7. Client.cpp `on_update` (~L10216-L10296): `case td_api::updateFoo::ID: add_update_foo(move_object_as<td_api::updateFoo>(result)); break;`.
8. Client.cpp producers (~L18911-L19248): `void Client::add_update_foo(...) { CHECK(update != nullptr);
   add_update(UpdateType::Foo, JsonFoo(update.get(), this), <timeout > 0>, <key> + (static_cast<int64>(<N>) << 33)); }`.
   Choose `N` not used in the table of 6.5; 16 is taken by upstream 10.5, so a fork-only type should take a clearly
   separate value (for example 40+) to avoid sharing ordering queues after a merge; use 0 if no ordering is needed.
   For dated updates compute `left_time = date + 86400 - get_unix_time()` and skip if `<= 0` (TQueue would accept a
   non-positive timeout, 6.3). The serializer is evaluated synchronously inside `add_update`, so it may point into
   `update` (the `object_ptr` dies when the producer returns).
9. If serialization needs data that may be missing (a message not in `messages_`, sticker set names, a chat for
   `JsonChat`), do not serialize directly: add a per-key queue (R5).
10. Nothing else is needed for `allowed_updates`, `getWebhookInfo`, metrics (`tgbotapi_bot_updates_total{type="foo"}`)
    or webhook delivery. Update the fork docs if the behaviour is user-visible.

**R2. A new field in an existing object**:

* Field of a TDLib object the serializer already points to (e.g. a new `updateChatMember` field): add
  `object("new_field", ...)` in that `JsonXxx::store` following 6.2 (omit defaults; `td::JsonTrue`/`td::JsonBool` for
  booleans; `td::to_string` for 64-bit ids; `check_utf8` + `JsonRawString` for untrusted bytes; nested objects via a new
  `JsonYyy` or `td::json_object`).
* Message-level field (from `td_api::message`): add a member to `MessageInfo` (Client.h ~L1336); copy it in
  `create_message` (~L19995); if it can change later, update it in the corresponding `on_update` case (or merge it in
  `add_message`, ~L19974) and set `is_content_changed` when an `edited_message` must be produced (`add_message`
  already takes non-content fields from the newest `td_api::message`, but a change of such a field alone produces an
  `edited_message` only if it is compared there, as `sender_tag` is); emit it in
  `JsonMessage::store` (~L4807; fields after the content switch go near ~L5444-L5493). The field then appears in
  updates, `reply_to_message`, `pinned_message`, callback query messages and method results that return `Message`.
* Message content field: edit the matching `case` of the content switch in `JsonMessage::store`, and of
  `JsonExternalReplyInfo` (~L4383) if the content can be an external reply.
* User/chat field: add to `UserInfo`/`ChatInfo`/`SupergroupInfo`/`GroupInfo`, fill it in `add_user`/`add_supergroup`/
  `add_group` or the `updateUserFullInfo`/`updateSupergroupFullInfo`/`updateBasicGroupFullInfo`/`updateNewChat`/
  `updateChat*` cases of `on_update` (section 4), emit in `JsonUser` (`full_bot_info_` only for `getMe`) or
  `JsonChat` (`is_full_` only for `getChat`, i.e. `ChatFullInfo`).

**R3. A new Bot API object type**: forward-declare `class JsonYyy;` in Client.h; define it in Client.cpp before its
first inline use (or declare `store` and define it out of line later, like `JsonMessage::store`); reuse
`json_store_*` helpers; if several objects share a field group, add a `static void json_store_yyy(td::JsonObjectScope
&object, ...)` declared in Client.h ~L1430-L1455 and defined ~L18360-L18664.

**R4. A new `td_api::MessageContent` constructor** (comes with every TDLib bump), in this order:
`JsonMessage::store` switch (otherwise `UNREACHABLE` crashes the server on the first such message);
`need_skip_update_message` (skip list ~L19381-L19409, and the outgoing allow-list ~L19276-L19305 if outgoing service
messages must be sent); `get_same_chat_reply_to_message_id` if the content references another message (the function
`CHECK`s that such messages have no explicit reply); `get_message_content_sticker_set_ids` if it contains stickers;
`JsonExternalReplyInfo` if it can be quoted externally.

**R5. A new pre-processing queue** (asynchronous data needed before serialization): copy the
`NewGuestQueryQueue` pattern (Client.h ~L1781-L1791, `add_new_guest_query` + `process_new_guest_query_queue`): a
`FlatHashMap<key, Queue{std::queue<...>, has_active_request_}>`, a state machine that returns while a request is
active and resumes via `send_closure(actor_id, &Client::process_..., key, next_state)`, erasing the entry when empty
and on `logging_out_ || closing_`. Then add the map to `Client::can_close_for_restart` (~L8693; fork) so a graceful
restart waits for it, and to `get_cache_stats().pending_update_chat_count` (~L471; fork). Do not use a bare promise
lambda that outlives `handlers_` without such tracking (see open questions).

**R6. A new persisted webhook parameter**: `process_set_webhook_query` (read it and add it to the "not modified"
comparison), `do_set_webhook` (validate it), `finish_set_webhook` (store it and pass it to `WebhookActor`),
`save_webhook` (new `#tag<value>/` before the URL; order matters because the parser is sequential, and the value must
not contain `/`), `ClientManager::get_webhook_restore_query` (parse it in the same order; for a flag follow
`#fix_ip`, which `get_webhook_fix_ip_address` reads with `has_arg` for internal queries), `on_webhook_closed` (reset),
`JsonWebhookInfo` (expose), `WebhookActor` constructor/usage, and optionally `Client::get_bot_info` /
`ClientManager` statistics. Old binlogs without the tag still parse (every tag is optional); an older binary reading a
new tag would not skip it and would treat `#tag.../<url>` as the URL (inferred from the parser).

**R7. Changing expiry or ordering of an existing update**: only the `timeout`/`webhook_queue_id` arguments of the
producer (6.5). Existing queued events keep their old `expires_at`/`extra`.

### Pitfalls, invariants and upstream-merge hotspots

* `UpdateType` ordinals are persisted as bit positions (TDLib option `xallowed_update_types`, `#allow` in
  `webhooks_db.binlog`) and are metric ids. Inserting, removing or reordering values silently changes which updates
  existing bots receive. A fork-only type appended at 29 collides with upstream 10.5, which appends `WidgetQuery` (29)
  and `SharedWidgetQuery` (30): on merge keep upstream values first; bots that stored a non-default mask with the old
  fork bit then need a migration or a new `allowed_updates` call.
* A stored record must stay a `"name":value` fragment: `JsonUpdate` splices it raw; `restart-test-fake-updates` writes
  the same format.
* Serializers hold references; never store a `JsonXxx` beyond the full-expression or pass it to async code.
* `JsonString` `CHECK`s UTF-8; `JsonChat`/`JsonCommunity` `CHECK` cache presence; `as_client_message_id` `CHECK`s
  server message ids (use `as_client_message_id_unchecked` for ids that may be local); most type switches end with
  `UNREACHABLE()`; `get_unix_time()` `CHECK`s `was_authorized_` (updates before authorization are buffered in
  `pending_updates_`, except `updateAuthorizationState`, `updateUser` and options `my_id`/`unix_time`;
  `allow_update_before_authorization`).
* `JsonMessage` stores `const td::string &source_`; pass a string that outlives the full-expression (the callers pass
  temporaries such as `get_update_type_name(type).str()` or `"callback query"`, which is fine only because
  serialization is synchronous).
* `TQueue::Event::data` and the shared `event_buffer_` are valid only until the next `TQueue` call; consumers must
  serialize or copy synchronously (`WebhookActor` copies into `Update::json_`).
* A failed `push` is logged only at `DEBUG`; watch `tgbotapi_bot_updates_total{result="failed"}`.
* getUpdates returns updates in global id order; webhook delivery is ordered only within one `webhook_queue_id`.
  Shift 12 is shared by `purchased_paid_media` (user id) and `guest_message` (chat id); shifts are added to ids that
  can exceed 2^33, so different keys may collide - this only serializes deliveries (inferred).
* `new_*_queues_[key]` uses `operator[]`, which creates entries; every path must erase emptied entries, otherwise
  `can_close_for_restart` never becomes true and graceful restarts are cancelled by their deadline.
* `process_*_queue` continuations re-enter with `state != 0`; a call with state 0 while `has_active_request_` is set
  must return without touching the queue.
* `getUpdates` with an offset is the acknowledgement; a negative offset deletes old updates; `deleteWebhook` /
  `setWebhook` with `drop_pending_updates` and logout clear the queue.
* Update id overflow at 2e9 drops all pending events of the bot (rare).
* A webhook backlog concentrated in few ordering keys is progressively copied into `WebhookActor::update_map_`
  (6.9); memory of such copies is outside the `HeapSampler` `Updates` part, which only wraps `TQueue::push`
  (inferred).
* Merge hotspots: tail of `enum class UpdateType` and `get_update_type_name`; update cases of `on_update`; the producer
  block ~L18911-L19248; `add_update_impl` (fork metrics and `HeapSampler` guard); `do_get_updates` (fork
  `on_updates_fetched`); `finish_set_webhook` (fork `metrics_` argument); `WebhookActor::loop`, `on_update_ok`,
  `on_update_error` (fork); `can_close_for_restart` and `get_cache_stats` (fork lists of queues, must be extended for
  every new upstream queue); `need_skip_update_message` and `JsonMessage::store` (change with every Bot API release);
  Client.h Json forward declarations (upstream 10.5 has 205 `class Json...;` lines vs 188 here, +17 net).

### Open questions

* Upstream 10.5 `add_new_widget_query` resolves sticker set names with a promise lambda and enqueues the update in
  `do_add_new_widget_query` without a `new_*_queues_` entry; after merging, a graceful restart could pass
  `can_close_for_restart` between the last `handlers_` result and that closure (unverified; check
  `MultiPromiseActorSafe` delivery and the restart `Offline` re-check).
* Whether TDLib re-delivers updates that were received but still in `new_*_queues_` when the server crashes
  (unverified; graceful restarts avoid this by draining).
* Real TDLib-originated updates (new messages, callback queries, edits) could not be exercised offline; the probes
  covered only queue, long polling and webhook behaviour with `restart-test-fake-updates` events.
* No explicit `static_assert(Size < 64)` guards `DEFAULT_ALLOWED_UPDATE_TYPES`, but with GCC a `Size` of 64 already
  fails to compile (constexpr shift by 64, verified with a standalone test); behaviour with other compilers is
  unverified, so an explicit assert would still be cheap documentation.
* Whether the unbounded growth of `WebhookActor::update_map_` for single-key backlogs (6.9) is intended upstream
  behaviour or matters in practice (unverified; no probe, the in-memory map is not exposed).

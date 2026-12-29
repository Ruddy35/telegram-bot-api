# Metrics

The server exports metrics of each bot and of the whole server in the Prometheus text format, which can be collected
by Prometheus or VictoriaMetrics.

```
curl -H "Authorization: Bearer <token>" http://127.0.0.1:<stat port>/metrics             # all bots and the server
curl -H "Authorization: Bearer <token>" http://127.0.0.1:<stat port>/metrics?bot=<label>  # metrics of one bot only
```

`<token>` is the access token of the statistics port `--http-stat-token` (environment variable
`TELEGRAM_HTTP_STAT_TOKEN`); while it isn't set, all requests to the port are denied, so after an update from a version
without the token scrapes fail with 403 until the token is set on the server and with 401 until it is set in the scrape
configuration. The statistics port (`--http-stat-port`) must be accessible only from the internal network; see the
section "Security" in [README.md](README.md#security).

Example of a scrape configuration, where the file contains the token:

```yaml
scrape_configs:
  - job_name: telegram-bot-api
    scrape_interval: 15s
    authorization:
      credentials_file: /etc/prometheus/telegram-bot-api-token
    static_configs:
      - targets: ['bot-api-host:<stat port>']
```

## Semantics

* Events are counted by cumulative counters at the time of the event, so `increase()` and `rate()` return exact
  numbers of events for any interval regardless of the scrape interval, once the series exists. Some series with labels
  are exported only after their first event, for example a `reason` of `tgbotapi_bot_tdlib_failed_restarts_total`, a
  `result` of `tgbotapi_bot_handover_key_steps_total` or a `method` of `tgbotapi_bot_requests_total`. Such a series
  appears with the value of its first event, which Prometheus `increase()` and `rate()` don't count, because they have
  no earlier sample
  ([Prometheus: avoid missing metrics](https://prometheus.io/docs/practices/instrumentation/#avoid-missing-metrics)).
  Rare events are therefore counted better by the server totals, which are always exported, for example
  `tgbotapi_tdlib_failed_restarts_total`, which exports every `reason` from the start, while the current values of the
  series of bots show their breakdown by bot.
* Metrics of a bot are kept by `ClientManager`, so they aren't reset by graceful restarts of the TDLib instance of the
  bot ([RESTARTS.md](RESTARTS.md)). They are removed together with the bot after `logOut`, `close` or closing of an
  inactive bot; counters start from zero if the bot returns, which `increase()` handles as any counter reset. During
  a hot handover the old and the new TDLib instance of a bot count into the same metrics of the bot; the gauges
  `tgbotapi_bot_active_file_downloads`, `tgbotapi_bot_pending_update_chats` and `tgbotapi_bot_pending_sent_messages`
  are the sums over both instances, while `tgbotapi_bot_cached_objects` counts only the objects of the new one, as
  objects cached by both instances would be counted twice.
* Metrics are exported only for bots, which were authorized, to avoid series of invalid tokens. If several tokens of
  the same bot are in use, then only metrics of the newest one are exported.
* The label `bot` is the bot identifier, which is the part of the token before the colon, with the suffix `_test` for
  the test environment. Tokens are never exported.
* `method` is the method name in lower case; requests to unknown methods are counted as `unknown`.
* All counters are changed without locks by the thread of `ClientManager`, which also builds the page.

## Metrics of a bot

Every metric in this section has the label `bot`.

### Requests

| Metric | Labels | Meaning |
|---|---|---|
| `tgbotapi_bot_requests_total` | `method`, `code`, `reason` | Answered requests by HTTP status code and failure reason |
| `tgbotapi_bot_method_duration_seconds_total` | `method` | Total time between receiving of requests and sending of answers |
| `tgbotapi_bot_request_duration_seconds` | `le` | Histogram of the time between receiving of requests and sending of answers, except `getUpdates`, which is a long polling request |
| `tgbotapi_bot_request_bytes_total` | `method` | Total size of requests including headers, excluding uploaded files |
| `tgbotapi_bot_response_bytes_total` | `method` | Total size of answers |
| `tgbotapi_bot_abandoned_requests_total` | `method` | Requests, connection of which was closed by the client before an answer was sent; they are counted in `tgbotapi_bot_requests_total` too, when they are answered |
| `tgbotapi_bot_input_files_total` | `method`, `type` | Files passed to methods: `upload` for multipart uploads, `local_path` for local files in the `--local` mode, `file_id` for files, which were already sent, `url` for files downloaded by Telegram |
| `tgbotapi_bot_input_file_bytes_total` | `method`, `type` | Total size of the files; known only for the types `upload` and `local_path` |
| `tgbotapi_bot_active_requests` | | Requests being processed |
| `tgbotapi_bot_active_file_uploads` | | Files being uploaded in requests |
| `tgbotapi_bot_active_file_upload_bytes` | | Total size of files being uploaded in requests |

Values of `reason`:

| `reason` | Meaning |
|---|---|
| `none` | An ordinary answer, including ordinary errors |
| `telegram_flood` | 429 because of flood limits of Telegram servers |
| `server_flood` | 429 because of flood limits of the server: too many active requests or uploads |
| `set_webhook_flood` | 429 because `setWebhook` is called too often |
| `close_flood` | 429 because `close` is called too early after the start |
| `closing` | The TDLib instance of the bot is being closed or logged out |
| `restart_queue_full` | 429 because too many requests were delayed during a restart |
| `restart_timeout` | 429 because a restart lasted too long |
| `dropped` | The request was destroyed without an answer, for example, during server shutdown |

### Updates and webhook

| Metric | Labels | Meaning |
|---|---|---|
| `tgbotapi_bot_updates_total` | `type`, `result` | Updates by type (`message`, `callback_query`, ...) and result: `queued`, `filtered` by `allowed_updates` or `failed` to be added to the queue |
| `tgbotapi_bot_fetched_updates_total` | | Updates returned by `getUpdates` |
| `tgbotapi_bot_pending_updates` | | Updates waiting to be received by the bot |
| `tgbotapi_bot_webhook_deliveries_total` | `result` | Attempts to send an update to the webhook: `ok` for a 2xx answer, `http_error` for another answer, `connection_closed` if the connection failed or was closed before an answer; the update is sent again after a failed attempt |
| `tgbotapi_bot_webhook_response_seconds_total` | | Total time of waiting for answers of the webhook |
| `tgbotapi_bot_webhook_dropped_updates_total` | | Updates, which were dropped, because they expired after failed attempts |
| `tgbotapi_bot_checked_messages_total` | `source` | Messages of private chats and basic groups, which TDLib instances gave to the detector of missing messages, by the update, which gave them; a message given by both instances of a hot handover is counted twice; a source has a series from its first message; see [Missing messages](#missing-messages) |
| `tgbotapi_bot_repeated_messages_total` | `phase` | Messages of `tgbotapi_bot_checked_messages_total`, which the detector had received before, by the phase of the repeat; see [Missing messages](#missing-messages); a phase has a series from its first repeat |
| `tgbotapi_bot_missing_messages_total` | `phase`, `cause` | Messages of private chats and basic groups, which the server didn't receive from TDLib or dropped, counted 60 seconds after a later message; see [Missing messages](#missing-messages); a pair of labels has a series from its first missing message |
| `tgbotapi_bot_recovered_messages_total` | `phase`, `cause` | Messages counted as missing, which were received later, by the labels, under which they were counted |
| `tgbotapi_bot_repeated_message_outcomes_total` | `outcome` | Repeated messages of `tgbotapi_bot_repeated_messages_total` with `phase` `normal` or `restart` by what became of them, and with `outcome="already_queued"` also those of the `overlap`; see [Repeated and recovered messages](#repeated-and-recovered-messages); an outcome has a series from its first message |
| `tgbotapi_bot_repeated_queries_total` | `type` | Updates without a sequence (`callback_query`, `inline_query`, `shipping_query`, `pre_checkout_query`, `custom_query`, `poll`, `chosen_inline_result`, `custom_event`, `stopped_message_generation`), which a TDLib instance gave again after an instance of the bot had queued them, and which the server skipped; only with `--tdlib-restart-hot-handover`; see [Repeated queries](#repeated-queries); a type has a series from its first repeat |

### File downloads by `getFile`

| Metric | Labels | Meaning |
|---|---|---|
| `tgbotapi_bot_file_downloads_total` | `result` | Finished downloads: `completed`, `cached` if the file was already downloaded, `too_big` without `--local`, `error`, `closing` if the TDLib instance was closed. A download is counted once even if many requests wait for it |
| `tgbotapi_bot_downloaded_bytes_total` | | Total size of completed downloads |
| `tgbotapi_bot_active_file_downloads` | | Files being downloaded; during a hot handover by both TDLib instances |

### TDLib instance and caches

| Metric | Labels | Meaning |
|---|---|---|
| `tgbotapi_bot_info` | `username`, `webhook` | Always 1; `webhook` is 1 if a webhook is set |
| `tgbotapi_bot_instance_uptime_seconds` | | Time since the start of the current TDLib instance |
| `tgbotapi_bot_tdlib_updates_total` | | Updates received from TDLib |
| `tgbotapi_bot_tdlib_restarts_total` | | Graceful restarts of the TDLib instance, including hot handovers; a hot handover is counted when its new instance is authorized |
| `tgbotapi_bot_tdlib_failed_restarts_total` | `reason` | Failed restarts by reason, see below: cancelled restarts and new instances of hot handovers, which failed to start; a reason has a series from its first failure |
| `tgbotapi_bot_tdlib_restart_in_progress` | | 1 during a restart, including the preparation of a hot handover, during which nothing is delayed and which lasts until the queries of the main session `#0` are answered, otherwise 0 |
| `tgbotapi_bot_tdlib_restart_delayed_requests` | | Requests delayed by the current restart |
| `tgbotapi_bot_handover_key_steps_total` | `result` | Steps of hot handovers, in which the old instance prepares the temporary key of the new one ([RESTARTS.md](RESTARTS.md#phases), step 1): `prepared`, `timeout` after 10 seconds, `error` of TDLib, `disabled` by a test hook, `skipped` because `session_count` is 0, 1 or unknown, or because with session continuation the new instance continues the main session `#0` of the old one; a result has a series from its first step |
| `tgbotapi_bot_retired_instance_age_seconds` | | Time since the switch of a hot handover; exported only while the old instance is alive, which is up to 3600 seconds |
| `tgbotapi_bot_tdlib_objects` | `type` | Objects in memory of the TDLib instance, which are never deleted or deleted only after some time; updated once a minute, see below |
| `tgbotapi_bot_storage_bytes` | `type` | Size of `files` and `database` of the bot on the disk; `database` is the current slot of a hot handover; updated once a minute |
| `tgbotapi_bot_storage_files` | | Number of files of the bot on the disk; updated once a minute |
| `tgbotapi_bot_cached_objects` | `type` | Objects in the Bot API cache: `message`, `user`, `group`, `supergroup`, `chat`, `community`, `business_connection`, `sticker_set_name` |
| `tgbotapi_bot_pending_update_chats` | | Chats with partially handled updates; during a hot handover in both TDLib instances |
| `tgbotapi_bot_pending_sent_messages` | | Requests waiting for messages to be sent; during a hot handover in both TDLib instances |

Values of `reason` of `tgbotapi_bot_tdlib_failed_restarts_total`, classified where the restart is cancelled; the log line
`Failed to restart TDLib instance of bot <id>: <message> (reason <reason>)` names the same value
([RESTARTS.md](RESTARTS.md#manual-restarts-and-monitoring)):

| `reason` | The restart was cancelled, because |
|---|---|
| `drain_timeout` | active requests or received updates weren't finished in `--tdlib-restart-drain-timeout-seconds`, or, in the preparation of a hot handover with session continuation, the queries of the main session `#0` |
| `webhook_changed` | the webhook was changed during the restart |
| `closing` | of `close`, `logOut` or the server shutdown; the bot is removed together with its metrics when its instance is closed, milliseconds after `close` and after `logOut` is finished, so such a failure usually stays only in `tgbotapi_tdlib_failed_restarts_total{reason="closing"}` and the log |
| `not_restartable` | the instance was busy, for example with `setWebhook`, or couldn't be restarted, when a step of the restart started |
| `cut` | the cut of a hot handover failed or wasn't finished in 2 seconds |
| `network` | network of the instance wasn't disabled |
| `hot_options` | options of hot handovers weren't set at the start of the instance |
| `successor_failed` | the new instance of a hot handover failed to start twice, or once after the old instance was closed; the switch is counted here instead of in `tgbotapi_bot_tdlib_restarts_total`, and the bot is removed with its metrics when the old instance is closed, a few seconds later, or at once if the old instance was already closed, so such a failure is rarely scraped and stays in `tgbotapi_tdlib_failed_restarts_total{reason="successor_failed"}` and the log |
| `other` | an unexpected error |

Values of `type` of `tgbotapi_bot_tdlib_objects`:

| `type` | Objects |
|---|---|
| `file_id`, `file_node` | File identifiers and file nodes of `FileManager`; never deleted |
| `remote_file_location`, `local_file_location` | Known files on Telegram servers and on the disk |
| `file_source`, `file_reference_node`, `message_file_source` | Sources of file references; never deleted |
| `chat` | Chats; never deleted |
| `message` | Messages in memory; unloaded after `message_unload_delay` |
| `user`, `user_full_info` | Users and their full information; never deleted |
| `basic_group`, `basic_group_full_info`, `supergroup`, `min_supergroup`, `supergroup_full_info` | Groups and channels; never deleted |
| `animation`, `audio`, `document`, `sticker`, `sticker_set`, `video`, `video_note`, `voice_note` | Media; never deleted |
| `web_page`, `poll`, `story` | Link previews, polls and stories |

The numbers are sizes of containers of TDLib, so they are cheap to get. They need a small patch of TDLib from
[td-patches](td-patches/README.md).

### Resources

| Metric | Labels | Meaning |
|---|---|---|
| `tgbotapi_bot_cpu_seconds_total` | `part` | Estimated CPU time: `client` for the Bot API part, `tdlib` for the TDLib instance including its work in the database and file threads; see [CPU accounting](#cpu-accounting) |
| `tgbotapi_bot_memory_bytes` | `part` | Estimated memory: `client` for the Bot API part, `tdlib` for the TDLib instance, `updates` for pending updates; see [memory accounting](#memory-accounting) |
| `tgbotapi_bot_memory_error_bytes` | | Estimated standard deviation of the sum of `tgbotapi_bot_memory_bytes` |
| `tgbotapi_bot_memory_samples` | | Number of live sampled allocations of the bot |
| `tgbotapi_bot_memory_exact_bytes` | `part` | Exact memory of the bot; only in the audit mode |

## Metrics of the server

| Metric | Labels | Meaning |
|---|---|---|
| `tgbotapi_uptime_seconds` | | Time since the server start |
| `tgbotapi_process_resident_memory_bytes`, `tgbotapi_process_virtual_memory_bytes` | | Memory of the process |
| `tgbotapi_process_cpu_seconds_total` | `mode` | CPU time of the process: `user` or `system`; Linux only |
| `tgbotapi_process_disk_read_bytes_total`, `tgbotapi_process_disk_written_bytes_total` | | Disk I/O of the process; Linux only |
| `tgbotapi_buffer_memory_bytes` | | Memory of network buffers |
| `tgbotapi_active_requests` | | Requests being processed |
| `tgbotapi_active_network_queries` | | Queries to Telegram servers being processed |
| `tgbotapi_webhook_connections` | | Open webhook connections |
| `tgbotapi_tqueue_expired_updates_total` | | Updates deleted from the update queue, because they expired before they were received |
| `tgbotapi_tdlib_restarts_total` | | Finished graceful restarts of TDLib instances, including those of bots, which were removed |
| `tgbotapi_tdlib_failed_restarts_total` | `reason` | Failed graceful restarts of TDLib instances by the reasons of `tgbotapi_bot_tdlib_failed_restarts_total`, including those of bots, which were removed with their metrics, for example by `close`; every reason is exported, also with 0; `sum without (reason)` is the total |
| `tgbotapi_checked_messages_total` | `source` | Messages of private chats and basic groups, which TDLib instances gave to the detector of missing messages, by the labels of `tgbotapi_bot_checked_messages_total`, including those of bots, which were removed with their metrics; every `source` is exported, also with 0; `sum without (source)` is the total |
| `tgbotapi_repeated_messages_total` | `phase` | Repeated messages by the labels of `tgbotapi_bot_repeated_messages_total`, including those of bots, which were removed with their metrics; every `phase` is exported, also with 0 |
| `tgbotapi_missing_messages_total`, `tgbotapi_recovered_messages_total` | `phase`, `cause` | Missing and recovered messages of private chats and basic groups by the labels of `tgbotapi_bot_missing_messages_total`, including those of bots, which were removed with their metrics; every `phase` and `cause` is exported, also with 0 |
| `tgbotapi_repeated_message_outcomes_total` | `outcome` | Outcomes of repeated messages by the labels of `tgbotapi_bot_repeated_message_outcomes_total`, including those of bots, which were removed with their metrics; every `outcome` is exported, also with 0 |
| `tgbotapi_repeated_queries_total` | `type` | Skipped repeated updates without a sequence by the labels of `tgbotapi_bot_repeated_queries_total`, including those of bots, which were removed with their metrics; every `type` is exported, also with 0 |
| `tgbotapi_tdlib_retired_instances` | | Old instances of hot handovers, which aren't closed yet; while it is above 0, `--tdlib-restart-memory-limit-mib` doesn't restart bots ([RESTARTS.md](RESTARTS.md#hot-handover)) |
| `tgbotapi_rejected_requests_total` | `reason` | Requests, which weren't passed to a bot: `invalid_token`, `misdirected_token` (the token doesn't belong to the server), `closed_bot` (`close` of a bot, which isn't running), `ip_flood_limit` and `global_flood_limit` (too many new bots), `closing` (the server is closing) |
| `tgbotapi_bots` | `state` | Bot tokens in use: `authorized` or `unauthorized` |
| `tgbotapi_unauthorized_bot_requests_total` | `code` | Answered requests of bots, which were closed before authorization, by HTTP status code |
| `tgbotapi_heap_bytes` | | Exact size of all live memory allocations of the process |
| `tgbotapi_heap_estimated_bytes`, `tgbotapi_heap_estimate_error_bytes` | | Sum of the estimates of all memory and its standard deviation; must be close to `tgbotapi_heap_bytes` |
| `tgbotapi_memory_unattributed_bytes` | | Estimated memory outside of the bots listed on the page: HTTP connections, uploaded files, shared data |
| `tgbotapi_memory_samples`, `tgbotapi_memory_sampling_interval_bytes`, `tgbotapi_memory_sampler_overhead_bytes` | | Number of live sampled allocations, the sampling interval and memory of the accounting itself |
| `tgbotapi_memory_sampler_operation_seconds` | `le` | Histogram of duration of operations with sampled allocations including waiting for the lock; they are the only operations of the accounting, which take a lock |
| `tgbotapi_memory_sampler_max_operation_seconds`, `tgbotapi_memory_sampler_max_lock_wait_seconds` | | Maximum duration of such an operation and maximum waiting for the lock since the start |
| `tgbotapi_heap_audit_bytes`, `tgbotapi_memory_unattributed_exact_bytes` | | Exact size of all allocations and of the unattributed memory in the units of the estimates; only in the audit mode |
| `tgbotapi_cpu_sampling_period_seconds` | | CPU time of a thread between samples |
| `tgbotapi_cpu_unattributed_seconds_total` | | Estimated CPU time outside of bots: HTTP connections, the update queue, `ClientManager` and bots, which were closed before authorization |
| `tgbotapi_thread_cpu_seconds_total` | `scheduler` | Exact CPU time of each thread of the server |
| `tgbotapi_thread_disk_read_bytes_total`, `tgbotapi_thread_disk_written_bytes_total` | `scheduler` | Disk I/O of each thread |
| `tgbotapi_scheduler_lag_seconds` | `scheduler`, `le` | Histogram of delays of a timer, which each thread must handle 20 times per second; the delay is the time, during which the thread was busy or didn't get a CPU |
| `tgbotapi_scheduler_max_lag_seconds` | `scheduler` | Maximum delay of the timer during the last minute |

Memory metrics are exported only if memory accounting is enabled; CPU, thread and lag metrics only if CPU sampling is
enabled.

Threads (`scheduler`): `0` runs all TDLib instances, `1` their databases, `2` garbage collection and deletion of files,
`3` file uploads and downloads, `4` the HTTP server, `ClientManager` and the Bot API part of all bots, `6` and `7`
slow incoming HTTP connections and webhook connections, `9` the update queue and the webhook database, other threads
run the watchdog, DNS resolving, webhook certificates and statistics.

## Missing messages

The server checks, that it receives every message of private chats and basic groups of each bot from TDLib. The
check is always on and has no option. It needs no requests to Telegram and no changes of TDLib, and it works the same
way during normal work, restarts and hot handovers, so it shows whether a version of the server loses messages.

Messages of private chats and basic groups of a bot are in its common message box, where Telegram numbers them in one
sequence, which is the `message_id` of the Bot API: every message, received or sent by the bot in any of these chats,
takes the next number. For example, in a live run 35 messages of a user to a bot had identifiers, whose differences
were always 1 plus the number of messages, which the bot sent to the user between them
([events.jsonl](docs/hot-handover/evidence/live-2026-12-11-vps/server-handover-20261211-021205/events.jsonl), events
`upd` of kind `dm` and requests `prompt-msg`). So a skipped number is a message, which the server didn't receive.

Every update `updateNewMessage` and `updateMessageSendSucceeded` with a server message of a private chat or a basic
group, which a TDLib instance of the bot gives to the server, passes its `message_id` to the detector of the bot,
including the messages, which the old instance of a hot handover would drop. The bot's own messages are received
through `updateMessageSendSucceeded`, and as `updateNewMessage` by the other instance during a hot handover; messages,
which are still being sent, are skipped. Each of these updates is counted in `tgbotapi_bot_checked_messages_total` and
`tgbotapi_checked_messages_total` by its `source`:

| `source` | Update |
|---|---|
| `send_succeeded` | `updateMessageSendSucceeded`: the bot sent the message through this instance |
| `new_incoming` | `updateNewMessage` of an incoming message |
| `new_outgoing` | `updateNewMessage` of an outgoing message, which this instance didn't send: a message, which the bot sent through another instance, for example the other instance of a hot handover, or a service message, which the Telegram server created for an action of the bot, for example a pinned message or a changed title, photo or member of a basic group (TDLib applies the updates of the answer, for example `UpdateDialogPinnedMessageQuery::on_result` in `td/td/telegram/MessagesManager.cpp`); so it is above 0 without hot handovers too |
| `dropped` | `updateNewMessage`, which the old instance of a hot handover drops; 0 since the old instance handles messages of private chats and basic groups ([RESTARTS.md](RESTARTS.md#hot-handover)), so a value above 0 is a regression |

A number, which isn't received within 60 seconds after a higher number, is counted
in `tgbotapi_bot_missing_messages_total` and `tgbotapi_missing_messages_total` and logged. If it is received later,
within 3600 seconds, it is counted in `tgbotapi_bot_recovered_messages_total` and `tgbotapi_recovered_messages_total`
with the same labels, unless its range was forgotten earlier because of the limit of ranges (below); it stays in the
missing counters. The first message after the start of the bot on the server only sets the starting number, so losses
before it aren't detected.

An old update, which Telegram sends again, and which TDLib skips (`Skip too old pushed ...`,
[RESTARTS.md](RESTARTS.md#session-continuation)), doesn't reach the server, so it changes no metric: if the bot
received the message before, nothing is missing; if it never did, its number was counted as missing 60 seconds after a
later message, and it isn't recovered. The PTS and the number of the message in the line tell, which message it was.

A number from the starting number to the highest received one, which isn't in an open or a declared range, that is,
which the detector received before, is counted in `tgbotapi_bot_repeated_messages_total` and
`tgbotapi_repeated_messages_total` by the current `phase` (below). During the `overlap` of a hot handover most messages
are repeated, because both instances receive them, and the deduplication delivers each one once (`HandoverDedup` in
`telegram-bot-api/Handover.h`). With `phase="normal"` a repeat is a message, which TDLib gave twice to one instance.
The server queues a message of a private chat or a basic group as an update of the type `message` at most once,
whichever instance received it again and whatever path of TDLib repeated it, while the detector remembers its first
receipt, that is, for the last 1024 numbers (a bit of the first receipt, set only after the update was added to the
update queue; `MessageGapDetector::is_queued`): another copy ends with `outcome="already_queued"`, also during the
`overlap`, where it is counted, but only its outcome line is logged. A copy, whose first copy wasn't queued, for
example, because `allowed_updates` excluded it or the instance was closing, is queued as before. So
`outcome="queued"` means that the bot received the message twice: a repeat 1024 numbers or more below the highest one,
whose first receipt is forgotten, or an edited message, which the server doesn't check. TDLib gives the bot's own
sent message again as a new outgoing message, which the server never delivers, and it gives an incoming message twice,
for example, when the Telegram server pushes it with two PTS. With td-patch 0005 TDLib no longer applies a chain of PTS
updates, which repeats the update of the message and misses another one, which gave a message twice before; it logs the
warning `Refuse to apply <n> updates with PTS from <a> to <b> in <function>, which repeat <n> PTS: ...` instead and fills
the gap with `getDifference`. The update in the answer to the repair of a missing PTS is applied under its own PTS, so
that its push isn't applied again; for a later update than the requested one TDLib logs `Receive in the answer to the
repair of PTS <PTS> the update with PTS <PTS>: ...`. A message of a range, which the detector forgot (after 3600
seconds or because of the limit of ranges, below), is counted as repeated too. Repeats outside of the overlap are logged
with their first receipt and their outcome, see [Repeated and recovered messages](#repeated-and-recovered-messages).

`tgbotapi_checked_messages_total` shows that the detector works: if it doesn't grow, while bots receive or send
messages in private chats or basic groups, for example while `tgbotapi_bot_updates_total{type="message"}` grows for a
bot without supergroups, then the detector receives no messages, for example after a change of the server, and 0
missing messages mean nothing.

Values of `phase`, where the loss happened; a message, which is missing between two received messages, gets the first
phase in this list, which was in effect at any time between their arrivals, and a message dropped by the old instance
gets the phase of the drop:

| `phase` | From | Until |
|---|---|---|
| `restart` | the start of a graceful restart of the TDLib instance, including the preparation of a hot handover | the switch of a hot handover to the new instance; or the first check, once a second, 60 seconds after the creation of the new instance of a usual restart or after the cancel of the restart |
| `overlap` | the switch of a hot handover | the first check, once a second, 60 seconds after the close of the old instance, which is at most 3600 seconds after the switch |
| `normal` | other time | |

The 60 seconds after a usual restart, a cancelled restart or the close of the old instance cover the catch-up of the
instance, which stays, so its losses are counted in the phase of the restart and not in the baseline. So a message
missing across the cut of a hot handover, after a usual or a cancelled restart, or in the 60 seconds after the old
instance was closed, is counted as `restart` or `overlap`; the next restart ends these 60 seconds at once.

Values of `cause`:

| `cause` | Meaning |
|---|---|
| `unseen` | no TDLib instance gave the message to the server |
| `outgoing_unconfirmed` | no TDLib instance gave the message to the server, but it can be one of the bot's own messages: between the arrivals of the messages around the range the bot sent at least as many messages of private chats and basic groups, which TDLib hadn't confirmed (`updateMessageSendSucceeded`) or which failed (`updateMessageSendFailed`) or which the instance didn't finish before it was closed. The Telegram server can take a number for a send and confirm it late or never, for example for a part of a group of media, which failed: a message, which is confirmed later, is counted as recovered with this cause. Report RC2 (2026-12-20), 5.1 and 5.2: a production server counted such numbers as `unseen`, whose confirmations came 197-225 seconds later; a range larger than the number of such sends stays `unseen`, so a real loss isn't hidden by a send |
| `retired_drop` | only the old instance of a hot handover gave the message, and it dropped it. Expected to be 0: the old instance drops messages of private chats and basic groups no more, it handles them through the deduplication ([RESTARTS.md](RESTARTS.md#hot-handover)). Until v10.3.2 it dropped them after the commit, because the new instance was assumed to receive them, but Telegram delivers each update through one randomly chosen session, also one of the old instance, so they were lost: 587 of the 886 messages, which a production server of v10.3.2 missed in 11 hours (the owner's logs, not in the repository), had this cause. With `phase` `restart` these were messages, which the old instance received after the cut and dropped at the commit; with `overlap` messages, which it received after the switch, for example in `getDifference` |

The log line, with the verbosity level 2 (WARNING), names the range of `message_id` values and not the chat: the numbers
are unique only for the bot, and no chat identifiers or contents are logged. A missing range is logged once, when it is
counted, at most 10 ranges of a bot per second:

```
Bot <id> is missing <N> messages <first>-<last> of private chats and basic groups: phase <phase>, cause <cause>, noticed <seconds> seconds <after|before> the last switch of a hot handover
Bot <id> is missing 1 message <message_id> of private chats and basic groups: phase <phase>, cause <cause>, no hot handover since the start of the bot
Bot <id> is missing <N> more messages in <K> more gaps: <first>-<last> <message_id> ...[ and <M> more gaps]
Bot <id> is missing <N> messages, which were counted before the timeout, because more than 1024 gaps were open
```

The third line follows the first 10 ranges of a check and lists the next at most 100 ranges as `<first>-<last>` or a
single `<message_id>` in ascending order (`MAX_LOGGED_GAPS` and `MAX_LISTED_GAPS` in `telegram-bot-api/Handover.h`).

`noticed` is the time, when a higher number was received or the old instance dropped the message, relative to the last
switch of a hot handover of the bot. The detector keeps at most 1024 ranges of a bot, open or declared in the last 3600
seconds; if there are more, the lowest open ranges are counted at once, which the last line reports, and the lowest
declared ranges are forgotten; messages of these ranges, which come later, aren't counted as recovered. Recovered
messages are logged, see [Repeated and recovered messages](#repeated-and-recovered-messages). The detector takes 304
bytes of each bot, 16 KiB from the first message of the bot for the first receipts of the last 1024 numbers, and 32
bytes per range; its array of ranges grows by doubling and isn't shrunk, so a bot, which once had more than 1024
ranges, keeps 64 KiB of ranges until the bot is removed (`sizeof` with GCC on x86-64).

To find losses, compare the missing messages with the recovered ones and with the rate of `phase="normal"`, which is
the baseline of losses and false positives outside restarts:

```
# messages lost in the last day, which weren't received later
sum by (phase, cause) (increase(tgbotapi_missing_messages_total[1d]) - increase(tgbotapi_recovered_messages_total[1d]))
# messages, which the detector received in the last hour; 0 while bots receive messages means, that it is blind
sum by (source) (increase(tgbotapi_checked_messages_total[1h]))
# messages, which TDLib gave twice to one instance outside restarts; whether a bot received them twice is below
increase(tgbotapi_repeated_messages_total{phase="normal"}[1d])
# repeated messages, which the bots received twice as updates; the other outcomes didn't reach the bots
increase(tgbotapi_repeated_message_outcomes_total{outcome="queued"}[1d])
# second copies of messages, which the server didn't queue again, also during the overlap of hot handovers
increase(tgbotapi_repeated_message_outcomes_total{outcome="already_queued"}[1d])
# missing messages per restart, which can be compared with the normal rate per hour
sum(increase(tgbotapi_missing_messages_total{phase!="normal"}[1d])) / sum(increase(tgbotapi_tdlib_restarts_total[1d]))
sum(increase(tgbotapi_missing_messages_total{phase="normal"}[1d])) / 24
```

Not covered: updates without a sequence (callback and inline queries, chosen inline results, shipping and pre-checkout
queries, custom events and queries, stopped drafts); the updates of the QTS sequence (chat member updates, poll
answers, join requests, chat boosts, message reactions, business connections and messages, purchased paid media,
managed bots, guest queries, user subscriptions), whose sequence isn't visible without changes of TDLib; messages of
supergroups and channels, which have their own message boxes, where bots in the privacy mode legitimately skip
numbers (TDLib with td-patch 0005 logs the outcome of every skipped update of a channel or a supergroup by its message,
except the known ones, which the instance had delivered, which its summary line counts separately as `<c> of them in
channels`; [td-patches/README.md](td-patches/README.md), report RC2 5.4); edits, deletions and reads of messages in
private chats and basic groups, which don't use numbers, but are sent in the same sequence of updates, so missing
messages are their proxy; losses after the update was received from
TDLib, which other metrics count: `tgbotapi_bot_updates_total` with `result="failed"` or `filtered` and
`tgbotapi_bot_webhook_dropped_updates_total`. Ranges, which are still open, when the bot is removed or the server
stops, aren't counted.

Possible false positives, which are mostly recovered or rare:

* a message delivered later than 60 seconds, for example if the new instance connects late, TDLib waits because of
  flood limits, or TDLib repairs the sequence later; it is counted in the recovered messages too;
* a message, which was deleted, or whose chat history was cleared, before any instance received it, for example in a
  catch-up after a long outage; TDLib doesn't add such messages
  (td/td/telegram/MessagesManager.cpp:31122-31135, 31184-31192, 31195-31222), nor auto-deleted messages, whose time
  expired before they were received (31383-31393; the shortest auto-delete time is a day);
* a sent message, which TDLib couldn't add after the server accepted it, for which TDLib reports the deletion
  (MessagesManager.cpp:11990-11995, 12025-12035); it is counted with the cause `outgoing_unconfirmed`, like a send,
  which TDLib confirms late or never (see the causes above);
* basic groups with the privacy mode of the bot: it isn't known whether Telegram gives numbers of the bot's box to
  messages, which the bot doesn't receive; if so, they show as a steady `phase="normal",cause="unseen"` rate in bots
  with basic groups;
* more than 1024 ranges of a bot: the lowest open ranges are counted before the timeout.

### Repeated and recovered messages

A repeated message with `phase` `normal` or `restart`, and a recovered message in any phase, is logged with the
verbosity level 2 (WARNING), so that the log tells what happened to it; during the `overlap` of a hot handover repeats
are only counted, because both instances receive most messages. The lines name the number of the message in the
common message box of the bot, which TDLib logs too, and no chat identifiers or contents:

```
Bot <id> received message <message_id> again: source <source>, instance <n> (<active|old>), <incoming|outgoing>, phase <phase>, highest message <max_id>; first receipt: source <source>, instance <n>, <seconds> seconds ago
Bot <id> received message <message_id> again: ...; first receipt unknown
Bot <id> received message <message_id> declared missing: phase <phase>, cause <cause>, declared <seconds> seconds ago; source <source>, instance <n> (<active|old>)
Bot <id> handled message <message_id> received again by instance <n>: <outcome>
```

`source` is the source of `tgbotapi_bot_checked_messages_total`, `instance` the number of the TDLib instance of the
bot, which is also in the log tag of the line ([RESTARTS.md](RESTARTS.md#log-messages)), `old` the old instance of a
hot handover, `highest message` the highest number, which the detector received, and `first receipt` the first
receipt of the number by any instance of the bot. The detector remembers the first receipts of the last 1024 numbers
(`MessageGapDetector::FIRST_RECEIPT_COUNT`) in a table indexed by the number modulo 1024: a number, which no instance
received before, writes its entry, a repeat never does, so `first receipt unknown` means a number 1024 or more below
the highest one or one of a forgotten range. A message, which the old instance of a hot handover dropped, keeps the
receipt of the drop. The phase and the cause of a recovered message are those, under which it was counted as missing.
At most 10 such lines of a bot are logged in 60 seconds (`LogLineLimiter` in `telegram-bot-api/Handover.h`); the next
logged line ends with `; <N> earlier lines about repeated or recovered messages were suppressed`. The metrics count
every message, also the suppressed ones. Like every line of the `Client` of a bot, these lines start with the name of
the actor `[!Client/<bot token>]`, which contains the token of the bot ([README.md](README.md#security)); their text
has no token.

Each repeated message with `phase` `normal` or `restart` gets one outcome, which is counted in
`tgbotapi_bot_repeated_message_outcomes_total` and `tgbotapi_repeated_message_outcomes_total`, and logged as the last
line above, if its repeat was logged. A repeat of `updateNewMessage` gets it, when the server handles the message, so
the line can come after others; with `outcome="queued"` the line names the `update_id` of the second update:

| `outcome` | What became of the repeated message | Line |
|---|---|---|
| `queued` | the server added its update to the update queue again: the bot received the message twice | `queued as update <update_id>` |
| `not_queued` | the update wasn't added, because `allowed_updates` excludes it, or the update queue failed | `not queued: filtered by allowed_updates or failed` |
| `skipped` | the server skips it like other updates of messages, which it doesn't deliver, with the reason, for which `Client::need_skip_update_message` skipped it: `outgoing` (an outgoing message, whose content isn't delivered, for example a message of the bot, also one sent through another instance), `older than a day`, or `another filter`, for example a message of an imported history or an outgoing service message, which isn't delivered for its content | `skipped: <reason>` |
| `deduplicated` | the deduplication of a hot handover skipped it, because the other instance delivered it | `skipped as a duplicate of the other instance` |
| `not_update` | `updateMessageSendSucceeded`, a message sent by the bot through this instance, which is never an update | `not an update: sent by the bot` |
| `dropped` | the old instance of a hot handover dropped it | `dropped by the old instance` |
| `unknown` | the TDLib instance was closed before the server handled the message | `unknown: the instance was closed before the message was handled` |
| `already_queued` | an instance of the bot added an update of the type `message` of the message to the update queue before, so the server skips it; counted also during the `overlap`, where only this line is logged, for the copy received second by either instance | `skipped: already queued as a message update` |

How to read them: a repeat of the bot's own message, for example `source new_outgoing` with the first receipt `source
send_succeeded`, ends as `skipped: outgoing` and never reaches the bot; up to v10.3.6 most repeats were such copies,
which TDLib had skipped and delivered as new, since then td-patch 0005 knows a sent message. A repeat of an incoming
message, which TDLib applied twice, for example because the Telegram server pushed it with two PTS, ends as `skipped:
already queued as a message update`: the bot received it once; until v10.3.4 it ended as `queued as update
<update_id>`, and the bot received a second update. A chain of PTS updates, which repeats an update and misses another
one, and an answer to the repair of a missing PTS with a later message gave such repeats before td-patch 0005 (the
warnings `Refuse to apply <n> updates ...` and `Receive in the answer to the repair of PTS ...` with the same tag;
[td-patches/README.md](td-patches/README.md)). A repeated incoming message in the phase `normal` near the second line
would mean that the server returned an update with another PTS than its own, which it never did in 18836 answers of a
production log. The versions v10.3.5 and v10.3.6 rejected such answers (`Reject repair of PTS ...`) and lost messages. A
missing message, which td-patch 0005 delivers later, is logged as `Deliver skipped updateNewMessage with server
message <number> ...` and with the recovered line, if it came after 60 seconds. The lines and the counts of each
outcome are checked offline with a real server, whose TDLib receives these updates from a fake DC
(`test/restart/repeated_message_test.py`, [VERIFICATION.md](VERIFICATION.md#missing-messages)).

A message, which a TDLib instance received, but dropped, because it was closing, isn't missing for the detector, which
counted it as received. The `Client` logs such drops once, when its instance is closed, with at most 5 numbers:

```
Dropped <n> received messages (<message_id>, ..., ...) and <m> callback queries of bot <id> while closing
```

With session continuation the old instance of a hot handover is closed with its network on, and the relay copies
every push, which it receives after its close started, to the new instance, which delivers it
([RESTARTS.md](RESTARTS.md#phases)); only after the new instance failed twice the old one is closed with its network
off. So this line means a message lost by the close only, if no other instance delivered it, which the detector of
missing messages counts.

### Repeated queries

With `--tdlib-restart-hot-handover` the new instance of a hot handover continues the main sessions of the old one
([RESTARTS.md](RESTARTS.md#session-continuation)), and the Telegram server sends it again the updates, which the old
instance received, but didn't acknowledge before it closed. Updates without a sequence carry no PTS or QTS, which would
let TDLib skip them, so the server skips them by what it queued, for all instances of the bot (`HandoverDedup` in
`telegram-bot-api/Handover.h`):

| Updates | Key | Kept |
|---|---|---|
| callback queries (also of inline and business messages), inline queries, shipping and pre-checkout queries, custom queries | the kind and the identifier of the query | 120 seconds after it was queued, at most the last 4096 queued queries of the bot |
| polls | the state of the last queued update of the poll: TDLib sends `updatePoll` only when the poll changes, so the same state again is a repeat; a state, which comes back after another one, is delivered | 120 seconds after the last queued update of the poll, at most the last 4096 queued poll updates of the bot |
| chosen inline results, stopped drafts, custom events, which have no identifier | the user, query, result and inline message; the chat, topic and draft; the data | only a copy, which the other instance delivered during the overlap or within 60 seconds after the old instance closed; a later identical update is a new one |
| messages of supergroups and channels, edits of all messages (K4 of report RC2) | the chat, the message, the edit date and the type of the content | always, not only during hot handovers: 120 seconds after it was queued, at most the last 4096 queued versions of the bot; an instance never skips its own version |

From the start of a hot handover until the old instance is closed, nothing of the queries, the poll states and the
versions is forgotten, also beyond 4096, and what was remembered then is kept until 120 seconds after the close, so
that a relay copy, which the new instance handles after a long pause of the handover or after many other updates, is
skipped (`HandoverDedup::forget_old_queries`). A safety net bounds the memory of a long overlap (the old instance lives
up to 3600 seconds): at most 65536 queries, poll updates and versions each (`HANDOVER_RING_LIMIT`; at most about 25 MB
for a bot, est. from about 60 bytes for a query and 150 bytes for a poll update or a version with its key) are remembered during a handover; forgetting the oldest one beyond it is a failure, which is logged at
once (`Failure of the duplicate guard of the hot handover: 65536 <what> are remembered, ...`) and with its count at
the end of the handover (`The duplicate guard of the hot handover forgot <n> remembered updates at the limit ...`),
because a late copy of a forgotten update can be delivered again. A version key is stored once, in the map of
versions, which its queue refers to.

The Telegram server sends an update again only within seconds after the close of the old instance: TDLib acknowledges a
received message within 30 seconds (`ACK_DELAY` of `td/td/mtproto/SessionConnection.h`), usually with its next ping
within about 2 seconds (`ping_must_delay` of an online connection is `rtt()`, at least 2 seconds), the new instance
continues the sessions of the old one at its close (the table of td-patch 0008 keeps them by events, not for a fixed
time) and drops a repeat in a continued session by its `msg_id`, however late a bad network lets it come, and the relay
sends the copies of the old instance to the new one, as they are published. So 120 seconds after the close keep every update, which can come again
(a limit of memory, not of correctness: report RC2, 4.10), and the memory of a bot is that of its queries of the last 2 minutes, about 50 bytes each
(est.), and nothing for a quiet bot: old entries are forgotten with the next queued query and once a second. A query, which wasn't queued, for example, because `allowed_updates` excluded it, isn't
remembered. A skipped update
is counted in `tgbotapi_bot_repeated_queries_total` and `tgbotapi_repeated_queries_total` by its type and logged with
the verbosity level 2 (WARNING), at most 10 lines of a bot in 60 seconds, like the lines of repeated messages:

```
Skip repeated <type>[ <query id>] of bot <id>, received again by instance <n>[; <N> earlier lines about repeated queries were suppressed]
```

A few repeated callback queries per hot handover are expected; without hot handovers the series stay 0.

## CPU accounting

All bots work in shared threads, so the OS can't split their CPU time. Each thread has a timer, which interrupts the
thread after every 10 milliseconds of its CPU time (`--cpu-sampling-rate-hz`, 100 samples per second by default); the
signal handler only increments the number of samples of the current actor context. Once a second the samples are
attributed to bots, whose actors use the contexts, so `tgbotapi_bot_cpu_seconds_total` lags behind by up to a second.
Each sample represents 10 milliseconds, so the relative error is about `1 / sqrt(number of samples)`: 10% for one
second of CPU time.

Work, which is shared by all bots, isn't attributed: receiving and parsing of HTTP requests, writing of answers, the
update queue and `ClientManager`. It is counted in `tgbotapi_cpu_unattributed_seconds_total` and can be split between
bots in proportion to their requests, as shown below. The sum of CPU time of bots and of the unattributed CPU time
is equal to the sum of `tgbotapi_thread_cpu_seconds_total` with the accuracy of the sampling, except for CPU time of
bots, which aren't authorized yet or were removed.

CPU sampling uses `SIGPROF` and works only on Linux. Use `--cpu-sampling-rate-hz=0` to disable it, for example, to use
other profilers based on `SIGPROF`.

## Memory accounting

Memory allocation functions (`malloc`, `free`, `realloc` and others, and the C++ operators `new` and `delete`) are
replaced with wrappers, which forward calls to glibc or to an allocator loaded with `LD_PRELOAD`, for example jemalloc,
and

1. count the total size of live allocations exactly: `tgbotapi_heap_bytes`;
2. sample allocations: an allocation of `n` bytes is sampled with the probability `1 - exp(-(n + 16) / T)`, where `T` is
   `--memory-sampling-interval-kib` (64 KiB by default), and is counted with the weight `size / probability` for the bot,
   in which actor context it was made. The sum of the weights of live sampled allocations is an unbiased estimate of
   memory of the bot.

Memory belongs to the bot, which allocated it, until it is freed. New updates are counted in the part `updates`; they
aren't released by restarts, so restart limits use only the parts `client` and `tdlib`. During a hot handover memory of
a bot includes both TDLib instances until the old one is closed.

Some buffers of TDLib are allocated by their first use in a thread and kept for the lifetime of the thread, for example
1 MiB of `td::StackAllocator` in every thread except the main one. The server allocates them in every thread at its
start outside of bots (`ClientManager::warm_up_threads`), so that they aren't attributed to the bot, which happens to
use a thread first. Before, the part `tdlib` of the first started bot had 2.4 MiB more than that of an identical second
bot, and the part `client` of the first bot handed over grew by 1 MiB forever; now the difference is 0.4 MiB, and the
part `client` grows by 7 KiB ([VERIFICATION.md](VERIFICATION.md#hot-handovers), `hot_first_use_memory`). The buffers are
1 MiB in each of the 11 threads except the main one (`td/tdutils/td/utils/StackAllocator.cpp`), zeroed and so resident
at once. A thread allocates its buffer anyway at its first log message, formatted string or JSON answer, but some
threads rarely or never do that, so they keep the memory of the warm-up for good. Measured offline with the same build
without the call (3 runs each): an idle server has 25.6-25.9 MiB of resident memory and 12.8 MiB of heap instead of
16.8-17.0 and 3.8 MiB, about 9 MiB more; with 2 working bots 46.1-46.7 MiB and 14.8 MiB instead of 42.4-42.8 and 8.7
MiB, about 3.8 MiB of resident memory and 6.1 MiB of heap more, so after the work of 2 bots 6 of the 11 buffers still
hadn't been allocated without the warm-up. Objects, which TDLib creates once per process, still belong to the bot, which
created them first, for example the SSL context with the system certificates (`get_default_ssl_ctx` in
`td/tdnet/td/net/SslCtx.cpp`), which the first HTTPS webhook without its own certificate or the first HTTPS request of a
TDLib instance creates.

The server reports the standard deviation of the estimate of each bot in `tgbotapi_bot_memory_error_bytes`. It is
about `sqrt(T * memory)`: 2.6% for 100 MB and 0.6% for 2 GB with the default interval. The real value is within 3
standard deviations of the estimate in about 99.7% of cases, unless the bot has less than about 100 sampled
allocations. [VERIFICATION.md](VERIFICATION.md) proves this and describes how to check it on a running server.

With the environment variable `TELEGRAM_BOT_API_MEMORY_AUDIT=1` memory of each bot is also counted exactly at the cost
of a 16-byte header for every allocation; the mode is intended for verification of the estimates.

The accounting works only on Linux with dynamically linked glibc. `--memory-sampling-interval-kib=0` disables it, and
`-DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF` builds the server without the wrappers. Almost every allocation takes only a few
arithmetic operations without locks; once per `T` bytes of allocated memory on average a sampled allocation takes a
lock for a few microseconds. The accounting uses about 1 MB of memory plus a cache of up to 8 MiB of freed sampled
allocations. In the A/B test of [VERIFICATION.md](VERIFICATION.md#no-added-latency) it adds 0.9% of CPU time per
request and no measurable latency.

## Example queries

```
# top 10 bots by requests in the last hour
topk(10, sum by (bot) (increase(tgbotapi_bot_requests_total[1h])))

# share of 429 answers by bot and reason
sum by (bot, reason) (rate(tgbotapi_bot_requests_total{code="429"}[15m]))
  / ignoring(reason) group_left sum by (bot) (rate(tgbotapi_bot_requests_total[15m]))

# 99th percentile of answer time of each bot
histogram_quantile(0.99, sum by (bot, le) (rate(tgbotapi_bot_request_duration_seconds_bucket[5m])))

# CPU usage of bots in cores, including a share of the unattributed CPU time in proportion to their requests
sum by (bot) (rate(tgbotapi_bot_cpu_seconds_total[5m]))
+ scalar(rate(tgbotapi_cpu_unattributed_seconds_total[5m]))
  * sum by (bot) (rate(tgbotapi_bot_requests_total[5m])) / scalar(sum(rate(tgbotapi_bot_requests_total[5m])))

# load of the thread of TDLib instances; 1 means that the thread is the bottleneck of the server
rate(tgbotapi_thread_cpu_seconds_total{scheduler="0"}[1m])

# top 10 bots by memory and bounds, which contain the real value with the probability of about 99.7%
topk(10, sum by (bot) (tgbotapi_bot_memory_bytes))
sum by (bot) (tgbotapi_bot_memory_bytes) - 3 * tgbotapi_bot_memory_error_bytes
sum by (bot) (tgbotapi_bot_memory_bytes) + 3 * tgbotapi_bot_memory_error_bytes

# memory kept free by the allocator, and the deviation of the estimate in standard deviations
tgbotapi_process_resident_memory_bytes - tgbotapi_heap_bytes
abs(tgbotapi_heap_estimated_bytes - tgbotapi_heap_bytes) / tgbotapi_heap_estimate_error_bytes

# threads, which didn't handle the timer for more than 100 milliseconds during the last minute
tgbotapi_scheduler_max_lag_seconds > 0.1

# bots, whose old instance of a hot handover has been finishing its requests for more than 10 minutes
tgbotapi_bot_retired_instance_age_seconds > 600

# failed restarts in the last day, in total and by reason; the server metric exports every reason from the start, so
# the first failure of a reason is counted too, also of bots, which were removed since
sum without (reason) (increase(tgbotapi_tdlib_failed_restarts_total[1d]))
increase(tgbotapi_tdlib_failed_restarts_total{reason=~"successor_failed|cut|network|other"}[1d]) > 0

# messages of private chats and basic groups lost in the last day, which weren't received later, by phase and cause;
# see "Missing messages"
sum by (phase, cause) (increase(tgbotapi_missing_messages_total[1d]) - increase(tgbotapi_recovered_messages_total[1d]))
# the detector of missing messages received nothing in the last hour, while bots received messages; for bots with
# private chats, as messages of supergroups and channels aren't checked
sum(increase(tgbotapi_checked_messages_total[1h])) == 0
  and on() sum(increase(tgbotapi_bot_updates_total{type="message"}[1h])) > 0

# failed restarts by bot and key steps of hot handovers without a prepared key by result since the start of the bots;
# increase() isn't used, because a series appears with its first event, which it doesn't count (see "Semantics")
sum by (bot, reason) (tgbotapi_bot_tdlib_failed_restarts_total)
sum by (result) (tgbotapi_bot_handover_key_steps_total{result!="prepared"})
```

## Limitations

* Memory of a bot is a statistical estimate. Free memory, which the allocator didn't return to the OS, belongs to
  nobody: `tgbotapi_process_resident_memory_bytes - tgbotapi_heap_bytes`.
* Disk I/O isn't split by bots: databases of all bots are written by one thread through the shared page cache.
* Values of a page are read at slightly different times, so sums of related metrics may differ by recent changes.

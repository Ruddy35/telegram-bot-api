# Graceful restarts of TDLib instances

Each bot on the server is served by its own TDLib instance. The instance keeps in memory every user, chat, file and
media object the bot has ever seen, so memory usage of a long-running server grows without bound. This fork can close
and reopen the TDLib instance of one bot on the fly, which releases all its memory without restarting the process.

For the bot a restart looks like a short delay of answers: no request fails, no update is lost or sent twice, the
webhook and `allowed_updates` are kept, no new login is needed, and other bots aren't affected.

## Why memory grows

| Objects | Where | Released |
|---|---|---|
| File nodes and their indexes | TDLib `FileManager` (`file_nodes_`, `file_id_info_`, `remote_location_to_file_id_`) | Never: an integer `file_id` must stay valid for the lifetime of the instance |
| Media metadata: videos, documents, audio, animations, stickers | TDLib `VideosManager`, `DocumentsManager` and others | Never |
| Chats (`Dialog`) | TDLib `MessagesManager::dialogs_` | Never |
| Users, basic groups, supergroups and their full info | TDLib `UserManager`, `ChatManager` | Never |
| Messages | TDLib `MessagesManager` | After `message_unload_delay` (1800 seconds for bots by default) |
| Bot API cache of messages | `Client::messages_` | When TDLib deletes the messages |
| Bot API cache of users and chats | `Client::users_`, `chats_`, `groups_`, `supergroups_` | Never |

Memory of an instance grows with the number of unique users, chats and files the bot has seen since the start of the
instance. The objects are referenced from many places in TDLib, so the only correct way to release them is to destroy
the instance. The metric `tgbotapi_bot_tdlib_objects` (see [METRICS.md](METRICS.md)) shows the numbers of these objects
for each bot.

## How a restart works

A restart of a bot has three phases; `ClientManager` keeps the state of the bot, and `Client` does the work.

1. **Pausing.** `ClientManager` delays only `getUpdates` requests of the bot; all other requests are processed as
   usual. The `Client`
   * answers the active long polling `getUpdates` request with the updates, which are already in the queue;
   * pauses the webhook: no new updates are sent, and the updates, which are being sent, wait for the answer of the
     webhook, so no update is sent twice. A webhook handler can call API methods before answering, as many bot
     frameworks do;
   * waits until the bot has no active requests. The bot receives no new updates, so its work naturally finishes.
2. **Draining.** `ClientManager` delays all requests of the bot (up to 10000; further requests get
   `429 Too Many Requests: retry after 1`). The `Client` waits until all requests to TDLib are finished and all received
   updates are handled, then disables network of the instance, so no new updates are received from Telegram. After
   0.5 seconds the check is repeated; if updates arrived meanwhile, the network is enabled back and the phase
   continues. Updates, which weren't received from Telegram yet, are received by the new instance, because the instance
   stores its update state in its database.
3. **Closing.** The TDLib instance is closed, and its memory is released. Then `ClientManager` creates a new `Client`
   with the same token and database, so no new login is needed, restores the webhook from `webhooks_db.binlog`, as on
   server start, and passes it all delayed requests in their original order.

The first two phases must finish in `--tdlib-restart-drain-timeout-seconds` seconds in total, excluding the time to disable
network. Otherwise the restart is **cancelled**: the webhook and the network are resumed, delayed requests are passed
to the old instance, and the bot works as before. A restart is also cancelled if the webhook is changed during it, and
it doesn't start while `setWebhook` is being processed. If the instance is being closed for another reason (`logOut`,
`close`, revoked token, server shutdown), the restart is cancelled, and the instance is closed as without the fork.

Requests are delayed from the start of the second phase until the new instance is ready: in the tests of
[VERIFICATION.md](VERIFICATION.md#graceful-restarts) at most 0.52 seconds, most of which is the 0.5-second wait after
network is disabled; closing and opening of a big database takes longer.

Delayed requests fail with `429 Too Many Requests: retry after 1` only if a restart lasts more than
`--tdlib-restart-drain-timeout-seconds` plus 120 seconds, which doesn't happen in practice, because closing and opening an
instance takes from milliseconds to a few seconds.

## When restarts happen

Only one instance is restarted at a time, and starts of restarts are separated by at least `--tdlib-restart-cooldown-seconds`
seconds; after a [hot handover](#hot-handover) the next bot may be restarted while the old instance of the previous
one still finishes its requests, but a bot is handed over again only after its old instance is closed. A cancelled automatic restart is retried after 5 minutes multiplied by the number of failures in a row, but
not later than in an hour.

| Option | Default | Meaning |
|---|---|---|
| `--tdlib-restart-memory-limit-mib=<MiB>` | disabled | While resident memory of the server exceeds the limit, restart the instance, which uses the most memory, checking every 5 seconds. Memory of an instance is estimated by memory accounting (part `client` plus part `tdlib` in [METRICS.md](METRICS.md)), or by the number of updates received from TDLib if the accounting is disabled |
| `--tdlib-restart-bot-memory-limit-mib=<MiB>` | disabled | Restart the instance of a bot, which uses more memory than the limit, checking every 5 seconds. Requires memory accounting |
| `--tdlib-restart-min-uptime-seconds=<seconds>` | 3600 | Instances, which work less than this time, aren't restarted because of the memory limits. It prevents endless restarts if memory isn't released, for example, because of heap fragmentation |
| `--tdlib-restart-interval-seconds=<seconds>` | disabled | Restart each instance after it works for the specified time plus a random delay of up to 10% |
| `--tdlib-restart-drain-timeout-seconds=<seconds>` | 30 | Maximum duration of the first two phases, 1-3600; in a [hot handover](#hot-handover) of the wait for the main session `#0` in Preparing, during which nothing is delayed, and of Pausing each |
| `--tdlib-restart-cooldown-seconds=<seconds>` | 10 | Minimum delay between starts of restarts, including requested ones |
| `--malloc-trim` | disabled | Call `malloc_trim(0)` 10 seconds after the last restart to return free memory to the OS; only for the glibc allocator. Recommended with `--tdlib-restart-hot-handover`, see [Memory and metrics](#memory-and-metrics) |
| `--tdlib-restart-hot-handover` | disabled | Hand a bot over to a new TDLib instance during a restart, so that its requests and updates pause for less than a second; see [Hot handover](#hot-handover) |
| `--message-unload-delay-seconds=<seconds>` | TDLib default | Delay after which unused messages are unloaded from memory of TDLib instances, 60-86400 |

Without these options restarts behave as in the original server; the server still follows the database slot pointer
of [hot handovers](#database-slots) and sets the options of td-patches 0003 and 0004 at every start of an instance,
and td-patch 0003 changes the number of main sessions of a running instance gracefully, see
[td-patches/README.md](td-patches/README.md).

Example for a server with dozens of bots and a memory limit of 8 GB:

```
telegram-bot-api ... --tdlib-restart-memory-limit-mib=5500 --tdlib-restart-bot-memory-limit-mib=1500
```

Choose the bot memory limit above the memory, which ordinary bots use after a day of work, using
`tgbotapi_bot_memory_bytes{part=~"client|tdlib"}`. A bot, which uses more memory than the limit right after a
restart, is restarted once in `--tdlib-restart-min-uptime-seconds` seconds; such restarts are visible in
`tgbotapi_bot_tdlib_restarts_total`.

## Manual restarts and monitoring

The statistics port (`--http-stat-port`) must be accessible only from the internal network; this is already required by
the original server, because the port allows to change the verbosity level. Every request to the port must have the
access token `--http-stat-token`; see the section "Security" in [README.md](README.md#security). After an update from a
version without the token, requests are denied with 403 until the token is set on the server and with 401 until it is
set in the scripts.

```
curl -f -H "Authorization: Bearer <token>" 'http://127.0.0.1:<stat port>/?restart=<bot_id>'  # restart one bot
curl -f -H "Authorization: Bearer <token>" 'http://127.0.0.1:<stat port>/?restart=all'       # restart all bots in turn
```

`-f` makes `curl` exit with an error if the request is denied, so a script or a timer notices a missing or a wrong
token.

`<bot_id>` is the part of the token before the colon. The answer contains `tdlib_restart_requested` with the number of
requested restarts. Requested restarts are started before other restarts.

The statistics page has new lines `tdlib_restart_count` and `tdlib_failed_restart_count` for the server and
`tdlib_update_count`, `tdlib_restart_count`, `tdlib_next_restart_in_seconds` for each bot; during a restart also
`tdlib_restart_state` (`preparing` during the preparation of a hot handover, `pausing`, `draining` or `closing`),
`tdlib_restart_duration_seconds` and
`tdlib_restart_delayed_query_count`. `uptime` of a bot is the uptime of its current instance. Metrics of restarts are
described in [METRICS.md](METRICS.md): `tgbotapi_bot_tdlib_failed_restarts_total` counts the cancelled restarts of each
bot by reason, for example `drain_timeout` for a restart, whose requests weren't finished in time, and
`tgbotapi_tdlib_failed_restarts_total` counts them by the same reasons for the whole server, including bots, which were
removed since.

Log messages with the verbosity level 2 (WARNING):

```
Start graceful restart of TDLib instance of bot <id> with uptime <seconds> because of <request|memory limit|bot memory limit|uptime>
Close TDLib instance for restart
Closed TDLib instance of bot <id> for restart in <seconds> seconds; have <N> delayed queries
Failed to restart TDLib instance of bot <id>: <message> (reason <reason>)
Released free memory to the OS in <seconds> seconds
```

The lines of the `Client` and of the TDLib instance of a bot have the log tag `[#<bot id>.<n>]` with the number of
the instance ([Log messages](#log-messages)).

Messages of private chats and basic groups, which the server didn't receive from TDLib during a restart, a hot
handover or normal work, are counted by `tgbotapi_missing_messages_total` with the labels `phase` and `cause` and
logged with the same verbosity as `Bot <id> is missing <N> messages <first>-<last> of private chats and basic groups:
phase <phase>, cause <cause>, ...`; see [METRICS.md](METRICS.md#missing-messages). A message, which an instance
received again outside of the overlap of a hot handover, and a missing message received later are logged with their
first receipt and the outcome ([METRICS.md](METRICS.md#repeated-and-recovered-messages)).

`<reason>` of `Failed to restart` is the value of the label `reason` of `tgbotapi_bot_tdlib_failed_restarts_total` and
`tgbotapi_tdlib_failed_restarts_total`, under which the failure is counted, and `<message>` says what happened, for
example `active requests weren't finished in time (reason drain_timeout)`. The log messages of hot handovers are listed
in [Hot handover](#hot-handover).

## Hot handover

With `--tdlib-restart-hot-handover` a restart of a bot doesn't wait for its requests. A new TDLib instance opens a copy of
the database and delivers the updates at once, while the old instance answers requests until the new one is connected
to Telegram, finishes its active requests and then closes.
Requests and updates of a polling bot pause for less than a second instead of up to
`--tdlib-restart-drain-timeout-seconds`; nothing is lost, duplicated or failed. The design and its evidence are in
[docs/hot-handover/README.md](docs/hot-handover/README.md).

### When it applies

With the option every restart is a hot handover; the server never makes a usual restart then. Every instance uses one
main session per DC less than the bot is allowed (`session_count - 1`, at least 1), and the new instance of a handover
starts with 1, so that the two instances together open `session_count` main sessions, but at least 2. With
[session continuation](#session-continuation) the new instance takes the main session `#0` over instead of opening one
more, so a bot with `session_count` 2 uses both sessions all the time, and the two instances together never have more
than 2. (Until v10.3.6 the old instance of such a bot opened `#1` only for the handover, the new one didn't continue it,
and what Telegram assigned to it, until its key was dropped, was lost.)

Telegram allows a bot `tmp_sessions` main sessions at once (the TDLib option `session_count`, which is 0 if the server
sends no `tmp_sessions`); its documentation says: "The client must not open more concurrent sessions towards the home
DC than the number specified in tmp_sessions (which defaults to 1 if the flag is absent), otherwise the server will
terminate all sessions an AUTH_KEY_DUPLICATED error, which will also invalidate the authorization key"
(https://core.telegram.org/api/datacenter#parallel-sessions). When a bot loses its authorization, this fork deletes its
database and files.

* A bot with `session_count` 2 or more uses perfect forward secrecy: every session uses its own temporary key bound to
  the permanent key of the bot. Its instances stay within the limit, and the old instance prepares the temporary key of
  the new one (step 1 of the phases below).
* A bot with `session_count` 0 or 1 uses no temporary keys, because TDLib uses them only if `session_count` is above 1
  or the option `use_pfs` is set, which the server never does (`NetQueryDispatcher::get_use_pfs`, changed by td-patch
  0003). Both instances use the permanent key of the bot, and
  during a handover they open 2 main sessions, one more than the documented limit, so the server may invalidate the key
  and the bot loses its data. The owner of this fork accepted the risk, because the server didn't enforce the limit in
  the live tests of the TDLib instances of 2026-12-07/08 with a test bot with `session_count = 0`
  ([docs/hot-handover/evidence/live-2026-12-07](docs/hot-handover/evidence/live-2026-12-07/README.md)): with 1 main
  session per instance (series 1) it made 48 hot handovers, and its two instances overlapped for 3 times 600 seconds
  and once for 5855 seconds; with up to 4 main sessions at once (series 2) it made 10 more handovers and overlapped for
  600 seconds; no TDLib log or events file of the runs has an `AUTH_KEY_` line, and no update was lost. Every
  server-level acceptance run went further above the limit with the same bot: with the test-only
  `TDLIB_TEST_SESSION_COUNT=4` each instance used 3 main sessions with temporary keys all the time, and 4 were open
  during every handover. On a VPS on 2026-12-11 that made 60 hot handovers in about 63 minutes, and on 2026-12-11/12
  15 more in about 19 minutes, with no `AUTH_KEY_` line in any server log and every update delivered exactly once
  ([live-2026-12-11-vps](docs/hot-handover/evidence/live-2026-12-11-vps/README.md),
  [live-2026-12-12-vps](docs/hot-handover/evidence/live-2026-12-12-vps/README.md)). With `--tdlib-restart-hot-handover`
  and the same bot without `TDLIB_TEST_SESSION_COUNT` (`session_count = 0`, no temporary keys), a server-level run on
  the VPS on 2026-12-12 made 10 hot handovers with 2 main sessions on the permanent key during each: request pause
  p50 0.116 s and max 0.175 s, update pause p50 0.155 s and max 0.421 s, every update exactly once, no `AUTH_KEY_` line
  ([live-2026-12-12-vps-1-session](docs/hot-handover/evidence/live-2026-12-12-vps-1-session/README.md)). Telegram can
  start to enforce the limit at any time. The option applies to every bot of the server, so enable it only if the risk
  is acceptable for every bot of the server with `session_count` 0 or 1. The step of the temporary key is skipped.
* If `session_count` isn't known in 5 seconds, a logged failure, the handover is cancelled with session continuation
  (`session_count wasn't received`, reason `other`) and retried later, because the main session `#0` of the old
  instance can't be handed over then and would be orphaned at its close (report RC2, 4.9, class d2); without session
  continuation the step of the temporary key is skipped too, and the new instance of a bot, which uses temporary keys,
  creates its own key when it connects.

If an option of the TDLib patches below wasn't set at the start of the instance, the instances could open more main
sessions than intended, so the restart is cancelled, logged with the reason
`options of hot handovers weren't set at the start of the TDLib instance` (see Log messages), and retried as a
restart, whose requests weren't finished in time: an automatic restart after 5 minutes, 10 minutes after the second
failure and so on up to 1 hour. The bot keeps working meanwhile, but the options are set only when an instance starts,
so the next attempts fail too until the instance is started again, for example after the server is restarted. TDLib
accepts the options, whose names begin with `x`, without checks except that a name must be at most 255 characters long
(`OptionManager::set_option`), so this isn't expected.

### Phases

1. **Preparing** (statistics state `preparing`). Requests aren't delayed. The old instance reads `session_count`. If it
   is 0 or 1, the bot uses no temporary keys, and the step ends at once; if it isn't known in 5 seconds, the handover is
   cancelled with session continuation and the step ends then without it (see "When it applies"). Otherwise the old instance asks TDLib to create and bind
   the temporary key of the main session of the new instance in a separate short-lived session, so that the new instance
   doesn't create one when it connects; this takes about 1.6 seconds plus a round trip (estimated from the live tests of
   [docs/hot-handover/evidence/live-2026-12-07](docs/hot-handover/evidence/live-2026-12-07/README.md)). The key is saved
   with its server salts, so that the first message of the new instance needs no extra round trip for a salt. The handover
   continues after 10 seconds without the key; then the new instance creates its own key and connects about 1.3 seconds
   later (live tests of 2026-12-10: 2.09 instead of 0.76 seconds after the cut, medians), so updates pause longer.
   With [session continuation](#session-continuation) no key is prepared: the new instance continues the main session
   `#0` of the old one with its key (`Skip temporary key ...: the next instance continues the first main session`).
   Instead the old instance does here what can take long, while the bot works as usual: `getUpdates` is answered and
   confirms updates, a long poll isn't cut short, and the webhook gets updates and can be changed. It sends no new
   query to its main session `#0` from now on, and this step ends only after `#0` has no query in flight, however long
   its last query takes, for example a `sendMediaGroup` or a `sendVideo` by URL; TDLib reports it
   (`xfirst_main_session_idle` of `td-patches/0003`). At the same time it starts the relay of pushes
   (`xrelay_updates` of `td-patches/0008`): from then on every push, which any of its sessions parses, is copied to the
   new instance of the bot in the process in the same step, before its receipt can be acknowledged, also while the
   instance is closing. TDLib answers the request at the clean point: the relay markers, which follow the pushes parsed
   before the relay, came through the same path, and TDLib holds nothing (no update in a gap of PTS, QTS or seq, no
   update postponed during a `getDifference`, no postponed update of a channel) and runs no `getDifference` and no
   repair of a missing PTS (the strict form of report RC2, 4.12 p. 2; only a first synchronization, which never ended,
   for example without network, isn't waited for, because every push is postponed until it ends), so the old instance
   handled every push, which wasn't copied. Both facts stay true till the cut, because `#0` gets no new queries and
   every later push is copied. If a query in `#0` isn't answered or the clean point isn't reached in
   `--tdlib-restart-drain-timeout-seconds` seconds, the handover is cancelled ("the first main session didn't finish its
   queries in time" or "the relay of updates didn't reach its clean point in time") and retried later; if the relay
   can't be started, at once ("failed to relay updates: ..."). Nothing was handed over or delayed then.
   (In v10.3.6 and v10.3.7 this wait was a part of the pause: updates waited for the slowest query of `#0`, up to 10
   seconds in production.)
2. **Pausing.** As in a usual restart, except that active requests aren't waited for: `getUpdates` requests are delayed
   from now on, the active long poll is answered, and the webhook is paused. For a polling bot the pause ends at once.
   Updates, which TDLib receives from now on, wait in the update queue of the bot.
3. **Cut.** All requests are delayed. The old instance disables its network and, at the answer of TDLib, without a quiet
   wait (what it received before is handled or copied), stops saving its update state, with session continuation releases its main session `#0` (it is closed and handed
   over in the process, and only after TDLib answered that it is published, the database is written, so the new
   instance, which is created later, continues it; `td-patches/0008`), writes its database and copies `td.binlog` to
   the other slot of the bot. Writing the
   slot to the pointer file commits the handover. The cut must finish in 2 seconds; otherwise the handover is
   cancelled, and nothing is restarted: the old instance saves its update state and receives updates again, and the bot
   works as before; its new main session `#0` continues the released one, so nothing the Telegram server kept for it
   is lost. The copy runs on a thread without long tasks; once started, it isn't interrupted, so the deadline is
   checked when it starts and before the pointer is written. Until the commit or the cancel the old instance keeps only
   the updates of the QTS sequence, which the commit gives to the new instance (see Drain); it handles all other updates
   and the answers of TDLib at once and in their order.
   (Until v10.3.8 it kept all updates, but not the answers of TDLib: an answer about a chat or a user, which the instance
   didn't know yet, crashed the server.)
4. **Switch.** A new instance opens the copy, restores the webhook, starts with one main session and receives the
   updates after the cut. Telegram delivers each update of a bot through one of its active main sessions, which it
   chooses randomly ("each update will be delivered via only one of the currently active sessions, chosen randomly",
   https://core.telegram.org/api/datacenter), so the old instance, whose main sessions stay open, receives a part of
   the updates after the switch too; with session continuation the new instance gets a copy of each of them through the
   relay (see Preparing), without it only from its own `getDifference` or never (see Drain). The old instance enables its network again, and the delayed requests and new ones go to it in
   their original order, until the new instance is connected to Telegram for the first time (`connectionStateReady` of
   TDLib) or receives its first update for the bot, whichever happens first, but not longer than 5 seconds; then they
   go to the new instance. So requests pause for the cut and the reconnection of the old instance, which keeps its
   sessions and keys, and not until the new instance is connected, which took 0.6-1.1 seconds after the cut with the
   prepared key in the live tests of 2026-12-10. `getUpdates`, `setWebhook`, `deleteWebhook`, `getWebhookInfo`, `close`
   and `logOut` go to the new instance at once, because it delivers the updates. A request, which the bot sends after
   it got an update of the new instance, goes to the new instance; until then the old instance answers with its state
   at the cut, so a change after the cut, which the bot learns otherwise than from an update, can be unknown to it. Two
   requests to the same chat, which the bot sends without waiting for the answer to the first one, can be executed in
   reverse order, if the first one goes to the old instance and the second one to the new instance; a bot, which waits
   for each answer, isn't affected.
5. **Drain.** The old instance finishes its active requests and the updates, which it received before the cut. Of
   the updates, which it receives after the switch, it delivers new and edited messages of all chats, polls and the
   updates without a sequence (callback and inline queries, shipping and pre-checkout queries, custom events and
   queries); the instances share a deduplication, which delivers each message and poll update once, whichever instance
   receives it first. It drops the updates of the QTS sequence (chat member updates, poll answers, join requests, chat
   boosts, message reactions, business connections and messages, purchased paid media, managed bots, guest queries,
   user subscriptions): it acknowledges them only up to the cut (td-patch 0003), so the new instance receives them in
   its `getDifference`, usually within about a second, but later for an update pushed shortly before the old instance
   is closed (see [Limits](#limits)). When requests go to the new instance and it has no work left, it is closed with
   its network on, by facts, never after a quiet wait: every push, which it parses until its sessions are closed, is
   copied to the new instance, which continues its main sessions and gets what the Telegram server kept for them. With
   [session continuation](#session-continuation), if its preparation started the relay, it asks TDLib once more for the
   clean point (`xrelay_updates`) and is closed at the answer, if it is still idle then and sent no request to TDLib
   after it asked, otherwise it asks again, when it is idle again; so TDLib holds no update from the result of one of
   its own requests, which no push carried and the relay therefore has no copy of. Without session continuation it is closed with network, when it has
   no work left, as before. In any case it is closed after 3600 seconds, a failure, which is logged (`because of the
   lifetime limit`); then its remaining requests fail. Its work includes uploads, which it delays by
   less than 6 seconds, when files of the same size are sent in a burst. After that the new instance uses all its main
   sessions, and free memory is returned to the OS with `--malloc-trim`. Its memory is released only when it is closed,
   so meanwhile `--tdlib-restart-memory-limit-mib` doesn't restart other bots.

So `getUpdates` of a polling bot waits from the start of Pausing until the new instance is authorized, which answers the
delayed requests: for the cut and the opening of the copied database, not for any request to Telegram. The log has both
numbers of each handover: how long the queries of `#0` were waited for, during which nothing was delayed (`The first main session of bot
<id> has no queries in flight after <seconds> seconds`), and how long `getUpdates` was delayed (`Delayed getUpdates of
bot <id> for <seconds> seconds ...`).

A webhook bot also waits in Pausing until the webhook answers the updates, which are being sent, so its pause includes
the time of its handler.

### Database slots

The database of a bot is in `<bot dir>/<binlog>` (slot 0) or in `<bot dir>/1/<binlog>` (slot 1); the file
`<bot dir>/db` contains the current slot, `0` or `1`, and is written only by hot handovers. `<bot dir>` is the
directory `<token>` of the bot in the working directory, `<token>:T` for a bot of the test DC, with `~` instead of `:`
if the file system doesn't allow colons; `<binlog>` is `td.binlog`, `td_test.binlog` for a bot of the test DC. Files,
`cert.pem` of the webhook and the directory of the bot are shared by both slots. The server uses the slot of the
pointer with or without the option.
If the pointer exists but can't be read or contains anything else, the bot isn't started, because the other slot can
contain an old database: the server logs `Failed to read the database slot of bot <id>: <reason>` as an error, the
request gets `429 Too Many Requests: retry after 5`, and a later request tries again.

To downgrade to a server without this support, stop the server and, for every bot whose `<bot dir>/db` contains `1`,
copy `<bot dir>/1/<binlog>` over `<bot dir>/<binlog>` and delete `<bot dir>/db`.

### Failures

| Failure | Result |
|---|---|
| An option of the TDLib patches wasn't set at the start of the instance | The restart is cancelled in Preparing, before requests are delayed, and retried later; it is never made as a usual restart |
| `close`, `logOut` or server shutdown before the switch, or a change of the webhook after Preparing | The restart is cancelled, and nothing is restarted: the instance is closed as requested, or after a change of the webhook it works as before, and an automatic restart is retried later, again as a hot handover; a change of the webhook during Preparing doesn't cancel it, except that a `setWebhook`, which is still being processed at its end, cancels it (`The bot can't be restarted now`, reason `not_restartable`) |
| An error or the 2-second deadline in the cut | The handover is cancelled; the old instance works as before |
| The new instance fails to start | It is created once more, while requests go to the old instance; if it fails again, the restart is counted as a failed one with the reason `successor_failed` instead of a finished one, requests go to the old instance until the 5-second timeout, and the bot is removed after the old instance is closed and is created again on its next request. The new instance doesn't save or confirm its update state beyond the cut state, until its Client is authorized (the common PTS and QTS, PTS of channels and the date; review of round 3, L1: before, it saved PTS of a channel, so its second attempt, which opens the same database, lost the posts, which only the failed attempt got by its `getChannelDifference`; continuation-test W30), and copies the pushes, which it receives, to the relay until then, so its second attempt starts from the cut state too and takes these copies (report RC2, 4.8, rows 5 and 6). After the second failure the old instance takes over the copies, which the failed attempts published, handles them, for example a callback query, which only the failed attempts received, and is closed with its network off, so that the Telegram server keeps what it would receive after its close started for the sessions, which the next instance of the bot continues (`continuation_test.py successor_takeover`, continuation-test R9b). The old instance doesn't save its update state after the commit, so the bot, which is created again, works from the database copied at the cut and receives again the messages and posts of channels, which the old instance delivered after the cut, from its `getDifference`: duplicates of this emergency path, as before RC2 (report RC2, 4.8, row 7; `continuation_test.py successor_failure`). An update without a sequence in a container, which the old instance holds in a gap of seq at its close, is lost then; no other loss is known of this path. If the new instance fails after the old one was already closed, which happens when it isn't authorized and is kept open like any bot, which failed its authorization (up to 1800 seconds, for example after `401` or `429` from Telegram), the failure is counted after this one attempt: the new instance isn't created again, and the bot is removed at once and is created again on its next request |
| `close`, `logOut` or a lost authorization after the switch | They go to the new instance at once; when it is closed, the old instance is closed too, and its remaining requests fail |
| The server is killed | After a start the bot works from the slot of the pointer: before the commit it is the old database, after it the copy; persistent options of TDLib are reset at every start |

### Memory and metrics

During a handover memory of the bot is that of both instances until the old one is closed, which happens when requests
go to the new instance and the old one has no work left, or after 3600 seconds. Meanwhile the memory accounting
attributes the memory of both instances to the bot, and `--tdlib-restart-memory-limit-mib` doesn't restart any bot,
because resident memory falls only when the old instance is closed; `tgbotapi_tdlib_retired_instances` shows the number
of old instances, which aren't closed yet, and `tgbotapi_bot_retired_instance_age_seconds` the time since the switch
of each of them ([METRICS.md](METRICS.md)). The bot memory limit `--tdlib-restart-bot-memory-limit-mib` isn't paused,
but a bot is handed over again only after its old instance is closed.

With glibc resident memory falls only partially, when the old instance is closed, because of heap fragmentation (see
[Limitations](#limitations)), so use `--malloc-trim` together with `--tdlib-restart-hot-handover`; it calls
`malloc_trim(0)` 10 seconds after an old instance is closed (`ClientManager::hangup_shared`). Otherwise the rest of the
freed memory is only reused, and `--tdlib-restart-memory-limit-mib`, which compares resident memory with the limit
(`ClientManager::check_restarts`), can restart more bots than needed.

The metrics of a bot count each handover once: in `tgbotapi_bot_tdlib_restarts_total` when the new instance is
authorized, or in `tgbotapi_bot_tdlib_failed_restarts_total` with the reason `successor_failed` if it fails to start
twice, or once if the old instance was already closed (the new instance is then not created again and the bot is removed
at once). A handover, which is cancelled before the switch, is counted with the reason of the cancel: `cut`, `network`,
`webhook_changed`, `closing`, `hot_options`, `drain_timeout` if the main session `#0` didn't finish its queries or the
webhook didn't answer the updates being sent in `--tdlib-restart-drain-timeout-seconds`, or `not_restartable`.
`tgbotapi_bot_handover_key_steps_total` counts the results of step 1 of the phases: `prepared`, `timeout`, `error`, `skipped` for `session_count` 0, 1 or unknown, and
`disabled` only with a test hook. The server-level counters `tgbotapi_tdlib_restarts_total` and
`tgbotapi_tdlib_failed_restarts_total`, which has the same label `reason` and exports every reason, also keep the
restarts of bots, which were removed with their metrics, for example a restart cancelled by `close` or a new instance,
which failed to start.

The old instance handles new and edited messages of private chats and basic groups after the commit, like those of
supergroups and channels, and the deduplication delivers each of them once. Until v10.3.2 it dropped them, because the
new instance was assumed to receive every update after the cut, but Telegram had delivered some of them only to the
main sessions of the old instance (see Switch): a production server of v10.3.2 with a bot with `session_count` 20,
whose old instance kept 19 main sessions and the new one 1, missed 886 messages in 11 hours, 97% of them during an
overlap, and 587 of them were dropped by the old instance (the owner's logs, not in the repository). Most of the
others (276) were held by the old instance and skipped after its own `getDifference`; such messages are delivered by
`td-patches/0005-deliver-skipped-messages.patch` (see TDLib patches; checked offline by the wire test of `handover/`,
not yet in production). Whether every message reaches the bot is checked
for every handover by the detector of missing messages: `tgbotapi_missing_messages_total{phase="restart"}` counts the
messages missing across the cut, and `phase="overlap"` the messages missing while the old instance is alive and in the
60 seconds after it was closed; `cause="retired_drop"`, a message, which only the old instance received and dropped,
is expected to be 0 now. `tgbotapi_repeated_messages_total{phase="overlap"}` counts the messages, which both instances
received ([METRICS.md](METRICS.md#missing-messages)).

### TDLib patches

`td-patches/0003-hot-handover-sessions.patch` limits the main sessions of the instances, retires the old instance,
changes the number of main sessions without breaking queries in flight and keeps the main session `#0` without new
queries from the preparation (`xfirst_main_session`); `td-patches/0004-successor-temp-key.patch`
prepares the temporary key of the new instance. See [td-patches/README.md](td-patches/README.md). The server sets their
options at every start of an instance, also without `--tdlib-restart-hot-handover`, because TDLib saves options in its
database. `td-patches/0005-deliver-skipped-messages.patch` has no options: TDLib of a bot delivers a new message of a
private chat or a basic group, which it skipped, because the answer of `updates.getDifference` moved the PTS past its
update without the message, if TDLib knows the users and chats of the update; during the overlap both instances fill
gaps in the updates, which the Telegram server splits between their main sessions, with `getDifference`. It decides a
skipped message, an edit and, for bots, a message of a channel by the identity of the message: it delivers it, unless the
instance sent the message, or this or a newer version of it, as an update; only at a cold start an update with a PTS up
to the PTS of the start, or an old update of a channel made before the start, is old; the next instance of a hot
handover also postpones the updates received during its first `getDifference` instead of dropping them. It relies on
TDLib keeping messages in memory for `--message-unload-delay-seconds`, at least 60 seconds, and doesn't deliver a
message sent at least half of it ago. It logs the outcome of every such update: the warnings `Deliver skipped
updateNewMessage ...: added`, `Can't deliver skipped updateNewMessage ...: it has unknown users or chats` and `Don't
deliver skipped updateNewMessage ...: it is deleted` or `...: it is too old, ...`, and the counts of the frequent
outcomes at most every 10 seconds. TDLib doesn't apply a chain of updates, which repeats an update and misses another
one, which would give the bot a message twice and lose another one; it logs the warning `Refuse to apply <n> updates
with PTS from <a> to <b> in <function>, which repeat <n> PTS: ... and miss <n> PTS: ...; fill the gap with
getDifference` and fills the gap with `getDifference`. The update in the answer to the repair of a missing PTS is
processed under its own PTS, which the server returns with it, also if the answer comes late, because it can be the only
copy; if it is a later update, TDLib logs `Receive in the answer to the repair of PTS <PTS> the update with PTS <PTS>:
...`. v10.3.5 and v10.3.6 rejected such answers (`Reject repair of PTS ...`) and lost their messages. A request, which
sends a message, ends with the answer of Telegram to the repeated query: if Telegram created the message, but answered
the first query with an error, for example 500 `POSTPONED_TIMEOUT`, TDLib repeats the query, and dropped its answer,
which has `pts_count` 0, in some orders of the surrounding updates, so that the request wasn't answered until the next
`getDifference`, up to 70 minutes in production, or at all (until v10.3.8, a defect of vanilla TDLib). Every such answer,
which ends a send, is logged as `Confirm the send of server message <id> in a <private chat|basic group|supergroup|channel>
by a repeated answer with pts_count 0, PTS <PTS>, current PTS <PTS>, from <source>`; the line needs no action. The old
instance of a hot handover logs
the updates, which it loses at its close, without their content: `Drop pushed <kind> of <n>: ... after close from
session with auth key <id>` for a push after `Td::clear` and `Drop held updates at close with current PTS <PTS>: ...`
for updates held in a gap ([td-patches/README.md](td-patches/README.md)). With the option `xcontinue_main_sessions`
`td-patches/0008-continue-main-sessions.patch` makes the new instance continue the main sessions of the old one with
their `session_id`, so that it receives what the Telegram server kept for them (`Hand over session_id ...` in the old
instance, `Continue session_id ...` in the new one; the main session `#0` is released at the cut by
`xrelease_first_main_session`, the others when the old instance closes; see [Session continuation](#session-continuation)); and TDLib logs a line about each main
session, which closes with its instance or fails, with the counters of its updates: `Close <new|continued> main
session_id <id> ...: received <n> updates, ...`. `td-patches/0009-shared-log-tag.patch` keeps TDLib from changing the log
tag of a context, which actors of other threads share, so that every line has the tag of its instance (below).

### Session continuation

With `--tdlib-restart-hot-handover` the new instance of a hot handover continues the main sessions of the old one, when
the old one is closed: the server sets the option `xcontinue_main_sessions` of
`td-patches/0008-continue-main-sessions.patch` at every start of an instance. The Telegram server keeps the updates of a
session (a temporary key and a `session_id`), which the client didn't acknowledge, and those it couldn't send yet, and
sends them only in that session, also on a new connection ("Under no circumstances can a message meant for one session
be sent into a different session", https://core.telegram.org/mtproto/description). Without continuation the new
instance opened new sessions, so these updates were lost: callback, inline, shipping and pre-checkout queries for good,
messages, when `getDifference` didn't return them. With it, when the old instance closes, each of its main sessions with
a temporary key hands its state over in the process (the temporary key, `session_id`, `seq_no`, the last `msg_id`, the
server time difference and salts), after both of its connections are closed, and the new instance continues it, when it
grows to all its main sessions, so the server sends the kept updates to the new instance. The main session `#0` of the
old instance is released at the cut, before the new instance is created, and the new `#0` continues it at its start
(report RC2, step 2). A handed over session stays in the table of the process until it is continued, not for a fixed
time; so a second attempt to create the new instance, after the first one failed, continues what the failed one handed
back at its close, and if the new instance failed twice, the old instance takes its `#0` back until it is closed. A
session, which no main session of the instance is going to continue anymore, because it has fewer of them, leaves the
table (`Drop handed over session_id <id> of temp auth key <id>, which no main session is going to continue`), and a
session of a bot, which has no instance anymore, when its temporary key expires.

The Telegram server keeps a session and assigns updates to it, whether a client reads it or not, until TDLib tells it
to drop the temporary key (`auth.dropTempAuthKeys` with the list of the keys to keep, `Start auth_dropTempAuthKeys
except keys <ids>`). TDLib renews the temporary key of every main session once in 23-24 hours, 2 minutes before it
expires (`Update auth key in session_id <id> to <id>`, for a continued session followed by `Continued session_id <id>
was created anew by the server ...`), and must drop the former key then. The release v10.3.6 kept the former key of a
continued session in this list, so in the 2 minutes after each renewal, about once an hour for a bot with 19 main
sessions, a part of the updates was lost: 28 message identifiers in 13 renewals of a production bot. Since v10.3.7 the
list has exactly the keys, which the main sessions of the bot use now or which the new instance is still going to
continue, also when a key is renewed during a hot handover
([VERIFICATION.md](VERIFICATION.md#the-renewal-of-the-temporary-keys)). As in every TDLib, an update, which the server
assigns to the former session in the 0.1 seconds between the renewal and this request, can be lost.

Telegram sends an update again on every new connection of its session, until TDLib acknowledges it, and at the cut the
old instance opens all its connections anew. In production some of these updates were 15 to 50 minutes old. A session
remembers the last 1000 to 2000 updates, which it received, so whether an older one is new, isn't known, and vanilla
TDLib fails the session then (`Receive too old update ...`). Until v10.3.8 the old instance opened another session
instead, whose queries, as all of a retired instance, are wrapped in `invokeWithoutUpdates`, so Telegram went on
sending the updates to the failed session, where nobody read them: messages came back only by repairs of missing PTS, and
callback queries not at all (one confirmed loss of a message in 27 hot handovers of v10.3.7). Now a main session, which
can be continued, acknowledges such an update at once, so that Telegram doesn't send it again, skips it, handles the
rest of its packet and goes on; every one is logged (`Skip too old pushed <update> created at <date> ...`) and counted in
the line about the close of the session. An old packet still fails the session, as the protection against replayed
packets requires, and so does an old update in every other session: for files, without session continuation, of a user
([VERIFICATION.md](VERIFICATION.md#old-updates-which-telegram-sends-again)).

The new instance keeps the update state, which it loaded, as the cut state: it neither saves it nor confirms QTS beyond
it, until its Client is authorized (`Keep the saved update state with PTS <PTS> and QTS <QTS> until the instance is
authorized`), and until then it copies its own pushes to the relay too; the journal of the relay is kept, also after
the close of the old instance, while a second attempt of the new instance can come: until the server tells the new
instance, that it creates no other one, because it is the second attempt or the old instance was closed (the option
`xsuccessor_last_attempt`; TDLib logs `No other next instance of the bot is created, if this one fails: ...`), so a
failure of the new instance just after the close of the old one, before the server handled that close, leaves the
journal to the second attempt too. A second attempt therefore starts
from the cut state and gets again from `getDifference` and from the journal everything, which the failed attempt
received, but whose Client never delivered it (report RC2, 4.8 rows 5 and 6). At its authorization the new instance
saves its state and stops copying its own pushes, and the journal is erased (`Save the update state with PTS <PTS> and
QTS <QTS>: the instance is authorized`, `Stop copying the own pushes and erase the journal of the relay of updates of
the bot: the instance is authorized`); copies of the old instance reach it then at once. Session continuation applies to bots with
`session_count` 2 or more, whose main sessions use temporary keys.

The old instance copies every push, which its sessions parse from Preparing until they are closed, to the new instance
in the process (the relay of `td-patches/0008`, see Phases), so an update, which the old instance received, but didn't
handle, because it was closing, isn't lost: the continued session drops its repeat by its `msg_id`, and the copy
reaches the new instance. The new instance receives again the updates, which the old instance received, but didn't
acknowledge before it closed, about the last second of them (est.: TDLib sends acknowledgements with its pings and
queries, `td/td/mtproto/SessionConnection.cpp`), and the copies of what the old instance received during the overlap.
Messages and other updates with PTS or QTS are
skipped by TDLib or by the deduplication of messages; updates without a sequence are skipped by the server by the
identifiers of what it queued for any instance of the bot in the last 120 seconds: the queries (at most 4096), the state
of the last update of each poll (at most 4096 poll updates); from the start of a hot handover until the old instance is
closed nothing of them is forgotten, and what was remembered then is kept until 120 seconds after the close, so that a
relay copy, which the new instance handles after a long pause, isn't delivered again; a safety net bounds the memory
of a long overlap: at most 65536 queries, poll updates and message versions each are remembered, and forgetting one
more is a failure, which is logged at once (`Failure of the duplicate guard of the hot handover: 65536 <what> are
remembered, ...`) and with its count at the end of the handover; and, for chosen inline results,
stopped drafts and custom events, which have no identifier, the copies of the other instance until 60 seconds after the
old instance was closed
([METRICS.md](METRICS.md#repeated-queries)). An answer to a query of the old instance, which the server sends again in a
continued session, is acknowledged and dropped by TDLib.

A session never has two live connections at once, which the Telegram server would answer with `AUTH_KEY_DUPLICATED`,
invalidating the key: the old instance hands a session over only after its connections are closed, by the `Session`,
which is destroyed right after it, the table gives the session to one `Session` only, and the new instance grows only
after the old instance was closed. The offline test `continuation-test` of `handover/` checks it with a fake DC, which
records any second live connection of a session, also against mutations of the order ([VERIFICATION.md](VERIFICATION.md)).

`--tdlib-restart-no-session-continuation` (`TELEGRAM_TDLIB_RESTART_NO_SESSION_CONTINUATION=true` in the Docker image)
turns it off: the server resets the option at every start, the new instance opens new sessions, and the old instance is
closed with its network on, as before.

### Log messages

Every line, which the `Client` of a bot or its TDLib instance writes, has the log tag `[#<bot id>.<n>]` after the
location in the source, where `<n>` is the number of the TDLib instance of the bot: 1 for the first instance since the
bot was added to the server, at its first request after the start of the server or after `close` or `logOut`, and 1
more for each next instance, of a usual restart or of a hot handover (`BotMetrics::add_instance`). So the lines of the
old and the new instance of a hot handover can be told apart, those of TDLib included, for example `[#123456789.3]`
and `[#123456789.4]`. Before `td-patches/0009-shared-log-tag.patch` TDLib emptied the tag of an instance for a moment,
before it created an auth key, so that a line, which another thread wrote at that moment, had no tag or a torn one,
for example `[#\0087968824.2]`, and moved a tag of 16 or more characters to a new buffer, while other threads read the
old one (v10.3.4; `log-tag-test`). Lines of the `ClientManager`, which name the bot in the text as `bot <id>`, have no tag. Servers
without the numbers wrote `[#<bot id>]`; `handover/server_test.py` reads both.

With the verbosity level 2 (WARNING), in the order of a handover:

```
Start graceful restart of TDLib instance of bot <id> with uptime <seconds> because of <reason>
Skip temporary key for the next TDLib instance of bot <id>: <session_count is <0|1|unknown>|the next instance continues the first main session>
Prepared temporary key for the next TDLib instance of bot <id> in <seconds> seconds
Failed to prepare temporary key for the next TDLib instance of bot <id> in <seconds> seconds: <timeout|disabled|error>
Wait for the queries of the first main session of bot <id>; updates are delivered meanwhile; active requests: <none|<method> <count>, ...>
The first main session of bot <id> has no queries in flight after <seconds> seconds
Start graceful restart of TDLib instance after <N> updates received in <seconds> seconds
Hand over bot <id> to a new TDLib instance: cut in <seconds> seconds, copied <bytes> bytes of the database
Handed over bot <id> to a new TDLib instance for restart in <seconds> seconds; have <N> delayed queries
Delayed getUpdates of bot <id> for <seconds> seconds until the new TDLib instance was authorized; delayed <N> requests
Route requests of bot <id> to the new TDLib instance <seconds> seconds after the switch: <connected|timeout>
Failed to check the relay of updates of retired TDLib instance of bot <id>: <error>
Keep retired TDLib instance of bot <id>: The journal of the relay of updates is full, and the next instance isn't authorized
The next instance of bot <id> was authorized or failed twice: retired TDLib instance can be closed
Failed to disable network of the old TDLib instance of bot <id> after the new one failed twice: <error>
Close retired TDLib instance of bot <id> after <seconds> seconds[, because of the lifetime limit]: <d> updates dropped[ (<type> <count>, ...)], <f> forwarded, <k> duplicates skipped
Dropped <n> received messages[ (<message_id>, ...)] and <m> callback queries of bot <id> while closing
Previous TDLib instance of bot <id> was closed
```

The lines from `Failed to check the relay` to `Dropped` are written by the old instance, with its tag; `Failed to
check the relay` only with session continuation, if TDLib refused the last request of the clean point; the instance is
closed then, as without session continuation. After a second failure of the new instance the old instance asks TDLib
to take over the copies of the failed attempts (`Take <n> copies of the pushes of the failed next instance from the
relay of updates of the bot and stop the relay`) and disables its network before its close; `Failed to disable network
of the old TDLib instance` reports an error of that request, and the instance is closed anyway. TDLib logs the relay of pushes (`td-patches/0008`): `Relay updates of the bot; wait for <n> relay
markers`, `Reach the clean point of the relay of updates of the bot after <n> relay markers; it waited for <what>`
(what held the clean point: `relay markers`, `a PTS gap`, `postponed PTS updates`, `postponed updates`, `a seq gap`, `a
QTS gap`, `held updates of channels`, `a running getDifference`, or `nothing`), at once, when the journal of the relay
didn't keep a copy, `The journal of the relay of updates of the bot is full: <n> copies of at most <n>, <n> bytes of at
most <n>; later copies aren't kept for a second attempt of the next instance`, in an instance, whose `getDifference`
from the QTS of the cut state brought again updates with QTS, which it applied before, `Skip <n> updates with QTS up to
<QTS>, which the instance applied before, from getDifference #<n> with QTS <QTS>; the QTS of the instance is <QTS>`
(the old instance after the cut, the new one until its authorization; without it the bot would receive such an update
once more), in the new instance `Subscribe to the relay of updates of the bot:
take <n> copies` and `Stop the relay of updates of the bot: <n> copies published, <n> sent to the next instance at once,
<n> taken from the journal, <n> not kept in the full journal, at most <n> in the journal`, and in every instance, which
published copies, at its close `Close the relay of updates of the instance: <n> copies of its pushes published, <n> of
them after its close started; the relay has ...` with the counters of the relay (report RC2, 7.4). Every
`getDifference` of TDLib is numbered: `Run getDifference #<n> from <source> with PTS <PTS>, QTS <QTS>` and `Receive the
result of getDifference #<n>: <kind>` with the numbers of its updates and its state, and a repair of one PTS logs
`Receive the result of the repair #<n> of PTS <PTS>: <kind>; the current PTS is <PTS>[ and getDifference runs]` (at most
10 lines a second), and the update state, which
an instance receives, as `Receive the update state with PTS <PTS>, QTS <QTS> from <source>`; the lines name no content.
`Dropped` counts the
messages and callback queries, which the instance received, but dropped, because it was closing, with at most 5
numbers of the messages ([METRICS.md](METRICS.md#missing-messages)); it is logged by every instance, also of an
ordinary restart, and only if anything was dropped. With session continuation the old instance logs the warnings `Hand
over session_id <id> of temp auth key <id> for main DC<n> with seq_no <n>` and the new one `Continue session_id <id> of
temp auth key <id> for main DC<n> handed over <t> seconds ago with seq_no <n>` ([td-patches/README.md](td-patches/README.md));
updates without a sequence, which the new instance receives again, are logged as `Skip repeated <type> <id> of bot
<id>, received again by instance <n>` ([METRICS.md](METRICS.md#repeated-queries)).

`<id>` has the suffix `_test` for bots of the test DC. `Skip temporary key` replaces `Prepared temporary key` and
`Failed to prepare temporary key` for a bot with `session_count` 0 or 1, whose instances use its permanent key, and if
`session_count` isn't known in 5 seconds. With session continuation `Wait for the queries` and `has no queries in
flight` are the start and the end of the wait for the main session `#0`, during which nothing is delayed; the active
requests of the bot are listed by method without parameters, because the queries of `#0` belong to some of them, or
TDLib sent them itself. `Start graceful restart ... after` is the start of the pause, from which `getUpdates` is
delayed, and `Delayed getUpdates` is its end: the time between them and the number of the requests, which came
meanwhile (0 for a bot with a webhook). `Route requests` says whether the new instance was connected,
which includes that it received its first update for the bot, or the 5-second timeout expired; it isn't logged if the
new instance is closed before, for example by `close`. The numbers of `Close retired` count the updates of this
handover only: `<d>` the updates of the QTS sequence, which the old instance dropped after the commit, with their
counts by TDLib type in the order of the names, for example `3 updates dropped (updateChatMember 2, updatePollAnswer
1)`; `<f>` the updates, which it added to the update queue after the commit; `<k>` the messages and poll updates, which
an instance skipped, because the other one had delivered them. A cancelled handover logs
`Cancel graceful restart of TDLib instance: <reason>` with one of the reasons `the cut wasn't finished in time`,
`failed to retire TDLib instance: ...`, `failed to release the first main session: ...`, `failed to save the database:
...`, `failed to copy the database: ...` and `failed to switch the database: ...`, and then `Failed to restart TDLib
instance of bot <id>: <message> (reason cut)`; a preparation, which ends at its deadline, because the main session `#0` didn't
finish its queries, logs the reason `the first main session didn't finish its queries in time` and `(reason
drain_timeout)`; with session continuation a restart, whose first step didn't get `session_count` in 5 seconds, logs
the reason `session_count wasn't received` and `(reason other)`. TDLib logs `Send no new queries to the first main session` in Preparing,
`Release the first main session` and `Hand over session_id ... released by the running instance` at the cut, and `Send
queries to the first main session again` after a cancel.
A cancel, which comes during the copy of the database, for example by the server shutdown, is made after the copy with
its own reason, for example `closing`; if the copy failed meanwhile, its error is logged as
`Failed to copy the database during a deferred cancel of the restart of bot <id>: failed to copy the database: ...`.
A restart, which is cancelled because an option of the TDLib patches wasn't set at the start of the instance, logs
these two lines with the reason `options of hot handovers weren't set at the start of the TDLib instance`, the second
one with `(reason hot_options)`; the instance logged `Failed to set an option of hot handovers: <error>` at its start.
If the new instance is closed while the old one is still open, the server logs
`Close the old TDLib instance of bot <id>, because the new one was closed`; if the new instance fails to start twice,
it logs `Create the new TDLib instance of bot <id> again` after the first failure and
`Failed to restart TDLib instance of bot <id>: the new TDLib instance failed to start (reason successor_failed)` after
the second one, or after the first one if the old instance was already closed; then the old instance takes its main
session `#0` back: `Send queries to the first main session of the old TDLib instance of bot <id> again, because the new
TDLib instance failed to start`.

Lines, which must never appear, because they mean that the bot loses or may lose its authorization or updates:
`AUTH_KEY_`, `Logging out`, `Destroy auth key`, `Invalidate main key`, `Truncate`, `CRC`,
`from on updates_differenceTooLong`, `from updatePtsChanged`, `PTS changes from` and `PTS decreases from`.

Lines, which mean that updates were or may have been lost, and should be rare; the identifiers in them lead to the
other lines about the same update ([docs/hot-handover/README.md](docs/hot-handover/README.md), "Reading a missing
message"):

| Line | Meaning |
|---|---|
| `Dropped <n> received messages (<id>, ...) and <m> callback queries of bot <id> while closing` | The closing instance dropped these messages and callback queries, which it had received; a message, which no other instance delivered, is counted by `tgbotapi_missing_messages_total` |
| `Drop pushed <kind> ... after close` (td-patch 0005) | A push, which TDLib received after the close started, was dropped. With session continuation the relay copied it to the new instance in the same step, in which the session parsed it (`Close the relay of updates of the instance: ..., <n> of them after its close started`), and the new instance delivers it. Without the relay an update without a sequence (a callback, inline, shipping or pre-checkout query, `updateBotWebhookJSON...`) in it is lost; a message or another update with PTS or QTS is received again only if the `getDifference` of the next instance returns it |
| `<n> more pushes dropped after close by TDLib instances of this thread weren't logged` (td-patch 0005) | More such pushes, which the limit of 20 lines a second didn't log |
| `Drop the result of updates.getDifference after close` (td-patch 0005) | The updates of this `getDifference` are received again by the next instance |
| `Drop held updates at close ...` (td-patch 0005) | A loss of each listed message, unless another instance has it. With session continuation the relay copied every push, which the old instance received, to the new instance, which delivers the held messages from the copies; look them up by their numbers in the lines of the new instance. Without the relay only the `getDifference` of the next instance can return them, which isn't guaranteed: the analysis of v10.3.5 (report RC2, 3.4 and 5.6) refuted the earlier statement "alone not a loss" |
| `Skip too old pushed <kind> of <n>: <update> created at <date>, <t> seconds ago, from main session with auth key <id>` (td-patch 0008) | Telegram sent an update again, which is older than all updates, which the session remembers; it was acknowledged and skipped. Whether the bot received it, when it came first, isn't known (at least 2 of the 6 of production were repeats). If it never came before, it is lost: a query for good, a message, unless `getDifference` returned it. The line has the type and the PTS of the update, but not its content; at most 20 lines a second (`; <n> earlier skipped pushes weren't logged`), and `<n> too old` in the line `Close ... main session_id` counts all of them |
| `Session failed: <reason>` (TDLib) | TDLib opens another session. What Telegram sends to the failed one meanwhile is lost, as by vanilla TDLib; if it happens in the old instance after the cut, all updates of its key until the close of the instance. Since the release after v10.3.8 an old update isn't a reason anymore |
| `Continued session_id <id> was created anew by the server ...` (td-patch 0008) | The server forgot the session with what it kept for it: its updates without a sequence are lost; messages come with `getDifference` |
| `Don't continue session_id <id> ...` and `Give up continued session_id <id> ...` (td-patch 0008) | The session isn't continued or is given up, so what the server kept for it is lost, as without continuation. A session is given up only after Telegram refused its messages 3 times (`bad_msg_notification`, for example `SeqNo is too low`) without an answer to a query between them, never because of closed connections (up to v10.3.8 after 3 of them within 60 seconds) |
| `Close retired TDLib instance of bot <id> ..., because of the lifetime limit` | The old instance was closed with unhandled work, a failure; what it dropped is logged by `Dropped ... while closing`; the pushes it received were copied, but an update from the result of its own request, which TDLib held, can be lost (report RC2, K5) |
| `Failure of the duplicate guard of the hot handover: 65536 <what> are remembered, ...` and `The duplicate guard of the hot handover forgot <n> remembered updates at the limit ...` | A long overlap reached the safety net of memory of the duplicate guard: the oldest queries, poll updates or message versions (`<what>`) were forgotten, and a late copy of a forgotten one can be delivered again, a duplicate |
| `The journal of the relay of updates of the bot is full: ...` and `Stop the relay of updates of the bot: ..., <n> not kept in the full journal, ...` (td-patch 0008) | The journal of the relay was full (100000 copies or 64 MiB of their bytes; it keeps exact copies, so its memory is bounded), a failure (report RC2, 4.8 row 8). Before the commit the release of `#0` fails, and the handover is cancelled (`failed to release the first main session: The journal of the relay of updates is full`). After the commit the journal is broken, until the new instance is authorized or the old one takes it over: the check of the old instance before its close fails with the error 409, and the server keeps it (`Keep retired TDLib instance of bot <id>: The journal of the relay of updates is full, and the next instance isn't authorized`, then `The next instance of bot <id> was authorized or failed twice: retired TDLib instance can be closed`), at the latest until its lifetime; so a push, which it receives during its close, reaches the authorized new instance at once, and every copy, which the journal didn't keep, is of a push, which the old instance handled itself. A residue: if the new instance fails before its authorization, while the journal is full, its second attempt can miss a copy of a push, which the failed attempt received on its own sessions; the journal keeps copies only until the new instance is authorized |

### Limits

* A bot with `session_count` 0 or 1 has 2 main sessions during a handover, one more than Telegram allows it; see
  "When it applies".
* The deduplication compares a message by its chat, identifier, edit date and type of content, so the copies of the
  two instances match only if both received the message in the same state, and `getDifference` returns a message as it
  is now. During the overlap a message of a supergroup or a channel, which is edited before the second instance
  receives it, can be delivered twice as `message`, the second time with the edit, without the `edited_message` of the
  edit. A message of a private chat or a basic group is delivered as `message` once (`already_queued`), and its edit as
  `edited_message` by the instance, which receives the update of the edit; if only the second instance received the
  message after the edit, and the first one is closed before it receives the edit, the edit isn't delivered. Of two
  edits of a message with the same type of content in the same second, the second one can be delivered twice or not at
  all. This applies to messages of all chats, since the old instance delivers messages of private chats and basic groups
  too (est. rare: the edit must come within about a second after the message is pushed to one instance).
* If the bot edits its own message twice in the same second, the answer to the second request can have the former text,
  although Telegram has the new one: a `getDifference` went over the update of the second edit, which TDLib held in a gap,
  and TDLib can't tell the two edits by their date. The same happens without restarts, in vanilla TDLib with every edit,
  which a `getDifference` goes over in this way ([VERIFICATION.md](VERIFICATION.md#the-whole-server-as-in-production)).
* Without session continuation, that is for a bot with `session_count` 0 or 1, whose sessions use no temporary keys,
  or with `--tdlib-restart-no-session-continuation`, the behaviour of v10.3.4 stays: updates without a sequence
  (callback, inline, shipping and pre-checkout queries, custom events and queries), which Telegram pushed to a main
  session of the old instance shortly before it closed, and which the old instance didn't receive or acknowledge, are
  lost, and so are messages among them, which the `getDifference` of the new instance doesn't return (report RC2, 5.6).
  With session continuation nothing parked in a session of the old instance is lost, unless Telegram allows the bot
  fewer main sessions since then or the continuation fails
  (`Continued session_id <id> was created anew by the server`, `Don't continue session_id`, `Give up continued
  session_id`; see the table above).
* A continued session, whose messages Telegram refuses 3 times without an answer to a query between them, is given up
  (`Give up continued session_id`). What Telegram kept for it is lost, and in the old instance of the next handover also
  what Telegram sends to it until the close. It was never seen in the logs of v10.3.5 to v10.3.7. Closed connections
  don't give a session up, as up to v10.3.8
  ([VERIFICATION.md](VERIFICATION.md#closed-connections-of-a-continued-session)).
* A stop or a crash of the server and `close` between the commit and the close of the old instance can repeat messages of
  about the last second after the next start: the old instance delivered them, the new one hadn't applied them yet, so it
  saved an older PTS, and the memory of the deduplication is lost with the process. In a test with 36 messages a second
  20 stops at a random moment within 1.5 seconds after the commit repeated 93 messages, and 20 stops without a handover
  none; a crash repeats messages without a handover, too.
* As in vanilla TDLib, what Telegram queued for a session, whose connection is closed, is lost, if the session replaces
  its temporary key before its next connection: messages come by `getDifference`, callback queries don't.
* An update without an identifier (a chosen inline result, a poll state, a custom event), which the Telegram server
  routes to two sessions, can be delivered twice or, if both copies also go through the relay, three times: the
  deduplication skips the copy of the other instance once, and a repeat of the same content can't be told from a new
  update. The same happens without hot handovers, when the server routes such an update in a pack without a seq to two
  sessions of one instance (report RC2, 5.3 and K3 of the exhaustive model; the owner kept this behaviour). In a
  container with a seq the seq tells the copy: every instance handles a container once, whatever session it comes from
  (I6, P8), so such an update can be delivered twice only if the old instance received one of its copies before the
  handover began. Updates with an identifier are delivered once.
* The answer of `getDifference` has the seq of the server, but not the updates without a sequence, for example callback
  queries, so it passes a container with a seq, which is on its way in another session: the container comes with an old
  seq, and vanilla TDLib drops it. In a hot handover it is processed once, because TDLib remembers, which seqs a
  `getDifference` passed without their containers (td-patch 0008, `td/telegram/PassedSeqRanges.h`; `Process <n>
  updates without a sequence of a container with seq <a>-<b>, which a getDifference passed, but current seq <c>, from
  <source>`): in the old instance from the start of the relay, in the new one from its start, on every session, also on
  one, which continues nothing, because the session of the old instance failed at its close or the server refused the
  continued one (review of round 3, F4), until a `getDifference`, which started after the last session was continued or
  replaced and the relay was stopped, ended (`Drop the containers with an old seq above <seq> as usual`). In normal work
  TDLib isn't changed, so there a callback query in such a container can still be lost, as by vanilla TDLib (the losses
  `@gap` of the exhaustive model). It is rare: at least 97 of 100 callback queries of a production bot came without a
  seq, and a `getDifference` can't pass those (its seq grew by 2 095, while it received 93 328 callback queries, logs of
  10.5 hours of 2026-12-19; est.: one query in a container). In 48 hours of the logs of v10.3.4-v10.3.7 TDLib filled 37
  gaps of the seq by a `getDifference`, about 18 a day, each of exactly 101 numbers: the seq of Telegram jumps, and the
  update without a sequence, which comes with the new number, waits for the missing ones, until the `getDifference`
  passes it. Of the 10 of v10.3.6 3 came in a hot handover and were delivered, 7 were dropped; their type isn't logged.
  Old updates, which Telegram sends again, neither cause nor prevent it
  ([VERIFICATION.md](VERIFICATION.md#old-updates-which-telegram-sends-again)). The same rule in normal work is a
  deferred option ([test/handover/model/README.md](test/handover/model/README.md), "The race in normal work").
* An update, which Telegram never sent before and sends for the first time, when it is older than the last 1000 to 2000
  updates of the session, is skipped and logged (`Skip too old pushed ...`, [Session continuation](#session-continuation)),
  because TDLib can't tell it from one, which the bot received. v10.3.8 and vanilla TDLib lose it too, together with the
  updates after it. Whether Telegram ever does this, isn't known: at least 2 of the 6 old updates of the production logs
  were repeats.
* During the overlap the new instance can deliver the `edited_message` of a message, before the old instance delivers
  the message itself as `message`, if the edit reaches the new instance first (K1 of the exhaustive model; v10.3.5
  behaves the same, and delivering only through the new instance after the commit doesn't remove it, test/handover/model).
* An old instance, which never becomes idle, is closed by its lifetime, a logged failure (`because of the lifetime
  limit`): every push, which it received, was copied to the new instance, but an update, which only the result of one of
  its own requests carried and TDLib still held, can be lost (K5 of the model).
* Chat member updates, poll answers, join requests, reactions and the other updates of the QTS sequence, which
  Telegram pushes to a session of the old instance, aren't lost: the new instance receives them with its next
  `getDifference`. During the overlap that is within about a second (est.), but an update pushed shortly before the old
  instance is closed waits until the new instance receives its next update of that sequence or checks for updates
  periodically, which can take minutes for a quiet bot.
* During the overlap each instance delivers the messages, which it receives first, so messages of a chat can be
  delivered out of order, by up to about 1 second (est.: both instances fill gaps in the updates with `getDifference`
  about once a second).
* If the bot sends the first message to a supergroup or channel, which TDLib didn't know, while a hot handover runs, only
  the old instance learns the PTS of the chat. The new one takes it from the first update, which it receives there, as
  TDLib always does with an unknown channel, so if the first two messages of the chat come in the wrong order, the bot
  gets them so; none is lost, because td-patch 0005 delivers the earlier one after the later one.
* The deduplication keeps a key of every message, which only one instance delivered during the overlap; the keys of
  the old instance are kept after it is closed, until the new instance delivers the same message or for a day, which
  is about 1-2 thousand keys per handover of a busy bot (est.). The keys of poll states, chosen inline results, stopped
  drafts and custom events of the old instance are kept for 60 seconds after its close, because a later identical
  update of these kinds is a new one.
* Both instances use the files directory of the bot during the drain.
* The table of the handed over sessions (td-patch 0008) is one for the process: it holds one record for every handed over
  main session, until the next instance continues it, or its temporary key expires (23-24 hours), and a second table
  holds the temporary key of every running main session of the bots with session continuation. A close of a main session, a continuation and a sync of the keys of a bot use only the
  records of this bot and the expired ones (td/telegram/net/HandedOverSessions.h), so their time under the mutex of the
  table doesn't depend on the number of the other bots (review of round 3, C1; checked by `relay-test` with 99 980
  records of other bots).
* As in vanilla TDLib, `auth.dropTempAuthKeys` can meet the replacement of a key: if a session replaces its temporary key,
  while the request, which was made before, is on its way, the Telegram server drops the new key, and the session creates
  one more, when it notices that: once in a test after 30 seconds, and the requests, which waited for it, were answered
  only then. If the request itself waited for this session, and the server also drops the key, with which the request came
  (it isn't documented), the session gets new keys again and again, because TDLib sends the same request again in it (est.:
  1 of 100 000 renewals and handovers; the day run shows it with `--day-drop-own-key`,
  [VERIFICATION.md](VERIFICATION.md#a-day-of-a-bot)). The log then has `Update auth key in session_id <id>` for one
  `session_id` every few seconds; the end of the TDLib instance ends it.
* The metrics of restarts count a hot handover as a restart when its new instance is authorized (see
  [Memory and metrics](#memory-and-metrics)); updates, which the old instance doesn't deliver, aren't counted, because
  the new instance delivers them; messages of private chats and basic groups, which no instance delivered, are counted
  by `tgbotapi_missing_messages_total`.

## Limitations

* A bot, which sends requests continuously regardless of updates, for example, a mailing, may not finish its requests
  in `--tdlib-restart-drain-timeout-seconds` seconds. Then the restart is cancelled and retried later. During such an attempt
  only receiving of updates is delayed, not requests.
* If a long request was received right before the second phase, requests of the bot wait for it, but not more than
  `--tdlib-restart-drain-timeout-seconds` seconds since the start of the restart.
* While an instance is being restarted, the bot receives no new updates. They are received after the restart.
* With glibc resident memory may decrease only partially after a restart because of heap fragmentation, but the freed
  memory is reused. `--malloc-trim` returns it to the OS.
* TDLib aborts with `LOG_CHECK(storage_count_ == 0)` in `ObjectPool` at the exit of the process, if thousands of network
  requests are still pending. This happens in the original server too and doesn't depend on restarts.

## Tests

`test/restart/restart_test.py` runs a real server without network access: test bots are marked as authorized in their
databases by `restart-test-fake-auth`, and updates are added to the update queue by `restart-test-fake-updates`.
Every scenario checks that the server exits with the code 0 and logs no errors. The outcomes of restarts are covered by
the scenarios as described in [VERIFICATION.md](VERIFICATION.md#graceful-restarts).

```
cmake --build <build dir> --target telegram-bot-api restart-test-fake-auth restart-test-fake-updates
python3 test/restart/restart_test.py <build dir> [scenario]...
```

`test/restart/hot_handover_test.py` tests hot handovers in the same way with bots, which may open 4 main sessions or 1,
and `restart_test.py --server-arg=--tdlib-restart-hot-handover` runs the scenarios above, except the 3 of waiting for
active requests, as hot handovers of bots with 1 main session; see [VERIFICATION.md](VERIFICATION.md#hot-handovers).

Restarts wait until no TDLib request of the bot is active. Without a patch of TDLib, an instance, which has sent
millions of requests, could never be restarted again; `container-test` checks the patch, see
[VERIFICATION.md](VERIFICATION.md#overflow-of-generations-of-tdcontainer).

`test/restart/repeated_message_test.py` puts the fake DC of `handover/fake_dc.h` (`restart-test-fake-dc`) in front of
the TDLib instances of a test bot, so that they receive pushed updates and the answer to `getDifference` after a
restart offline; it checks the log tags of the instances and the lines and counters of repeated and recovered messages
([METRICS.md](METRICS.md#repeated-and-recovered-messages)):

```
cmake --build <build dir> --target telegram-bot-api restart-test-fake-dc
python3 test/restart/repeated_message_test.py <build dir>
```

`test/restart/continuation_test.py` runs whole hot handovers with session continuation against the same fake DC in its
mode for both instances, with the MTProto session layer of a server; it needs the build of the harness of `handover/`,
whose TDLib trusts the test RSA key of the fake DC ([handover/README.md](handover/README.md)). Its oracle is that every
pushed update reaches `getUpdates` exactly once by its identity: messages of private chats, supergroups and channels,
edits of messages, which the new instance never saw, callback queries, chosen inline results and poll states, pushed at
every boundary of the phases, which the fake DC holds by facts (a held `getDifference` keeps the clean point of the
relay, a held query keeps the main session `#0` busy, a push waits until a session has no connection in the cut or after the close, a held request keeps the old
instance). Its scenarios also cover the delivery by `getUpdates` and by a webhook, while the queries of `#0` are waited for,
requests of the poller at every boundary of the switch, the lifetime of the old instance, the cancel of the wait and of
the cut, `close` and a shutdown during the wait, a refused relay, two failures of the new instance, the rule S of a cold start, answers
of TDLib between the cut and the commit and sent messages in every phase ([VERIFICATION.md](VERIFICATION.md)). `log-tag-test` checks
td-patch 0009 (see Log messages).

`test/handover/order/order_test.py` gives the server every kind of answer and update of TDLib at every step of a hot
handover, with a fake TDLib ([VERIFICATION.md](VERIFICATION.md#the-order-test)). `test/restart/world.py` runs the
unchanged server with two bots under random load, with the faults of the real Telegram server and one hot handover after
another, and checks every answer and every update
([VERIFICATION.md](VERIFICATION.md#the-whole-server-as-in-production)). What a release must pass, is in
[VERIFICATION.md](VERIFICATION.md#before-a-release):

```
cmake --build <build dir> --target telegram-bot-api order-test-server restart-test-world-dc restart-test-world-preload
python3 test/handover/order/order_test.py <build dir>/order-test-server
python3 test/restart/world.py <build dir> --seconds 300 --seeds 1-4 --parallel 4
```

The fake Telegram servers of these tests follow the rules, which were measured in production logs; an unknown rule of the
real server and downloading of files aren't tested, so check restarts on test bots with a real load before using them in
production.

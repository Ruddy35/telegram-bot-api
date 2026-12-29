# Patches of TDLib

The server needs small changes of TDLib sources (`td/`). The submodule `td` points to the original commit of TDLib,
and the patches are applied to it when the build is configured.

| Patch | Changes |
|---|---|
| `0001-memory-object-counts.patch` | Adds the method `getMemoryObjectCounts`, which returns the numbers of files, chats, messages, users, media and other objects in memory of an instance, and allows bots to use `getStorageStatisticsFast`. Needed for the metrics `tgbotapi_bot_tdlib_objects`, `tgbotapi_bot_storage_bytes` and `tgbotapi_bot_storage_files` |
| `0002-container-retired-slots.patch` | Fixes `td::Container`: a slot, which isn't reused anymore because its 32-bit generation overflowed after 16777215 releases, was counted by `size()` and `empty()` and listed by `ids()` and `for_each` forever. Needed for graceful restarts, which wait for `Client::handlers_.empty()`, and for webhook connections, which are opened while `WebhookActor::connections_.size()` is below the needed number |
| `0003-hot-handover-sessions.patch` | Options for hot handovers ([RESTARTS.md](../RESTARTS.md#hot-handover)): `xsingle_main_session` (one main session per DC), `xreserved_main_session_count` (main sessions left to the other instance of the bot; with `xcontinue_main_sessions` of `0008` an instance of a bot with 2 main sessions uses both, because the next instance takes `#0` over instead of opening one more), `xkeep_temp_auth_keys` (no `auth.dropTempAuthKeys` while the other instance uses its keys; its reset causes the postponed request), `xinvoke_without_updates` (the retired instance: its connections aren't subscribed to updates, its update state isn't saved anymore and the QTS acknowledged to the server is capped at the saved one) and `xfirst_main_session` (the main session `#0` of the main DC gets no new queries and isn't opened again; TDLib sets `xfirst_main_session_idle`, when `#0` has no query in flight). Main sessions are numbered and save their temporary keys as for `session_count`, also while an instance uses fewer of them. Also changes the number of main sessions of a running instance gracefully, see below |
| `0004-successor-temp-key.patch` | Options `xprepare_successor_key` and `xsuccessor_key_ready`: before a hot handover the old instance creates, binds and saves the temporary key of the only main session of the new instance in a separate short-lived session, so that the new instance connects without creating one; the key is saved with its server salts, so that the first message of the new instance has a valid salt and needs no `bad_server_salt` round trip; the new instance saves the key under the name of its main session `#0` for its later starts, and while it has `xsingle_main_session` its main sessions don't load the keys saved under their names, which the old instance uses |
| `0005-deliver-skipped-messages.patch` | A bot receives a new message or an edit, whose update TDLib skipped as old, because its PTS or the PTS of its channel was passed, for example by the answer of `updates.getDifference` without the message, unless the instance sent the message or this version of it as an update already: the decision is by the identity of the message, not by its PTS, and the rule "PTS up to the start" (in a channel: made before the start) is only for a cold start; without the patch the message is lost. The next instance of a hot handover postpones the updates received during its first `getDifference` instead of dropping them. Logs the outcome of every such skipped update. A chain of PTS updates, which repeats some PTS and misses others, isn't applied, so that a bot doesn't receive a message twice and doesn't lose the update of the missing PTS; `getDifference` fills the gap instead. The update in the answer to the repair of a single missing PTS is processed under the PTS, which the server returned with it, also if it is a later one or the answer comes late: v10.3.5 and v10.3.6 rejected such answers and lost messages. A send of a bot ends with the answer to its repeated query, which has `pts_count` 0, if the server created the message, but answered the first query with an error, also when the answer comes in a gap of PTS, is the first update of a channel or comes during `updates.getChannelDifference`; without the patch the send waits until the next full `getDifference` or forever. Logs, without the content of messages, the updates, which an instance loses at its close, and names messages by their identifiers instead of their content in the lines `Filling gap`, `Failed to fetch update` and of the log tag `get_difference`. Also logs `updates.differenceTooLong` as a warning, if `session_count` > 1. Needed most of all by hot handovers, during whose overlap both instances of a bot fill gaps with `getDifference`, see below |
| `0008-continue-main-sessions.patch` | With the option `xcontinue_main_sessions` the next instance of a bot in the process continues the main sessions of a closed instance with their `session_id`, so that it receives the updates, which the Telegram server kept for them, instead of opening new sessions, whose loss of callback, inline, shipping and pre-checkout queries and of messages, which `getDifference` doesn't return, it fixes; a main session, which receives an update older than all updates it remembers, acknowledges and skips it and goes on, instead of failing; and a sensor of the updates of every main session, a line at its close; the request `xrelease_first_main_session` hands over the main session `#0` of a running instance at the cut of a hot handover. Needed by hot handovers, see below; the numbers `0006` and `0007` belong to the test-only patches of [handover/](../handover/README.md), which its tests copy to `td-patches/` |
| `0009-shared-log-tag.patch` | TDLib no longer changes the log tag of an actor context, which actors on other threads share and read, while they write log lines: before the creation of every auth key and at the close of an instance. Without it a line of a bot could have no tag, a torn one, for example `[#\0087968824.2]`, or, with a tag of 16 or more characters, one read from freed memory, see below |

The patch `0001` only reads sizes of containers and maintains a counter of loaded messages. Except for allowing
`getStorageStatisticsFast` for bots, it doesn't change behavior of TDLib. The patch `0002` changes only
`tdutils/td/utils/Container.h`: retired slots are still never reused, but they are no longer counted or listed, and no
identifier refers to them. It also fixes the same error in TDLib: after an overflow `NetQueryDelayer` would crash when
it is closed, and the file managers, which wait until their containers are empty, would never let the instance close.
It isn't specific to the server and can be proposed to TDLib; delete it when TDLib contains an equivalent fix.

The patches `0003` and `0004` change nothing while their options aren't set, with one exception: with `0003` a change
of the number of main sessions of a running instance, for example, when the Telegram server changes `tmp_sessions`, no
longer closes all main sessions and executes every query in flight twice; queries in flight finish in their own
sessions, only the number of sessions changes, and TDLib logs the warning `Change session_count from <a> to <b>`. A
change of `use_pfs` or the destruction of the auth key still recreates all sessions. The server sets every option of
these patches explicitly at every start of an instance, also without `--tdlib-restart-hot-handover`, because TDLib
saves options in its database.

With `xfirst_main_session` (`0003`) the main session `#0` of the main DC gets no new queries: `SessionMultiProxy` sends
them to the sessions after it in `send`, never opens `#0` again in `resize_sessions` or after `init` (a change of
`use_pfs` closes an open `#0` without handing it over; then the release below fails, so the handover is cancelled), and
keeps at least one other session. The queries, which `#0` got, but didn't send yet (for example, without a connection),
are sent by the other sessions; those, which it sent, finish there, because the server could execute them twice
otherwise; when it has none in flight, its proxy reports it, and TDLib sets `xfirst_main_session_idle` (after the answer to the option, and only for the current
value of the option: every change of it is numbered). The proxy is created with the current value, under the mutex of
`NetQueryDispatcher`, which sends the changes; if the main DC has no sessions yet, the fact is reported at once. The
server sets the option in the preparation of a hot handover with session continuation and resets it at a cancel,
at every start and when the next instance failed to start twice.

The patch `0005` changes behavior of TDLib in five cases: an update of a bot with a new message or an edit, which TDLib
skips (this and the next paragraphs), the updates of the first `getDifference` of the next instance of a hot handover, a
chain of PTS updates, which repeats some PTS and misses others, the answer to the repair of a single missing PTS, and the
answer to a repeated send (below). The first case is an `updateNewMessage` or `updateEditMessage` of a private chat or a basic group with a server
message identifier, which TDLib skips as old, because the PTS has passed it
(`MessagesManager::skip_old_pending_pts_update`, called by `UpdatesManager::add_pending_pts_update` and
`process_postponed_pts_updates`), and an `updateNewChannelMessage` or `updateEditChannelMessage`, which TDLib skips,
because the PTS of the channel has passed it (`MessagesManager::add_pending_channel_update`). TDLib holds an update after a gap of PTS and fills the gap with `getDifference`; when
the answer moved the PTS past the held update without the message, TDLib dropped the update with a DEBUG line, if it
wasn't the result of a message sent by the instance itself. The Telegram server delivers each update of a bot "via
only one of the currently active sessions, chosen randomly" ([Working with different data
centers](https://core.telegram.org/api/datacenter)), and an answer of `getDifference` sometimes doesn't contain a
message, which was already pushed; so it happened to bots with many main sessions, most of all during the overlap of a
hot handover, when the old and the new instance split the updates of the bot and both fill gaps with `getDifference`
about once a second. With the patch the skipped message is decided by its identity, not by its PTS (the rule I5 of the
redesign of hot handovers, "relay and continue"): it is added as if its update were received in order, and the client
receives `updateNewMessage`, or, for an edit, the version is applied as an edit in order is, and the client receives
`updateMessageEdited`, if:
- the instance didn't send the message as an update yet: `Message::is_sent_as_update`, which
  `MessagesManager::send_update_new_message` sets; a message, which TDLib loaded otherwise, for example, as the reply
  target of another one or by `getMessage`, isn't a delivered one, so the chat having the message doesn't prevent its
  delivery; TDLib sends `updateNewMessage` of a bot again for a message, which is added again, so this check prevents
  duplicates; for an edit: the instance didn't send this or a newer version of the message in `updateNewMessage` or
  `updateMessageEdited` (`Message::sent_edit_date`), and an older version is never applied;
- only at a cold start, when no previous instance of the bot is in the process: the PTS of the update is after the PTS,
  with which the instance started (loaded from the database or received by `updates.getState`); an older update, for
  example, an update repeated after a restart, isn't delivered. An instance doesn't keep the PTS of a channel at its
  start, so an update of a channel, which its channel PTS has passed, is old then, if the message (an edit: this version)
  was made before the start of the instance or in the first 1-2 seconds after it (`UpdatesManager::is_after_start`); a
  later one can't be an update, which the previous run delivered: only another update of the channel came before it, for
  example through another main session. Until v10.3.6 every such update was dropped, as by vanilla TDLib, during the
  whole life of an instance, which wasn't started by a hot handover. The next instance of a hot handover (the option
  `xsingle_main_session` of `0003` is set before `setTdlibParameters`, as the server does) has no such rule: the server
  sends it again what the sessions of the old instance, which it continues, didn't acknowledge or didn't receive, with
  any PTS, and the server removes the copies of what the old instance delivered (HandoverDedup);
- the message isn't deleted (TDLib doesn't add a deleted message anyway, `MessagesManager::add_message_to_dialog`; the
  check gives it its own outcome below);
- the message was sent (an edit: edited) less than half of `message_unload_delay` ago. The check that the instance sent
  the message relies on the message being in memory: the server uses no message database, so TDLib keeps messages in memory only until it
  unloads them `message_unload_delay` after their last use (`--message-unload-delay-seconds`, 60-86400 seconds, which
  the server checks; 1800 seconds for bots by default, `MessagesManager::get_unload_dialog_delay`). An older message
  may have been delivered and unloaded since, so a repeated update of it would deliver it again. A message, which a
  bot received at the time `t`, is unloaded not before `t + message_unload_delay - 2` seconds
  (`MessagesManager::unload_dialog`; a bot doesn't open chats, whose closing unloads at once), and its date isn't after
  `t`, so a message, which may be unloaded, is always too old; half of the delay leaves a margin for the difference
  between the clocks of the Telegram server and of the server;
- TDLib knows the users and chats of the update (`UpdatesManager::is_acceptable_update`). TDLib checks an update
  received during `getDifference` only when it applies it, and gets unknown users and chats of an update with a new
  `getDifference`, which can't return a skipped update anymore; applied without them, the message would have a sender
  without a name. Such an update is skipped as before, with the warning `Can't deliver skipped updateNewMessage with
  <the same fields>: it has unknown users or chats`, so this loss is visible.

Every such skipped update of a bot gets exactly one outcome in the log, so that a lost message can be told from a
delivered one; every outcome except "known" is a line with the identifier of the message:
- `Deliver skipped updateNewMessage with server message <id> in a <private chat|basic group>, PTS <PTS of the update>,
  current PTS <PTS>, getDifference from PTS <PTS>, from <source>: added` (`: not added`, if TDLib didn't add the
  message), logged after the message is added. The message can be delivered after newer messages of its chat. An edit
  is `updateEditMessage with server message <id> edited at <edit date> in a ...: edited` (`: not edited`); an update of
  a channel is `updateNewChannelMessage|updateEditChannelMessage with server message <id> [edited at <edit date>] in
  chat <id>, channel PTS <PTS of the update>, current channel PTS <PTS>, from <source>: ...`;
- `Can't deliver skipped <kind> with <the same fields>: it has unknown users or chats`;
- `Don't deliver skipped <kind> with <the same fields>: it is deleted`, `...: it is too old, sent|edited <age> seconds
  ago, message_unload_delay <delay>`, at a cold start `...: its PTS isn't after the PTS <PTS> of the cold start` and
  `...: it is an old update of a channel at a cold start`;
- the frequent outcome "known" (the instance sent the message or the version as an update, usually after the answer of
  `getDifference`) is only counted. At most 20 lines a second are logged by an instance; the lines, which aren't, are
  counted too. The counts are logged as the warning `Don't deliver skipped updates since the previous summary: <n>
  known, <n> of them in channels; <n> lines about other skipped updates weren't logged, <n> of them in channels` at most
  every 10 seconds, at the next such update, and at the close of the instance (`MessagesManager::hangup`), if a count
  isn't 0, so no count is lost; the counts of channels and supergroups, which the detector of missing messages of the
  server doesn't see, are given separately (report RC2, 5.4). Each TDLib instance has its own counts (members of
  `MessagesManager`), also when instances of the bots of a server share a thread.

A bot drops the updates, which it receives during its first `getDifference` after a cold start
(`UpdatesManager::skipped_postponed_updates_after_start_`, at most 50000), so that a bot, which was offline long, doesn't
hold the updates of many hours. The next instance of a hot handover postpones them as during any other `getDifference`
and applies or decides them after it, because what the server sends again in the sessions, which it continues, during
its first `getDifference` (td-patch `0008`) would be lost otherwise.

These lines carry the log tag `[#<bot id>.<n>]` of their TDLib instance, like every line of TDLib written for a bot,
where `<n>` is the number of the instance, so the lines of the old and the new instance of a hot handover differ
([RESTARTS.md](../RESTARTS.md#log-messages)).

The patch doesn't apply a chain of PTS updates, which repeats some PTS and misses others.
`UpdatesManager::process_all_pending_pts_updates` and `process_postponed_pts_updates` apply held updates, as soon as
the sum of their `pts_count` is the span from the current PTS; they don't check that the updates follow each other. If
an update is received twice, for example, through two main sessions, or once pushed and once as the result of a
request of the instance, and another one isn't received, the sum matches: the repeated update was applied twice, and
for a bot `add_message_to_dialog` sends `updateNewMessage` of an existing message again, so the server received the
message twice, and the PTS moved past the missing update, which was skipped as old, if it came later, and lost, unless
it was a new message delivered as a skipped one (above). With the patch such a chain is a gap: TDLib logs the warning
`Refuse to apply <n> updates with PTS from <a> to <b> in <function>, which repeat <n> PTS: <PTS> (<message>), ... and
miss <n> PTS: <PTS>, ...; fill the gap with getDifference` with at most 5 PTS of each kind and the message of a
repeated `updateNewMessage`, and fills the gap with `getDifference`: `process_all_pending_pts_updates` moves the held
updates to the postponed ones and starts `getDifference` after 0.001 seconds, as `add_pending_pts_update` does, when
the `pts_count` of held updates exceeds the span; `process_postponed_pts_updates` leaves them postponed, and the
running `getDifference` continues. Its answer contains the update of the missing PTS, and the held copies are skipped
as old after it: a message, which the chat has, isn't delivered again and is counted as known (above). This costs one
`getDifference` per inexact chain; if the answer doesn't move the PTS past the chain, TDLib requests `getDifference`
again, as for every other gap. An exact chain is recognized in one pass over the held updates, which are sorted by
their last PTS. The PTS of an inexact chain are counted in the order of the first PTS of the updates, so that the
counts are exact also for an update with several PTS, which contains another update, and for an update with
`pts_count` 0, which moves the PTS past PTS, which it doesn't cover. Scenario S13 of the wire test shows all of it
offline: with the patch each copied message is delivered once and the message of the missing PTS from the answer of
`getDifference`; without it the copies are delivered twice or more often and the missing message is lost.

The patch processes the answer to the repair of a single missing PTS as an update with the PTS, which the server
returned with it. When TDLib holds updates after a gap of one PTS, `UpdatesManager::repair_pts_gap` requests that PTS
with `updates.getDifference` with `pts_limit` = 1 after 0.05 seconds, and `on_get_pts_update` applied the only update of
the answer as the update with that PTS without a check. The facts of a production log of v10.3.6 (12 hours, 18836
answers, one update in each):

- The server returns the first update after the requested PTS, which it didn't hand over yet, and the PTS of the returned
  state is the PTS of this update: the requested one in 18788 answers, a later one in 48. Then the update with the
  requested PTS was on its way already. Vanilla TDLib applies the later update under the requested PTS: the bot receives
  it twice, from the answer and from its push, and the update of the requested PTS is skipped as old.
- The patch of v10.3.5 and v10.3.6 therefore rejected an answer with a message, which the chat had, or whose identifier
  wasn't less than the one of the first held message (`Reject repair of PTS ...`). But the server gives PTS and
  identifiers in different orders: 46 of the 59 rejected answers had the update of the requested PTS, 41 of them messages
  of the bot itself.
- An answer can be the only copy: the server considers its update as handed over, and the next `getDifference` often
  omits it (in 10 of 17 rejections of v10.3.5, after which the identifiers of the answer were logged). So a rejected
  incoming message was lost (one in the log of 2026-12-23), and the send of an own message was confirmed only
  after a `getDifference` or after the message was requested by its number, because the `updateMessageID` of the
  rejected answer was applied and the message wasn't.

Now `add_pending_pts_update` gets the update with the PTS of the returned state. With the requested PTS it fills the gap.
With a later one it is held after the gap and applied in its order, and the warning `Receive in the answer to the repair
of PTS <PTS> the update with PTS <PTS>: <update>; the current PTS is <PTS>` is logged (at most 10 times a second). Three
kinds of answers were ignored before, as by vanilla TDLib: those, which came after the gap was closed or while
`getDifference` ran, and those in an open gap, whose first held update had `pts_count` 2 or more, for example the result
of an own `messages.deleteMessages` (`begin()->pts > pts + 1`). The last kind was the most frequent way, in which v10.3.6
threw away the only copy of a message: 34 of the 219 answers ignored in an open gap, whose gap went to `getDifference`, 7
of them with a message, which nothing else returned. Now the answer fills the gap, and the update of a late one is
postponed or decided by its identity like every skipped update (above). Every other copy of the update, its push, the
result of `messages.sendMessage` or an answer of `getDifference`, has the same PTS, so it is applied once, and nothing
depends on the order of message identifiers. The cases of the review:

| Case | What happens |
|---|---|
| An edit, a deletion or another update of the common box | as a push of it; a late deletion is skipped, as before |
| A service message, a private chat or a basic group | like any `updateNewMessage` |
| An update of a channel | the server never returns it in the common box; TDLib logs an error and drops it, as vanilla TDLib; the other updates of the answer are kept |
| Several updates in one answer | never returned, because `pts_limit` is 1; TDLib logs the error `Receive unexpected updates`, as before, but doesn't drop them: they are postponed with the PTS of the state, the last one they can have, and `getDifference` runs at once, after which each one is decided by its identity |
| `differenceEmpty`, `differenceTooLong` | an error, as in vanilla TDLib; a late one is ignored |
| A message deleted meanwhile | not delivered, if TDLib knows the deletion (`it is deleted`), as every skipped message |
| A message sent by the bot | its `updateMessageID` and its message confirm the send once, in the order of the PTS, as its push or the result of `messages.sendMessage` would; then it is known (`send_update_message_send_succeeded` marks it), so no later copy is a new outgoing message. In the log of v10.3.6 such copies were most of 9862 lines `Deliver skipped updateNewMessage` |
| The answer comes after the instance began to close | it is logged (`Receive the result of the repair`) and not handled; the old instance of a hot handover isn't closed before, because the clean point of the relay waits for a running repair (`0008`) |
| Both instances of a hot handover repair the same PTS | each processes its answer, wherever the server put the update; the server of the bot removes a second copy by its identity |

The patch ends a send with the answer to its repeated query. When the server answers a send with an error, for example
500 `POSTPONED_TIMEOUT` after 20 seconds of processing, it can create the message nevertheless. TDLib repeats the query
with the same `random_id` a second later, and the server answers with the message, which it has already: `updateMessageID`
and `updateNewMessage` or `updateNewChannelMessage` with `pts_count` 0 and the current PTS of the server, which can be
ahead of the PTS of the instance (`MessagesManager::is_allowed_useless_update`: "new outgoing messages are received again
if random_id coincide"). Vanilla TDLib ends the send, if the PTS of the instance has passed the PTS of the answer
(`skip_old_pending_pts_update`), and drops the answer in other places as an update, which changes nothing; the send then
waited until TDLib asked for the message with `messages.getMessages` after the next full `getDifference`: three
`sendVideo` of a production server waited for 15 minutes and twice for 70 minutes. That these answers had `pts_count` 0 is
a conclusion by elimination, no log shows it; the line below will. The places:

| Place | Vanilla TDLib | With the patch |
|---|---|---|
| `UpdatesManager::process_pending_pts_updates`: the PTS of the instance reaches the PTS of the answer, and a second gap is open behind it | dropped | given to `skip_old_pending_pts_update`, as if the answer came later: ends the send, delivers an unknown message, drops a known one |
| `process_postponed_pts_updates`: the same after a `getDifference`, inside of the PTS of another update, for example of a deletion of several messages | dropped | the same |
| `process_all_pending_pts_updates`: the last gap is closed | applied: ends the send; an own message, whose send had ended, was sent again as a new outgoing one | the same; an update with `pts_count` 0 without a message, for example a deletion or a read mark, is useless here as in the other places |
| `postpone_pts_update`: during the first `getDifference` of a cold start, whose updates a bot drops | dropped; a text answered with `updateShortSentMessage` waited forever, if `getDifference` didn't return the message with `updateMessageID`, because only this answer knows the send | the answer to a text ends the send at once, with any `pts_count`; other sends end 1 second after the `getDifference` by `messages.getMessages`, as before |
| `MessagesManager::add_pending_channel_update`: the first update of a channel or a supergroup, whose PTS the instance doesn't know | dropped | ends the send |
| `process_get_channel_difference_updates`: the answer was held, and `updates.getChannelDifference` doesn't contain the message, because the channel PTS had passed it before | dropped as a message, which the difference returns | ends the send |
| `after_get_channel_difference`: the difference ended below the PTS of the held answer, and TDLib requests the next one | dropped with all held updates of the chat, unless the first of them has `pts_count` 1 | held until the next difference |
| `on_get_message` with the result of `messages.getMessages`, when the bot has the message, which it received as a new one, before it knew that it is its own | an error; the unsent message was deleted, so the send failed, although the message existed | the message replaces the unsent one: the send ends; users as before |

Every answer with `pts_count` 0, which ends a send, is logged as the warning `Confirm the send of server message <id> in a
<private chat|basic group|supergroup|channel> by a repeated answer with pts_count 0, PTS <PTS of the answer>, current PTS
<PTS>, from <source>` within the limit of 20 lines a second above; the source is the place, `process_pending_pts_updates`,
`process_postponed_pts_updates`, `process_all_pending_pts_updates`, `postpone_pts_update` and `channel difference` being
those of the table, and another one, if the PTS had passed the answer, as in vanilla TDLib. After a send answered during
the first `getDifference` the server can receive its message once more as an outgoing one, which it ignores. Scenario S19
of the wire test checks the orders of the answer and the surrounding updates.

If the server returned a state, whose PTS isn't the one of the update, the result would be the one of vanilla TDLib, except
that the update of the requested PTS is still delivered as a skipped one, when any copy of it comes. Scenarios S14 and S18
of the wire test (S18: every kind of update in every order of the answer and its other copies) and W38, W38b and W38c of
`handover/all_orders.h` (the answers in both instances in every order in a hot handover) show it offline.

A message, which the server receives twice nevertheless, for example, because the Telegram server pushes it with two
PTS, is counted in `tgbotapi_repeated_messages_total{phase="normal"}` ([METRICS.md](../METRICS.md#missing-messages)),
and the server logs it with its first receipt and its outcome, for example `queued as update <update_id>`
([METRICS.md](../METRICS.md#repeated-and-recovered-messages)).

The patch logs the updates, which an instance loses at its close, without the content of messages; before the close it
costs nothing:
- `Td::on_update` drops every push after `Td::clear`, which starts the close, while the connections of the instance are
  still open for a short time. Each dropped push is logged as the warning `Drop pushed <kind> of <n>: <update>, ... and
  <n> more after close from session with auth key <id>` with at most 5 of its updates: `updateNewMessage` and
  `updateEditMessage` with the server message identifier and the PTS, other updates with the PTS or the QTS, and
  callback, inline, shipping and pre-checkout queries with their kind only. At most 20 such warnings are logged a
  second on a thread, which the instances of the bots of a server share; the next one tells, how many weren't logged,
  and if none comes, the end of the close of an instance on the thread logs `<n> more pushes dropped after close by
  TDLib instances of this thread weren't logged`.
  `Td::on_result` logs a result of `updates.getDifference`, which it drops after `Td::clear`, as `Drop the result of
  updates.getDifference after close`.
- `UpdatesManager::hangup` destroys the updates, which TDLib holds at the close; if there are any, it logs the warning
  `Drop held updates at close with current PTS <PTS>: <n> pending and <n> postponed PTS updates, <n> of them
  updateNewMessage: server message <id> in|out PTS <PTS>, ...; <n> postponed update chunks, <n> seq and <n> QTS
  updates`, which lists every held new message, at most 1000, so that each of them can be looked for in the lines of
  the other instance (report RC2, 7.4). A held update is lost, unless another instance has it: with the relay of 0008
  every push of the old instance of a hot handover was copied to the next one (see `Close the relay of updates of the
  instance` of 0008); otherwise only a `getDifference` of the next instance can return it, which isn't guaranteed.
- the remaining counts of skipped messages are logged at the close (above).

Scenarios S15 and S16 of the wire test check these lines and their bounds. Other lines name messages by their server
identifiers instead of their content, which a log mustn't contain: the warning `Filling gap in PTS from <a> to
<b>(-<pts_count>)-<c> <kind> with server message <id> by running getDifference ...` names the first held update by
its kind instead of the whole update (S13 and S14); the lines of the log tag `get_difference`, which are logged after
the request `?v=2&tag=get_difference` of the statistics page
([docs/architecture/01-process-http.md](../docs/architecture/01-process-http.md)), `Repair update with PTS <PTS>:
<kind> with server message <id>` and `In get difference receive <n> messages (server messages <a>-<b>, <c>, ...),
...` with at most 16 ranges name the messages (S14); and the error `Failed to fetch update: <error>, size <n>,
constructor <0x...>` describes an update, which TDLib can't parse, instead of dumping it (S16).

The patch also logs `updates.differenceTooLong`, after which TDLib never receives the updates between the old and the
new PTS, as the warning `Receive differenceTooLong from PTS <a> to <b> with session_count = <n>`, if `session_count` >
1; TDLib logs it as an error only if `session_count` <= 1.

The patch `0008` continues the main sessions of an instance of a bot, which closes, in the next instance of the bot in
the same process, if the client set the option `xcontinue_main_sessions` before `setTdlibParameters`; without the option
the patch only adds the sensor described below. The Telegram server keeps the messages of a session (a temporary key and
a `session_id`), whose receipt the client didn't acknowledge, and those it couldn't send yet, and sends them only in the
same session, also on a new connection of it ([Mobile Protocol](https://core.telegram.org/mtproto/description): "Under
no circumstances can a message meant for one session be sent into a different session"). TDLib gives every new session a
random `session_id`, so at a hot handover the new instance opened new sessions, and the updates, which the server had
sent or routed to a main session of the old instance, but which the old instance hadn't acknowledged or received when it
closed, were lost: callback, inline, shipping and pre-checkout queries for good, messages when `getDifference` didn't
return them. With the patch:
- `Session::close` of a main session with a bound temporary key, which closes with its instance, and of the session of
  `0004`, which bound the key of the next instance, hands over the key, `session_id`, `seq_no`, the last `msg_id`, the
  server time difference and the server salts to a table of the process, keyed by the permanent key of the bot and the
  name of the session (for example, `Session:2:main#3`), with the duplicate checkers of `msg_id` of the session (the
  `msg_id` of the packets and updates, which it received), after both connections of the session are closed, and logs the
  warning `Hand over session_id <id> of temp auth key <id> for main DC<n> with seq_no <n>`. A failed session, a session
  without a message, a session of a bot, which logs out, a session closed by a change of the number of main sessions
  and a session, whose name another live session of the bot has in the process, aren't handed over.
- The request `xrelease_first_main_session` (a `setOption`, answered when it is done) closes the main session `#0` of
  the main DC of a running instance, which `xfirst_main_session` of `0003` keeps without queries, and hands it over in
  the same way (`..., released by the running instance`); the answer comes only after the session is in the table, so
  the server creates the next instance of a hot handover only after that, and its `#0` continues the session (P5 of the
  redesign). The proxy doesn't open `#0` again until the answer, also when the option is reset meanwhile; after a cancel
  the new `#0` of the instance continues its own session. If the server doesn't know the session (no bound key or no
  message sent), or `#0` isn't open, the answer is OK without a hand-over: nothing was kept for it. An error (a failed
  session, a change of `use_pfs` closed it before, another live session with its name) means that the session wasn't
  handed over; the server cancels the handover then.
- A new main session takes the session with its name (the main session `#0` of the new instance takes the session of
  `0004`, which bound its key), and the key, if it differs from the saved one, and the duplicate checkers of `msg_id`,
  so it drops a message, which the server sends again, because the closed Session received it, but didn't acknowledge
  it, as the closed Session would drop it on a new connection, and processes the messages, which the closed Session
  didn't receive: `Continue session_id <id> of temp auth key <id> for main DC<n> handed over <t> seconds ago with seq_no
  <n>`. The updates without a sequence (for example callback queries) of a container with an old `seq` are processed
  without changing the `seq`, if the instance never received the container (I6, `UpdatesManager::process_old_seq_updates`,
  the warning `Process <n> updates without a sequence of a container with seq <a>-<b>, which a getDifference passed, but
  current seq <c>, from <source>`); vanilla TDLib drops them. Only a `getDifference` moves the `seq` past containers,
  which weren't received, and it doesn't return their updates without a sequence, so `UpdatesManager` keeps the ranges of
  the `seq`, which a `getDifference` passed (`td/telegram/PassedSeqRanges.h`), and a container takes its `seq` out of
  them: what the server kept for a continued session, a copy of the relay and a container, which was on
  its way in any session, are processed once, and a repeat of a received container, for example one routed to two
  sessions (R4, P8), is dropped, whatever session it comes from. The ranges are always kept (at most 1000; then the two
  oldest ones are joined, so that no update can be lost), but used only in a hot handover: from the start of the relay
  (in the next instance from its start), a continuation of a session or a new main session in place of one, which isn't
  continued (`Td::on_new_main_session`, sent by a Session, whose first answer of the server is `new_session_created`),
  until a `getDifference`, which started after the last of these events, ends without the relay; its `seq` is the limit
  (`Drop the containers with an old seq above <seq> as usual`), up to which such containers are still processed. In
  normal work, above the limit, they are dropped as by vanilla TDLib. So no `getDifference` is needed for the limit:
  none is repeated after a continuation during it (the rounds 2 and 3 of the final verification repeated it, B1 and N1,
  which made containers on a session, which continues nothing, old: F4 of the review of round 3). The Session tells Td
  the auth key of the continued session before its updates (`Td::on_continued_session`), through the same queue. A
  session lives in the table by events, not by time: until a Session continues it, or until another Session hands over
  a session with its name, or until no main session of the instance is going to continue it (`Drop handed over session_id
  ..., which no main session is going to continue`); one of a bot closed for good is dropped, when its temporary key
  expires (`Drop handed over session_id ... which expired before the session was continued`), and a session, whose key expires within a minute, isn't continued (`Don't continue
  session_id ..., because the key expires`). So the next instance continues the sessions also when it is created long
  after the hand-over, and a second attempt to create it, after the first one failed, continues the sessions, which the
  failed one handed back at its close. Every continued session of a closed instance starts `getDifference`, as a new
  session does after `new_session_created` (Td ignores the request, while a `getDifference` runs); the session released
  by a running instance doesn't count, because the next instance starts with `getDifference` anyway. The table is one for
  the process, but every operation uses only the records of its bot and the expired ones
  (`td/telegram/net/HandedOverSessions.h`, C1 of the review of round 3). An answer to a query of the closed session, which the server sends again,
  is acknowledged at once and dropped without counting it as a dropped packet: `Session::on_message_result_ok` closes
  the connection after 256 KiB of answers to unknown queries, before their acknowledgement goes out, so the server would
  send them again on every connection, until the session is given up. A `new_session_created` of the closed session,
  which it didn't acknowledge, is ignored; a new one is logged as `Continued session_id <id> was created anew by the
  server ...` (the server forgot the session and its messages; `getDifference` follows). The session
  fails with `Give up continued session_id <id> after 3 refused messages: <error>`, and a new `session_id` is used, only
  if the server refuses the state of the session, for example its `seq_no`: it ignores a message and answers it with
  `bad_msg_notification`, after which TDLib closes the connection (`Session::on_message_refused`), 3 times without an
  answer to a query of the new Session between them. Closed connections don't count, however often they come, because the
  server keeps the session with its updates; and only the answer to an own query shows that the server accepts the
  messages of the Session, not an update, a pong or an answer to a query of the closed session (VERIFICATION.md, "Closed
  connections of a continued session").
- `auth.dropTempAuthKeys` of `TempAuthKeyWatchdog` keeps exactly the temporary keys in use: those of the running main
  Sessions of all instances of the bot in the process (the table `live_sessions`, which a Session changes in the same
  step as its key, `Session::update_live_session`, and in the same step, in which a session is handed over or
  continued), also before the watchdog of the new instance registers them, and those of the handed over sessions, which
  a Session is still going to continue (`is_handed_over_session_needed`). The facts, which end the use of a key:

  | Path | The fact | What follows |
  |---|---|---|
  | the renewal of the key (once in 23-24 hours) | the Session has the new key (`on_handshake_ready`) | the former key is in no table before the watchdog hears of the change; its next request, 0.1 s later, drops it |
  | the server forgot the key (404, `AUTH_KEY_PERM_EMPTY`), a failed or a logged out Session | the Session drops its key or is closed (`on_tmp_auth_key_updated`, `hand_over_session`) | the same |
  | the continuation | the Session takes the record | the record is erased and its key becomes the key of the live Session in one step, so it is kept, until the Session replaces it |
  | the close of a Session, which hands its session over | the record is in the table | the key of the live Session becomes the key of the record in one step |
  | a record refused by its Session (the key expires within a minute) | the Session is created | the record is erased |
  | the instance has fewer main sessions than its predecessor | the instance grew and doesn't keep the keys of another one anymore (`xsingle_main_session` and `xkeep_temp_auth_keys` are reset), and the index of the record isn't below the number of its main sessions | the next request erases the record and drops its key |
  | the session, which prepared the key of td-patch 0004, when a cancel or the growth of the next instance makes it needless | `xprepare_successor_key` is reset | the same |
  | a failure of the next instance, its second attempt, the takeover by the old instance, a cancel | `xkeep_temp_auth_keys` or `xsingle_main_session` is set, or the index is below the number of the main sessions | every record is kept for its Session |
  | a bot without an instance | the key expires | the record is erased |

  While `xkeep_temp_auth_keys` postpones the requests (0003), a key, which a Session replaced meanwhile, is dropped at once
  with a list of the keys of both instances (`drop_replaced_auth_keys`); without a replaced key no request is made, as
  before. The reset of the option causes the postponed request (`on_keep_auth_keys_updated`), also if no Session registers
  a key afterwards; the poll of the option every 5 seconds is only a safety net. The release v10.3.6 kept the former key
  of a continued session until its Session was closed and lost updates
  after each renewal ([VERIFICATION.md](../VERIFICATION.md#the-renewal-of-the-temporary-keys)).

A session never has two connections at once: it is handed over after its connections are closed by a Session, which
is destroyed right after it, and the table gives it to one Session only. A message, which the old instance received in
a session, but didn't process, because it was closing, is dropped by the continued session as a repeat, and the next
instance gets it from the relay of pushes:
- The request `xrelay_updates=true` of the old instance of a hot handover (in its preparation) turns the relay on: from then on
  `Session::on_update` of every session of the instance publishes a copy of every push it parses, in the same step of the
  Session, before its receipt can be acknowledged and whatever the close flag of the instance is, to a journal in the
  process (`td/telegram/net/UpdateRelay.h`, keyed by the option `xupdate_relay_id`, which the server sets to the same
  value in every instance of a bot). A relay marker is sent through every `SessionMultiProxy` of every DC with sessions
  (as `Td::on_continued_session` with the auth key 0, so that `Td.h` isn't changed); its Sessions run on its scheduler,
  so the marker follows every push they parsed before. The request is answered at the clean point: every marker came
  through the path of the pushes, and `UpdatesManager` holds nothing (no update in a gap of PTS, QTS or seq, none
  postponed during a `getDifference`, no postponed update of a channel) and no `getDifference` and no repair of one PTS
  runs, because the answer can be the only copy of an update (the strict form of report RC2, 4.12 p. 2; only the first synchronization of an instance, which never ended, for example without network,
  isn't waited for: every push is postponed until it ends, so such an instance holds nothing, if it holds no postponed
  update). The clean point is checked again after every event, which can end what it waits for: an update, a marker,
  the end of a `getDifference` or of a repair, and the held PTS updates applied after a gap, which can be filled by the
  answer to an own query (the scenario W39 of `handover/all_orders.h`). Another value than a boolean stops the relay and erases the journal. A full journal fails the
  request `xrelease_first_main_session`, so the server cancels the handover before the commit (4.8 row 8). Warnings: `Relay updates of the bot; wait for <n> relay markers` and `Reach the clean point of the relay of
  updates of the bot after <n> relay markers; it waited for <what>`, where `<what>` lists what held the clean point
  since the request: `relay markers`, `a PTS gap`, `postponed PTS updates`, `postponed updates`, `a seq gap`, `a QTS
  gap`, `held updates of channels`, `a running getDifference` (also a repair), or `nothing` (report RC2, 7.4).
- `xrelay_updates=false` of the old instance, after the next instance failed twice (4.8 row 7): the old instance takes
  the copies of the other producers from the journal (those of the failed attempts, whose Clients never delivered
  them), handles them like copies of the relay, stops publishing, erases the journal, and the request is answered at
  the next clean point: `Take <n> copies of the pushes of the failed next instance from the relay of updates of the bot
  and stop the relay`; without a relay it is only the check of the clean point.
- The next instance with the same identifier (`xsingle_main_session` at its start) copies the pushes of its own sessions
  too, until its Client is authorized, so that its second attempt after a failure gets what it received (K2 of the
  model). Until then it keeps the loaded update state as the cut state (`retired_qts_` of `0003`): it neither saves its
  PTS and QTS nor confirms QTS beyond it, nor saves PTS of channels and the date (`keeps_cut_update_state`; review of
  round 3, L1: the second attempt opens the same database), so a second attempt starts from the cut state and gets
  again by its `getDifference` and `getChannelDifference` what the failed attempt received, but never delivered (`Keep
  the saved update state with PTS <PTS> and QTS <QTS> until the instance is authorized`; W30 of `handover/`). Every `getDifference` before the authorization is therefore requested
  from the QTS of the cut state (as every one of the old instance after the cut), and its answer brings again the
  updates with QTS, which the instance applied after it; vanilla TDLib applies the updates of a `getDifference` without
  a check of their QTS, so the instance skips those up to its own QTS, as it skips an applied push, also if it was
  authorized while that `getDifference` ran: `Skip <n> updates with QTS up to <QTS>, which the instance applied before,
  from getDifference #<n> with QTS <QTS>; the QTS of the instance is <QTS>` (otherwise the bot received such an update
  once per `getDifference`; W26b of `handover/`). The request `xsuccessor_authorized` of the server at the authorization
  saves the state, stops copying the own pushes and erases the journal, which then only sends the copies of the old
  instance to the consumer (`Save the update state ...: the instance is authorized`, `Stop copying the own pushes and
  erase the journal of the relay of updates of the bot: the instance is authorized`). It
  subscribes, when its update state is loaded: it takes the copies of the other instances from the journal and becomes
  the consumer under one mutex, so that no copy is lost or reordered (P13), and gets every later copy at once. A copy is
  handled as a push of a continued session, but doesn't change the statistics of the sessions (P11). The server stops
  the relay after the old instance was closed: `Subscribe to the relay of updates of the bot: take <n> copies`, `Stop the
  relay of updates of the bot: <n> copies published, <n> sent to the next instance at once, <n> taken from the journal,
  <n> not kept in the full journal, at most <n> in the journal`.
- A closed instance publishes and consumes nothing more (`Td::on_closed`); the journal is kept while another instance
  publishes, and also after the close of the last producer, when the consumer was closed before its authorization: a
  failed next instance, whose second attempt the server can create (4.8 row 6), also after the old instance was closed,
  because the server decides that only after it handled that close (review finding E2). The server says by the option
  `xsuccessor_last_attempt` of the next instance, that it creates no other one: at the start of the second attempt, and
  in the first one, when the old instance was closed before its authorization (TDLib logs `No other next instance of the
  bot is created, if this one fails: the journal of the relay of updates isn't kept for a second attempt at its
  close`); the option is persistent, so a relay, which starts later, reads it. Otherwise the journal is erased, when no
  producer and no consumer is left after a consumer read it. A next instance, which fails in the moment between the
  close of the old one and the option, leaves the journal until the next handover of the bot erases it (memory only,
  at most the bounds below; no instance takes such a journal, because a new handover erases it, when no other instance
  of the bot uses the relay). A new handover erases a journal only, if no other instance of the
  bot publishes or consumes. It keeps at most 100000 copies and 64 MiB of their bytes (`UpdateRelays::MAX_JOURNAL_SIZE`
  and `MAX_JOURNAL_BYTES`) as exact copies, so that the journal doesn't keep the network buffers of the pushes alive
  and its memory is bounded; later copies reach only a consumer, which subscribed already; the first copy, which isn't
  kept, is logged at once: `The journal of the relay of updates of the bot is full: <n> copies of at most <n>, <n>
  bytes of at most <n>; later copies aren't kept for a second attempt of the next instance`. Before the commit the
  release of `#0` fails then, so the server cancels the handover; after it the journal is broken, until the next
  instance is authorized or the old one takes it over: the check of the old instance before its close
  (`xrelay_updates=true` again) fails with the error 409, and the server keeps it meanwhile, at the latest until its
  lifetime (report RC2, 4.8 row 8): a push, which it receives during its close, then reaches the authorized next
  instance at once, and a copy, which the journal didn't keep, is of a push, which the old instance handled itself. A
  Session finds the relay of its instance
  in a copy of the index of its thread, which is renewed only after a change of the index (one atomic load without
  producers, two with them; no global mutex per push); a push of a producer takes only the mutex of the relay of its
  bot, under which it is journaled and counted by its producer in a `std::map` and a `std::set` of at most three
  instances (the old one, the next one and its second attempt), as cheap as a search in a vector of three (review
  finding S8, kept). The relays identify an instance by an identifier, which no later
  instance gets (`UpdateRelays::new_instance_id`), not by the address of its `Global`: the second attempt of a failed
  next instance can get the address of the first one, and would take its copies for its own and skip them (found by
  `continuation_test.py successor_takeover` in stage 5). An instance, which published, logs its counters
  at its close: `Close the relay of updates of the instance: <n> copies of its pushes published, <n> of them after its
  close started; the relay has <n> copies published, <n> sent to the next instance at once, <n> taken from the journal,
  <n> not kept in the full journal, <n> in the journal, at most <n>, <a|no> consumer` (the copies after the close
  started are those, which `Drop pushed` and `Drop held` of 0005 would otherwise lose; report RC2, 7.4).
- Each `getDifference` is numbered per instance with its source and the kind of its result, so that its result can be
  matched with its start (report RC2, 7.4, the owner's point 2): `Run getDifference #<n> from <source> with PTS <PTS>,
  QTS <QTS>[, the next part]` and `Receive the result of getDifference #<n>: <differenceEmpty|difference with <n> new
  messages and <n> other updates, state PTS <PTS>, QTS <QTS>|differenceSlice ...|differenceTooLong with PTS <PTS>>`; a
  repair of one PTS (`updates.getDifference` with `pts_total_limit` 1) logs `Receive the result of the repair #<n> of PTS
  <PTS>: <kind>; the current PTS is <PTS>[ and getDifference runs]`, at most 10 lines a second on a thread; the update state, which `updates.getState` or a `getDifference` gives, is logged as `Receive the update state
  with PTS <PTS>, QTS <QTS> from <source>` (the first synchronization of an instance without a saved state ends there).
  The lines name no content. A postponed update of a channel, which the bot
  can't access anymore, is dropped with `Drop postponed update <id> with PTS <n> of <message> in <chat>, which the bot
  can't access` (P4).

Limits: an update without an identifier, which the server routes to two sessions, can be delivered twice through a
continued session, until a `getDifference` after the continuation limits the old seq (after a cancel, until the next
`getDifference` of the old instance, which takes back `#0` without forcing one); nothing is continued across a
restart of the process. The copies are sent to the next instance by
an actor send from the thread of the old instance, so both must run in one `ConcurrentScheduler`, as all instances of
the Bot API server do (`td::ClientManager` runs its instances in different groups of schedulers; the scenario R3 runs
its instances as `td::ClientActor` in one). `relay-test` checks the journal under ThreadSanitizer, and the scenario R3
of `continuation-test` the relay with real TDLib.

The patch also adds a sensor of the updates of every main session without cost in the steady state: plain counters of
the session on its thread (updates passed to the client, ignored as repeated, very old and too old ones, the maximum
time between the creation of an update by the server and its receipt, accurate to about a second, `new_session_created`
and updates, which can't be parsed), logged in one line, when the session closes with its instance, fails or is closed
after an update, which can't be parsed: `Close <new|continued|continued and created anew> main session_id <id> of auth
key <id> for DC<n> <with the instance|after failure|after an unparsed update>: received <n> updates, at most <t>
seconds after their creation, <n> repeated, <n> very old, <n> too old, <n> unparsed, <n> new_session_created, <n>
unacknowledged at the last close of a connection`, at most 50 lines a second on a thread. "Very old" is an update older
than the last 100 to 200 ones, "too old" one older than all remembered ones, 1000 to 2000; the second number is a part
of the first one. In a session with `xcontinue_main_sessions` a too old update doesn't fail the session (below), so the
line of a session, which closes with its instance, can have such updates. The scenarios C0-C13 of the
offline test `continuation-test` of [handover/](../handover/README.md) check the patch with real TDLib against a fake
DC with the session layer of a server, with and without the option.

A main session, which can be continued (`Session::can_continue`: a main session with a temporary key and the option
`xcontinue_main_sessions`), doesn't fail anymore, when the server sends an update again, which is older than all updates
it remembers. `SessionConnection::on_slice_packet` asks its callback (`on_too_old_update`), which logs the update; then
the update is skipped, the acknowledgement, which every content-related message gets, leaves at once instead of within
30 seconds (`force_ack`: one packet for everything read from the socket together, so many old updates cause no flood of
packets), and the next messages of the container are handled. So TDLib does with an update, what the documentation of
MTProto asks for ("that message is to be ignored", https://core.telegram.org/mtproto/security_guidelines) and what it did
until the commit 591bfc542 of 2018. The new session, which vanilla TDLib opens instead, is harmless for a client with one
session, but not for a bot with 20, and least of all in a retired instance: the server goes on sending the updates of the
key to the failed session, because the queries of the new one are wrapped in `invokeWithoutUpdates`. The update isn't
passed to the relay, to `UpdatesManager` or to the client: whether it was received before, isn't known, and an update
without a sequence would be delivered twice. What isn't changed: a packet, whose own `msg_id` is too old, fails the
session (`Receive too old packet`; it protects from replayed packets and heals a session, whose remembered identifiers
are wrong), and a repeated one is ignored; sessions for files, sessions without the option and all other failures. The
line `Skip too old pushed updates of <n>: <update>, ... created at <unix time>, <t> seconds ago, from main session with
auth key <id>` describes the update as `Drop pushed` of 0005 does, with its type and its PTS or QTS, without its
content, users and chats, at most 20 lines a second on a thread, and the next line has the number of the others. The
scenarios W40 and W40b and R14 of `continuation-test`, `continuation_test.py old_updates` and the day run check it.

The patch `0009` fixes a data race of TDLib, which the log tag `<bot id>.<n>` of the server (since v10.3.4) made
visible. All actors of a TDLib instance share one `ActorContext` (`Global`), and the actors of the client, which
created it, share another one; every scheduler thread reads the tag of the context of its running actor through its
thread-local `LOG_TAG`, while it writes a line. `ActorInfo::set_context` copies the tag of the current context into the
context, which it sets. `GenAuthKeyActor::get_handshake_semaphore` (`net/Session.cpp`), which runs before the creation
of every auth key, set a new context with an empty tag and then the old one again: the empty tag was copied into the
shared `Global` and the old tag back, so a line of another thread at that moment had no tag or a torn one, and a tag of
16 or more characters, which `std::string` keeps on the heap, moved to a new buffer, while other threads read the freed
one. `Td::dec_stop_cnt` (`Td.cpp`) set the client's context again at the close, which moved such a tag of the client's
context too. With the patch the semaphore of a thread is created once with an empty context, which only the scheduler
uses meanwhile, as `Scheduler::destroy_on_scheduler_impl` does, and the close sets the client's context from an empty
current context, so nothing is copied. `log-tag-test` runs the former and the new sequences with the real
`ActorInfo::set_context` against a context, which an actor on another thread logs with: with the former sequence about
10% of the lines get a wrong tag, some of them exactly `[#\0087968824.2]` (the tag of `hot_cold_without_flag` of
`test/restart/hot_handover_test.py`, which failed once), with the patch none; it also checks the sources. Production
v10.3.4 is affected by the visible part: bots with `session_count` 2 or more create temporary keys at every start, at
every change of the number of main sessions and once a day, and a few of their lines lose the tag then; a tag of 16 or
more characters needs an instance number of 5 digits for a bot identifier of 10 digits. Updates and requests aren't
affected.

The patch `0003` contains the former drafts `0003-hot-handover-sessions.patch` and `0004-elastic-main-sessions.patch`
of `handover/`, merged because the second one changes lines added by the first one, so the reverse check of the first
one, which makes CMake skip an applied patch, failed after both were applied. The patch `0004` is the successor key,
which was draft `0005` of the TDLib research; the draft `0005-fresh-temp-keys-while-kept.patch` of
[docs/hot-handover/evidence/elastic](../docs/hot-handover/evidence/elastic/README.md) wasn't adopted, because with one
reserved main session the new instance never uses the keys of the old one while it is alive.

`Container.h` is included by more than half of the sources of `tdcore`, so the first build after the patch `0002` is
applied to an existing build directory recompiles most of TDLib: with TDLib 1.8.67 (bc9c263) 207 files of `tdcore` and
8 files of the server, about 30 minutes of CPU time in a Release build with GCC 13. The patch `0005` changes
`MessagesManager.h` and `UpdatesManager.h`, so the first build after it is applied recompiles 71 files of `tdcore` and
none of the server: 16.7 minutes of CPU time, 4.6 minutes with 4 jobs. Its other changes are in `.cpp` files only. The
patch `0008` changes `mtproto/AuthData.h`, `mtproto/SessionConnection.h`, `net/Session.h`, `net/SessionProxy.h`,
`net/SessionMultiProxy.h`, `net/NetQueryDispatcher.h` and `net/TempAuthKeyWatchdog.h`, and the patch `0003` changes
`net/NetQueryDispatcher.h`, which many files of `tdcore` include, so the first build after they changed recompiles a
large part of `tdcore`. The patch `0009` changes `net/Session.cpp` and
`Td.cpp` only.

## How the patches are applied

CMake applies every `*.patch` in the order of names with `git apply` during configuration. An already applied patch
is skipped, so CMake can be run again. If a patch can't be applied, the configuration fails.

The applied patches change files inside the submodule `td`; `.gitmodules` sets `ignore = dirty` for it, so `git status`
doesn't show the submodule as modified because of them. Changes of the commit of the submodule are still shown.

`git` is needed. The patches are applied with a separate empty git directory in the build directory, so they are
applied in the same way whether `td` is a submodule, a plain directory or a copy without the parent `.git`, for
example, after `COPY .` in Docker.

Without `git` apply the patches manually and pass `-DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF` to CMake:

```
cd td && for p in ../td-patches/*.patch; do
  patch -p1 --dry-run < "$p" && patch -p1 < "$p" || { echo "Failed to apply $p"; break; }
done
```

The patches are applied only when CMake runs. Then CMake also checks, whether patches are applied by it or manually,
that `td/tdutils/td/utils/Container.h` contains the changes of every function changed by the patch `0002`, because
without it the server compiles, but graceful restarts and webhooks of long-running bots stop working; otherwise the
configuration fails with "TDLib sources don't contain td-patches/0002-container-retired-slots.patch". In the same way
CMake always requires a changed line of each of the patches `0003` and `0004` in `td/td/telegram/`, because without
them TDLib ignores the options, which the server sets for hot handovers, and the old and the new instance of a bot
would open more main sessions than a handover needs: for a bot with `session_count` 2 or more, more than the Telegram
server allows, which makes it invalidate the key of the bot (a bot with `session_count` 0 or 1 has 2 main sessions
during a handover even with the patches, see [RESTARTS.md](../RESTARTS.md#when-it-applies)); deleting one of these
patches makes the configuration fail. In the same way CMake requires the patch `0005`, without which the server works,
but loses the messages described above silently; its lines, which CMake checks, are in its current version only, so a
`td/` with a former version applied manually fails too. CMake requires the patch `0008` in the same way, without which
the new instance of a hot handover loses silently what the server kept for the main sessions of the old one. If changes
in `td/` are reverted after the configuration, run CMake again; otherwise the build fails because of the missing
`getMemoryObjectCounts`, or, for the patch `0002`, the build succeeds, but `container-test` fails; `test/run_all.sh`
runs it.

## After a patch changed

A changed patch doesn't apply to a `td/` that has its former version applied: the reverse check of the new version,
which makes CMake skip an applied patch, fails, and so does the forward apply, so the configuration fails with
"Failed to apply ... to TDLib sources". This happens, for example, after a pull in a checkout that was configured before
the patch `0004` started to save the server salts with the key: its `td/` has the former `0004`. Revert all patches and
run CMake again, which applies every patch to the original sources:

```
git -C td checkout .
```

`git -C td checkout .` reverts them all, except the file `td/telegram/net/UpdateRelay.h`, which the patch `0008` adds:
remove it too (`rm td/td/telegram/net/UpdateRelay.h`). Docker builds copy `td/` of the checkout as it
is (`COPY . .` in `Dockerfile`, `handover/Dockerfile` and `handover/server-test.Dockerfile`), so revert the patches in
that checkout before `docker build`, also before `handover/run_tests.sh build` or `server-build`; the check of
`server-build` for a clean checkout ignores the changes that the patches make inside `td/`.

## Updating TDLib

1. Revert the patches: `git -C td checkout .`
2. Update the submodule as usual.
3. Run CMake. If a patch can't be applied, change `td/` manually and recreate the patch from the changes of its files,
   keeping the description at its beginning. For the patches `0001` and `0002` this works because they change files,
   which no other patch changes, except `MessagesManager.cpp/.h` of `0001`, which `0005` changes too, so revert `0005`
   first (`git -C td apply -R ../td-patches/0005-deliver-skipped-messages.patch`). A new change of such a file, for
   example, a new method in `td_api.tl` or `Requests.cpp`, must be added to that patch:

   ```
   p=td-patches/0001-memory-object-counts.patch
   files=$(sed -n 's|^diff --git a/\([^ ]*\) .*|\1|p' $p)
   git -C td diff -- $files > /tmp/diff && { sed '/^diff --git/,$d' $p; cat /tmp/diff; } > /tmp/patch \
     && mv /tmp/patch $p
   ```

   The patches `0003` and `0004` share `OptionManager.cpp` and `SessionMultiProxy.cpp/.h`, so recreate them in order
   on a tree, where only the earlier patches are applied, for example, in a scratch git repository of `td/`: commit the
   tree with `0001` and `0002` applied, fix and commit `0003`, then `0004`, and write each patch as its description
   followed by `git diff` of its commit. A change of `0004` must stay outside the changed lines of `0003` and their 3
   lines of context; otherwise the reverse check of `0003` fails, and a second run of CMake on the same tree fails
   with "Failed to apply ... 0003-hot-handover-sessions.patch". Run CMake twice on a fresh copy of `td/` to check it.
   The patch `0005` changes `MessagesManager.cpp/.h` of `0001`, `UpdatesManager.cpp/.h` of `0003` and
   `net/SessionProxy.cpp` of `0004`, so recreate it in the same way after `0004`, outside the changed lines of `0001`,
   `0003` and `0004` and their 3 lines of context. The patch `0008` changes `net/Session.cpp`,
   `net/TempAuthKeyWatchdog.h`, `OptionManager.cpp`, `net/NetQueryDispatcher.cpp/.h` and `net/SessionMultiProxy.cpp/.h`
   of `0003` and `0004` and `net/SessionProxy.cpp/.h` of `0004` and `0005`, so recreate it after them, outside the
   changed lines of these patches and their 3 lines of context: the exclusion of the main session `#0` by
   `xfirst_main_session` is therefore part of `0003`, whose `SessionMultiProxy` lines it changes, and only the release of
   `#0` is part of `0008`, in places, where no earlier patch changed anything (so `0008` also applies without `0003`, and
   CMake reports the missing patch). The patch `0009` changes `net/Session.cpp`
   of `0003` and `0008` and `Td.cpp` of `0005`, so recreate it last in the same way.

   If `0002-container-retired-slots.patch` can't be applied because TDLib changed `Container.h`, check first whether
   TDLib fixed the error itself: delete the patch, which also disables the check of `Container.h` by CMake, run CMake,
   build and run `container-test`. If the test passes, the patch isn't needed anymore. The test also checks details of
   this patch, for example, that a new object takes a new slot after an overflow, so if a fix of TDLib fails it, check
   what matters: after 16777215 releases of a slot `size()`, `empty()`, `ids()` and `for_each` must not count or list
   it, and its identifiers must find nothing.
4. Run `test/run_all.sh <build dir>`; for the patches `0003`, `0004`, `0005` and `0008` also run the offline tests of
   `handover/` (`handover/README.md`): the scenarios S11-S19 of the wire test check `0005`, `continuation-test` checks
   `0008` and, with the scenarios R0 and R8 and the test-only hold point `handover/0090-test-only-hold-hooks.patch`, the
   main session `#0` of `0003` and `0008`; `test/handover/guard_check.sh` runs CMake twice on a fresh copy of `td/`.

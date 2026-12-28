# Hot handover of TDLib instances: design (v2)

## How to read this document

### Abbreviations

| Short | Path |
|---|---|
| `BA/` | the root of this repository (the state of master at image sha-c77a2a1 for the line numbers) |
| `TD/` | `td/` with `td-patches/0001` and `0002` applied |
| `handover/` | the live harness, the offline wire test and the test-only TDLib patches; until Stage 3 also the drafts of td-patch 0003 (`handover/0003-hot-handover-sessions.patch`) and 0004 (`handover/0004-elastic-main-sessions.patch`) |
| `evidence/` | `docs/hot-handover/evidence/`: outputs of the offline runs |

### Claim tags

Every claim carries one of these tags:

- **code**: a file and line.
- **doc**: a URL and a quote (the pages were fetched on 2026-12-07).
- **measured**: a file.
- **est.**: an estimate.

The design was made offline: no token was used, and nothing connected to Telegram.

### Status: Stage 3 implemented

The Bot API part is implemented behind `--tdlib-restart-hot-handover` (user documentation: `BA/RESTARTS.md`, "Hot
handover"; tests: `BA/VERIFICATION.md`, "Hot handovers", "The order test" and "The whole server as in production"; what
a release must pass: "Before a release" there). The TDLib patches are in `td-patches/`: td-patch 0003
contains the drafts 0003 and 0004 of this document, and td-patch 0004 is the successor key; `BA/td-patches/README.md`
explains the numbering. Sections 1-11 below are the design v2, from which the implementation deviates as follows.

| # | Design v2 | Implementation | Reason |
|---|---|---|---|
| V1 | Cap of 1 main session per instance | Reserve 1: every instance with the flag sets `xreserved_main_session_count=1`; only the new instance starts with `xsingle_main_session=true` and grows after the old one is closed | `evidence/elastic/README.md`, section 4; live: max A+B = 4 with N = 4, grow 0.001-0.009 s after A closed (measured `evidence/live-2026-12-07/summary-handover-1796685988.txt`) |
| V2 | Guard evaluated in Pausing | Evaluated by the first request of the new state Preparing | The key step must know whether the restart is hot before Pausing |
| V3 | No key step | Preparing: the old instance prepares the temporary key of the new one (td-patch 0004) for up to 10 s; the bot isn't paused | Live: the new instance's own key costs about 1.6-2 s of pause (measured `evidence/live-2026-12-07/README.md`) |
| V4 | Dedup keys with a hash of the content | Fields, which don't depend on the instance: message `chat_id:message_id:edit_date:content type`, poll `poll_id:is_closed:total_voter_count:voter counts` | `to_string` of a content contains file identifiers of the instance (code `TD/td/generate/scheme/td_api.tl:305-311`) |
| V5 | A failing new instance is recreated at once, unconditionally | Recreated once, only if it never authorized | Unconditional recreation loops on a copy, which can't be opened, and reopens a bot after `close` |
| V6 | Gate drops counted as `filtered` | Not counted in metrics; counted in the log line of the closed old instance | The new instance delivers and counts the same updates |
| V7 | Dedup switched on by ClientManager at the switch | Switched on by the old instance at its commit, before it replays its buffer | Keys inserted by the replay would be missed otherwise |
| V8 | Wakeup through a ClientManager method | The old instance wakes the new one directly (`Client::set_successor`) | Fewer lines; all Clients run on one scheduler (F14) |
| V9 | CMake guard only if the patch file exists | Markers of td-patches 0003 and 0004 are always required (`BA/CMakeLists.txt`, after the guard of 0002) | The server always sets their options |
| V10 | — | The RSS memory limit doesn't restart bots while an old instance is alive | Its memory is released only when it closes; offline: `hot_policy` of `BA/test/restart/hot_handover_test.py` |
| V11 | Cancel allowed until the pointer write | A cancel during the copy is deferred until the copy reports; a written pointer always means a commit | A cancel racing with the rename could leave the pointer on the copy while the old instance saves state again |
| V12 | — | The successor-key hook of `OptionManager::on_option_updated` is at the top of the function instead of inside its `case 'x'` | The reverse check of the merged td-patch 0003, which makes CMake skip an applied patch, failed on a second configuration otherwise (measured during Stage 3) |
| V13 | An env-gated update-injection hook for the offline tests of the gate, dedup and forwarding | No injection hook; the classification table of the gate and the dedup class are unit-tested by `handover-test`; the gate, dedup and forwarding inside `Client` run only in the server-level live test | Test hooks only where a scenario can't be tested otherwise; the hooks are limited to timeouts, the lifetime, a failing start of the new instance, a failing option at the start of an instance and a lost answer for `session_count` (V16) |
| V14 | Main sessions named and saved by the runtime count (F5) | Named `#i` and saved if the option `session_count` > 1 (td-patch 0003); while `xsingle_main_session` is set, main sessions don't load the keys saved under their names, and the new instance saves the prepared key under `#0` (td-patch 0004) | Otherwise the only main session of a new instance, and of every instance of a bot with `session_count` = 2, wasn't saved, so a cold start after a handover loaded the old instance's dropped key `#0` or created a key (review of Stage 3; offline successor-key test S4b with D1's fake DC: 0003/0004 v1 load the dropped key, v2 load the prepared one) |
| V15 | Held queries and all new queries go to B at the switch (sections 2.1, 6.5); requests pause until B is connected (section 7) | After the switch requests go to A, which enables its network again, until B reports `connectionStateReady` for the first time or receives its first update for the bot (even one filtered out by `allowed_updates`), whichever is first, or 5 s pass (`RESTART_SUCCESSOR_CONNECT_TIMEOUT`, log line `Route requests of bot <id> to the new TDLib instance <s> seconds after the switch: <connected\|timeout>`, `connected` for both); `getUpdates`, `setWebhook`, `deleteWebhook`, `getWebhookInfo`, `close` and `logOut` go to B at once; A isn't closed while it gets requests or delays uploads of files of the same size in a burst (code `BA/telegram-bot-api/ClientManager.cpp:570-588`, `BA/telegram-bot-api/Handover.cpp:72-75`, `BA/telegram-bot-api/Client.cpp:8831`, `:9134`, `:10736`, `:19266`, `:14640`); residual cases 7 and 8 of section 6.8 | Live server-level test of 2026-12-10 (50 handovers with the prepared key): request pause p50 1.02 s, 0.77-1.74 s, above 1.0 s in 28 of 50, while the cut took 0.11-0.13 s; at the TDLib level B connected p50 0.76 s after the cut (measured: the acceptance results of 2026-12-10, not in the repository); A answers requests after the switch as it finishes its active ones (50 of 50 in-flight `sendVideo` by URL completed after the cut in the same run) |
| V16 | Hot only with the flag, the options set at the start and `session_count >= 2`; otherwise cold, byte for byte as today (sections 2.1 and 4, "Guard") | With the flag every restart is a hot handover, and the drain restart never runs. `session_count` 0 or 1, or not known in 5 s: the key step is skipped (log line `Skip temporary key for the next TDLib instance of bot <id>: session_count is <0\|1\|unknown>`); both instances of a bot with 0 or 1 use its permanent key, because TDLib uses temporary keys only with the option `use_pfs`, which the server never sets, or if `session_count > 1` (code `TD/td/telegram/net/NetQueryDispatcher.cpp:374-376` with td-patch 0003), and together they open 2 main sessions, one more than `tmp_sessions` allows; td-patch 0004 creates no successor-key session without PFS (`SessionMultiProxy::update_successor_key_session`), so the step would only wait for its timeout. An option not set at the start: the restart is cancelled in Preparing and retried as a failed restart, after 5 min times the number of failures, at most 1 h (code `BA/telegram-bot-api/Client.cpp:8700-8734`, `:8855`; `BA/telegram-bot-api/ClientManager.cpp:504-505`) | The owner's decision of 2026-12-12. The risk of section 0.1 (doc datacenter#parallel-sessions: the key is invalidated, and the fork deletes the bot's data) is accepted on the evidence of `evidence/live-2026-12-07/README.md`, where the server didn't enforce the limit for a test bot with `session_count = 0`: 48 handovers with 1 main session per instance and overlaps of 3 x 600 s and 5855 s (series 1), 10 handovers and an overlap of 600 s with up to 4 main sessions at once (series 2), 0 `AUTH_KEY_` lines in all TDLib logs and events files (measured: `grep -c AUTH_KEY_` over `tdlib-*.log` and `events-*.jsonl`); offline: `hot_one_session`, `hot_unknown_session_count`, `hot_option_failure` and `hot_cold_without_flag` of `BA/test/restart/hot_handover_test.py`, and `BA/test/restart/restart_test.py --server-arg=--tdlib-restart-hot-handover`, whose bots have `session_count` 0 |
| V17 | The gate of A drops new and edited messages of private chats and basic groups; B receives them from S (sections 6.2, 6.7) | A handles them, and HandoverDedup delivers each message of every chat once, if both instances receive it in the same state (an edit during the overlap can make a duplicate, section 6.8, case 9); td-patch 0005 delivers a message, which TDLib skipped after `getDifference` | The premise of section 6.7 was refuted in production (v10.3.2, the owner's logs, not in the repository): Telegram delivers each update through one randomly chosen active main session, A kept 19 main sessions and B had 1, and 587 of 886 messages missing in 11 hours were dropped by A's gate; another 276 were held by A and skipped by its own `getDifference` (section 6.7) |

Deviations of the release after v10.3.4, which continues the main sessions:

| # | Design v2 | Implementation | Reason |
|---|---|---|---|
| V18 | B opens new main sessions; what Telegram kept for A's sessions is out of scope (section 6.8) | B continues A's main sessions with their `session_id` (td-patch 0008, option `xcontinue_main_sessions`, on with the flag unless `--tdlib-restart-no-session-continuation`); the server skips the updates without a sequence, which B receives again, by the queries queued in the last 120 seconds (at most 4096) and the last state of each poll updated in the last 120 seconds, shared by the instances, and chosen inline results, stopped drafts and custom events by the cross-instance keys, kept 60 seconds after A's close (`HandoverDedup`) | Telegram keeps the unacknowledged and queued messages of a session and sends them only in that session (doc https://core.telegram.org/mtproto/description, "Under no circumstances ..."); offline: `continuation-test` C1 and C7 (td-patch 0008), `BA/test/restart/continuation_test.py` (real server, harness build) |
| V19 | A is closed when requests go to B and it is idle (section 5.2) | With session continuation A disables its network, waits 0.1 s without TDLib updates and closes, at most 3 rounds, the last one offline; fallbacks close it with network, and a late answer enables the network again; without continuation A is closed with network as before | `Td::clear` dropped pushes on A's open sockets, whose acknowledgements could still go out (td-patch 0005, S15); A must acknowledge nothing it doesn't process, so that continuation re-sends it (code `BA/telegram-bot-api/Client.cpp`, `check_retired_close`); offline: `hot_retired_close` |
| V20 | The deduplication skips only a copy, which the other instance delivered (section 6.3) | A message of the common box is queued at most once, by a bit in the first receipt of the detector, whichever instance and path of TDLib repeated it | Production v10.3.4 delivered 3 messages twice in phase normal (stage 17 of the investigation, not in the repository); offline: `handover-test` (orders AA/AAB/ABA/BAA/AB/BA), `BA/test/restart/repeated_message_test.py` |
| V21 | — | td-patch 0009: TDLib no longer changes the log tag of a context, which other threads read | A line with the tag `\0087968824.2` in `hot_cold_without_flag`; `log-tag-test` reproduces it with the former sequence of `GenAuthKeyActor::get_handshake_semaphore` |
| V22 | — | Report RC2 (2026-12-20), step 3 replaced V19 and the quiet period of the cut: A copies every push, which its sessions parse from its pause, to B in the process (the relay of td-patch 0008); the cut waits for the clean point of the relay instead of 0.1 s without updates; A is closed with its network on by facts (RESTARTS.md, "Phases") | The timers of v10.3.5 decided by time, which lost updates (report RC2, 1.3); the exhaustive model `test/handover/model` |
| V23 | — | Report RC2, step 4: the end-to-end test drives the real server through every boundary of the phases with every kind of update and the cancel and failure paths; the diagnostics of the report's 7.4 and 5.4 (below and RESTARTS.md, "Log messages"); no test asserts on elapsed time | Report RC2, 6.7, 6.8 and 7.4; `test/restart/continuation_test.py` |
| V24 | — | The review of the implementation of RC2 (stage 5): the strict clean point (no running `getDifference`, 4.12 p. 2); the next instance keeps its update state at the cut state until its authorization and copies its own pushes until then, the journal is kept for its second attempt also after the close of the old instance, and after a second failure the old instance takes over the copies and closes offline (4.8 rows 5-7); a full journal cancels before the commit (row 8); I6 limited by the seq of a `getDifference` after the continuation (P8); the gate asks for the clean point only after a pause with the relay and accepts it only while idle; an unknown `session_count` cancels the handover with session continuation; the query rings aren't trimmed during a handover; the hold point H2; checks of the order of log lines instead of their times | VERIFICATION.md, "Review fixes of RC2"; `continuation-test` R9-R11, `continuation_test.py successor_takeover`, `model_check.py` |
| V25 | — | The final verification of RC2 (B1): the limit of I6 of a continued session comes from a `getDifference`, which started after the continuation, by facts also when the next instance continues several sessions at its resize: every continued session of a closed instance forces a `getDifference`, and one, during which a session was continued, is followed by one more (before, only the first continued session forced it, and the others, continued while it ran, left the limit to an unrelated `getDifference`: a dual-routed update without an identifier in a container with a seq could be delivered twice in the normal phase) | VERIFICATION.md, "Final verification of RC2, B1"; `continuation-test` R12, R12b, R12c; `model_check.py` (mutation `i6_no_getdifference_after_continuation` and its halves) |
| V26 | — | The final verification of RC2, round 3 (N1): only the next instance repeats a `getDifference`, during which a session was continued; the old instance, which released its main session `#0`, runs no `getDifference` for the limit of I6, which vanilla TDLib wouldn't run, and waits for its next one (K3), because the repetition after it took back `#0` after a cancel made a container with a seq, which was in flight on its own session, old, and lost its update without an identifier | VERIFICATION.md, "Final verification of RC2, round 3 (N1)"; `continuation-test` R13; `model_check.py` (the sets with a PTS gap and a seq item, mutation `old_instance_repeats_getdifference`) |
| V27 | — | The final verification of RC2, round 3 (open items): an instance, which requests `getDifference` from the QTS of the cut state below its own QTS (the next instance until its authorization, the old instance after the cut), skips the updates with QTS of the answer, which it applied before (the next instance delivered one again after every such `getDifference`, also when its authorization came during it); the journal of the relay keeps exact copies, at most 100000 and 64 MiB, and after the commit a journal, which didn't keep a copy, keeps the old instance open until the next instance is authorized or failed twice, at the latest by its lifetime (report 4.8 row 8; error 409 of the check before its close); the ThreadSanitizer reports at the close of an instance are two harmless races of vanilla TDLib, whose premises `handover-test` checks; W20 asserts the removal of a pending update of an inaccessible channel by its line | VERIFICATION.md, "Final verification of RC2, round 3 (open items)"; `continuation-test` W26b, W29, W20; `relay-test`; `handover-test`; handover/README.md, "ThreadSanitizer" |
| V28 | — | The final verification of RC2, the residue of round 3 (F4, C1; replaces the limits of V25 and V26): a container with an old seq is told by its seq, not by its session: an instance remembers the seqs, which a `getDifference` passed without their containers, and in a hot handover processes each of them once from any session, so a callback query on a session of B, which continues nothing, isn't lost, a repeat of a received container is dropped, and no `getDifference` is repeated for the limit of I6; the operations on the table of the handed over sessions use only the records of their bot | VERIFICATION.md, "Residue of round 3"; `continuation-test` W31, W31b, W32, W32b, W32c, R11-R13; `model_check.py` (`REPLACED_SETS`); `relay-test`; the rule in normal work is a deferred option (`test/handover/model/README.md`, "The race in normal work") |
| V29 | — | The answer to the repair of one PTS (v10.3.7): it can be the only copy of its update, because the server considers it as handed over, so td-patch 0005 processes it with the PTS, which the server returns with it, also a late one, instead of rejecting it by the order of the identifiers, and the clean point of the relay waits for a running repair (4.12 p. 2 for `getDifference`) | VERIFICATION.md, "The answers to repairs"; `wire-test` S14, S18; `continuation-test` W38, W38b, W38c, W39 |
| V30 | — | The review of v10.3.7: with session continuation V1 reserves no main session of a bot with `session_count` 2. B takes A's `#0` over instead of opening one more, so A and B together stay within 2; with the reserve A opened `#1` only for the pause, B didn't continue it, and what Telegram assigned to it, until its key was dropped, was lost. The reset of `xkeep_temp_auth_keys` causes the postponed `auth.dropTempAuthKeys` instead of a poll | `test/restart/continuation_test.py two_sessions`; `continuation-test` W37c; VERIFICATION.md, "The review of v10.3.7" |
| V31 | — | The delivery during the wait for `#0` (after v10.3.7): the exclusion of `#0`, the start of the relay and the wait for both facts are a part of Preparing, in which nothing is delayed, and not of Pausing, whose start delays `getUpdates` and pauses the webhook. The facts and the cut are the same: v10.3.6 added the wait to the pause, which lasted for milliseconds before, so updates waited for the slowest query of `#0`, up to 10 seconds in production | VERIFICATION.md, "The delivery during the wait for the main session `#0`"; `test/restart/continuation_test.py slow_query` and the scenarios after it |
| V32 | — | An update older than all updates, which a main session remembers, doesn't fail the session (after v10.3.8): it is acknowledged at once, skipped and logged. At the cut the old instance opens its connections anew, Telegram sends its unacknowledged updates again, and the session, which TDLib opened instead of the failed one, got no updates, while Telegram went on sending them to the failed one | One confirmed loss of a message in 27 handovers of v10.3.7; [VERIFICATION.md](../../VERIFICATION.md#old-updates-which-telegram-sends-again). Not adopted: to process the old update by its identity (it saves nothing at the ages of production), a new temporary key after a failure (it loses more, if a session fails right before the cut), `destroy_session` and one session for all updates (they need live tests) |
| V33 | Every TDLib update after S is buffered until the commit (sections 5.1, 6.1) | Only the updates with QTS, which the gate of A drops after the commit, are buffered (after v10.3.8). A handles the others at once, because it handles them after the commit and after a cancel anyway | TDLib sends the updates about a chat or a user before the answer, which needs them, and the answers weren't buffered: an answer about an unknown chat between S and the commit failed a `CHECK`, and the process crashed (once in 27 handovers of v10.3.8 in production); [VERIFICATION.md](../../VERIFICATION.md#answers-of-tdlib-in-the-cut). Not adopted: a queue of the updates and the answers (it delays every answer, also until the deadline of 2 s before a cancel) |

Not adopted: a client opt-in for bots with `session_count < 2`; V16 applies the flag to them instead (the production
bot has `session_count = 20`, measured `evidence/live-2026-12-07/console/prod-stage0-20261207-214201.out`).

### The sensor of updates by level

Where an update of a bot can be lost or repeated, and what each level logs about it, with the rules, which keep the
sensor invisible: no allocation, lock, system call, actor message or log line per update; only values at hand (no extra
clock reads, no `to_string`); lines only on rare paths (a close, a drop, an anomaly), each bounded and rate-limited; no
change of any decision; no content, only identifiers, PTS/QTS, counts, kinds, sizes and times.

| Level | Where (thread) | What is logged |
|---|---|---|
| 1, MTProto | `SessionConnection` and `Session` (the main-session thread) | td-patch 0008: per main session plain counters of received, repeated, very old and too old updates, the maximum delay and `new_session_created`, and the unacknowledged count at the last close of a connection, in one line `Close <new\|continued> main session_id ...` at its close with the instance, a failure or an unparsed update; `Hand over` / `Continue session_id ...`; `Skip too old pushed ...` for every update older than all remembered ones, at most 20 lines a second |
| 2, parsing | `SessionCallback::on_update` in `TD/td/telegram/net/SessionProxy.cpp` (the same thread and stack as level 1; `SessionProxy` itself never sees pushes) | td-patch 0008: the count of updates, which can't be parsed; td-patch 0005: `Failed to fetch update: <error>, size <n>, constructor <0x...>` instead of a dump |
| 2, the relay | `Session::on_update` publishes, `UpdatesManager` takes the copies and the markers (td-patch 0008) | `Relay updates of the bot; wait for <n> relay markers`, `Reach the clean point ... after <n> relay markers; it waited for <what>`, `Subscribe to the relay ...: take <n> copies`, `Stop the relay ...` and at the close of each producer `Close the relay of updates of the instance: <n> copies of its pushes published, <n> of them after its close started; ...` (report RC2, 7.4) |
| 2.5, the close of Td | `Td::on_update` and `Td::on_result` after `Td::clear` (the Td thread) | td-patch 0005: `Drop pushed <kind> of <n>: ... after close` and the dropped result of `getDifference`, at most 20 lines a second; the pushes, which weren't logged, are counted in the next line or at the end of the close (`<n> more pushes dropped after close ...`); with the relay each of them was copied to B, which the counters of `Close the relay` show |
| 3, updates | `UpdatesManager` and `MessagesManager` (the Td thread) | td-patch 0005: the held updates at the close with every held message (`Drop held updates at close ...`), refused chains, answers to repairs with a later update (`Receive in the answer to the repair of PTS ...`), the outcome of every skipped message, edit and post by its identifier, and the summary of the known ones with those of channels separately (`<n> known, <n> of them in channels`); td-patch 0008: each `getDifference` and repair of one PTS numbered with its source and the kind of its result (`Run getDifference #<n> from <source>`, `Receive the result of getDifference #<n>: ...`, `Receive the result of the repair #<n> of PTS <PTS>: ...`) and the received update state (`Receive the update state with PTS <PTS>, ...`); with the tag `get_difference` at verbosity 2 also the identifiers of the messages of `getDifference` and of a repair |
| 4, Bot API | `Client` and `ClientManager` (the client scheduler) | the detector of missing messages with its first receipts and the queued bit (`already_queued`) and the cause `outgoing_unconfirmed` for a range, which can be the bot's own sends, which TDLib didn't confirm (report RC2, 5.1, 5.2), repeated queries (`Skip repeated ...`), messages and callback queries dropped while closing (`Dropped ... while closing`), the close of A (`Close retired TDLib instance ...`) |

Pushes, which Telegram routes to a session without a live connection, are invisible at every level; with continuation
they are delivered, if the session is continued.

#### Reading a missing message

For a message of a private chat or a basic group with the client identifier X (server message id X / 2^20), which a
bot didn't receive, the lines of all levels, with the tags `[#<bot id>.<n>]` of the old (`n`) and the new (`n + 1`)
instance, are read in this order:

1. Level 4: the line `Bot <id> is missing ...` of the detector names the range or X, its phase and cause
   (`tgbotapi_missing_messages_total`, [METRICS.md](../../METRICS.md#missing-messages)); `Dropped <n> received messages (X, ...) ... while closing` of the old instance
   means that it received X and dropped it at the close; an outcome line `Bot <id> handled message X received again by
   instance <n>: ...` tells what became of a repeat.
2. Level 2.5 of the old instance: `Drop pushed ... updateNewMessage with server message X ... after close` means that
   the push came after the close started; `<n> more pushes dropped after close ...` counts those, which weren't logged.
3. Level 3 of both instances: `Drop held updates at close ... server message X` (held at the close of A: with the relay
   B has its copy, look for X in the lines of B; without it only a `getDifference` of B can return it, which isn't
   guaranteed), the lines of td-patch 0005 about the skipped message X, the numbered `getDifference` and repairs, which
   ran around it, `Refuse to apply ... updates with PTS` and
   `Receive in the answer to the repair of PTS ... the update with PTS ...: updateNewMessage with server message X` (up
   to v10.3.6 `Reject repair of PTS ... with server message X`, a possible loss); with the tag `get_difference` at verbosity 2 the server message
   ranges of every `getDifference` and repair (`In get difference receive <n> messages (server messages <a>-<b>,
   ...)`), which show whether a `getDifference` covered X. The tag is enabled with the request
   `GET <statistics port>/?v=2&tag=get_difference` (with the token of the statistics page) before the restart and
   disabled with `?v=3&tag=get_difference`, its default verbosity INFO.
4. Level 1 of both instances: `Close <new|continued> main session_id ...` with its counts of received, repeated and
   too old updates and of unacknowledged messages at the last close of a connection, `Hand over session_id ...` and
   `Continue session_id ...` (whether the sessions of the old instance were continued), `Skip too old pushed ...
   updateNewMessage with server message X ...` (Telegram sent X again, long after its first copy), `Session failed: ...`
   (what Telegram sent to the failed session afterwards is lost), and the loss lines `Continued
   session_id ... was created anew`, `Don't continue session_id ...` and `Give up continued session_id ...`
   ([RESTARTS.md](../../RESTARTS.md), "Log messages").

A message, which no line names, was pushed to a session, which no instance received or continued (the invisible case
above), or `getDifference` didn't return it.

---

## 0. Verdict

### 0.1 The candidate as stated is unsafe

doc https://core.telegram.org/api/datacenter#parallel-sessions:

> "The client **must not** open more concurrent sessions towards the home DC than the number specified in **tmp_sessions** (which defaults to `1` if the flag is absent), otherwise the server will terminate all sessions an `AUTH_KEY_DUPLICATED` error, which will also invalidate the authorization key".

doc https://core.telegram.org/api/errors#406-not-acceptable:

> "opening additional parallel main sessions (i.e. multiple session_ids over the same authorization key, or multiple TCP connections to the main DC) is what triggers this error".

Today TDLib already opens N = session_count main sessions in each instance (code `TD/td/telegram/net/NetQueryDispatcher.cpp:239-262`).

- A byte copy of the database carries A's saved temporary key (code `TD/.../SessionMultiProxy.cpp:164`, `SessionProxy.cpp:130-141`).
- Each instance's watchdog deletes the other instance's temporary keys (code `TD/.../TempAuthKeyWatchdog.h:63-131`).

In this fork the penalty destroys data. TDLib logs out on the next 401 (code `TD/.../Session.cpp:934-972`). The Bot API then erases the webhook record and deletes the bot's database and files directories (code `BA/telegram-bot-api/Client.cpp:10389-10402`). This is exactly the "session kicked or deleted" outcome the owner feared.

### 0.2 A compliant refinement exists for bots with tmp_sessions >= 2

doc https://core.telegram.org/api/updates:

> "When using bot parallel sessions », each session shares the account's full authorization and may receive updates, all sharing the same pts/seq/qts sequence: each update will be delivered via only one of the currently active sessions, chosen randomly."

doc api/datacenter:

> "if **tmp_sessions** is greater than `1`, the client **must** enable Perfect Forward Secrecy for all of its sessions: each session binds its own temporary authorization key".

The refinement has four parts:

- every instance runs one main session per DC, so A + B = 2 <= N;
- each session binds its own temporary key;
- neither instance drops the other's keys during the overlap;
- the retired instance never moves the server-side state beyond the cut (acknowledged QTS).

TDLib patch 0003 provides all four.

### 0.3 Production evidence (indirect)

Bots get PFS only when session_count > 1 (code `NetQueryDispatcher.cpp:368-370`). The production export contains 36 lines from SessionProxy.cpp (measured: the production log export of 2026-12-07, component counts; not in the repository). Its WARNING lines `:137`, `:140` and `:268` exist only with temporary keys. This is indirect evidence that N >= 2. Stage 0 reads the `[session_count:N]` text itself (critic-protocol #9 accepted).

### 0.4 Sizes

- **TDLib:** +39/-9 in 6 files (measured: `git apply --stat handover/0003-hot-handover-sessions.patch`). No existing patch owns these files (code `BA/td-patches/*.patch`).
- **Bot API:** about +320/-20 lines (est., ±20%), plus about 500-650 lines of tests (est.). Not built yet; this is Stage 3.

### 0.5 Effect

- **Polling bots:** requests paused about 0.15-0.75 s and new updates paused about 0.2-0.8 s, with nothing lost, duplicated or failed (est., section 7).
- **Today:** 7 of 7 attempts were cancelled after 30.01-30.05 s, and each froze update delivery for 30 s (measured: the production report of 2026-12-07).
- **Webhook bots:** they additionally wait for their own handler to answer in-flight deliveries (section 6.8).

---

## 1. Facts the design rests on

| # | Fact | Tag |
|---|---|---|
| F1 | One permanent key and one AuthDataShared carry all sessions of an instance: main (session_count), upload (4/8), download (2/8) and download_small (2/8) | code `NetQueryDispatcher.cpp:239-262` |
| F2 | get_session_count() is the only source of main-proxy counts, for every DC | code `NetQueryDispatcher.cpp:240, 302-316` |
| F3 | session_count is set only from the server's tmp_sessions. The Bot API never sets use_pfs | code `ConfigManager.cpp:1219-1222`, `AuthManager.cpp:1532-1533`, `BA/.../Client.cpp:9769-9785` |
| F4 | A running instance re-applies session counts only when session_count or use_pfs changes, so xsingle cannot fix a running A | code `OptionManager.cpp:737-744` |
| F5 | Saved temporary keys exist only if session_count > 1 and the session is primary; with one main session a saved key is dropped | code `SessionMultiProxy.cpp:164`, `SessionProxy.cpp:130-141`; measured `evidence/wire_test.out` S8 |
| F6 | The watchdog sends auth.dropTempAuthKeys(except own main keys) | code `TempAuthKeyWatchdog.h:63-131`; doc method/auth.dropTempAuthKeys "Delete all temporary authorization keys except for the ones specified" |
| F7 | invokeWithoutUpdates is documented per connection | doc method/invokeWithoutUpdates "Invoke a request without subscribing the used connection for updates"; doc api/updates "Update events are sent to an authorized user into the last active connection" |
| F8 | setNetworkType(None/Other) closes only connections. Sessions, session_ids and in-flight RPCs survive; unacknowledged queries are re-checked, not resent | code `StateManager.cpp:34-48`, `Session.cpp:316-330, 679-700`; measured S3 |
| F9 | getDifference with a QTS acknowledges QTS events, and acknowledged events are deleted | doc https://core.telegram.org/api/end-to-end "acknowledged ... implicitly by a call to updates.getDifference (the value of qts passed, not the final state). All messages acknowledged as delivered by the client ... may (and will) be deleted from the server." doc api/updates: qts is used for "Secret chats & bots" |
| F10 | Message boxes are trimmed by size, not by acknowledgement | doc api/updates "Very old messages with a pts < (latestPts - size) will be deleted from a message box" ... "usually very large, ... 5000000 for the common message box" |
| F11 | For bots, PTS and QTS saves are delayed by up to 0.05 s after the acknowledgement | code `UpdatesManager.cpp:570-634`, `UpdatesManager.h:165`; measured S10 (unpatched: pts 102/qts 52 in the file 24 ms after 103/53 were applied) |
| F12 | setDatabaseEncryptionKey("") reindexes td.binlog (flush, sync, rename) before it answers. It does not flush UpdatesManager's delayed values | code `Requests.cpp:2053-2056`, `ConcurrentBinlog.cpp:80-83`, `Binlog.cpp:308-312, 633-690` |
| F13 | x-options persist in the binlog. Hooks run only after Td init | code `OptionManager.cpp:388-405`; measured S9 |
| F14 | All Clients and ClientManager run on one scheduler. The TQueue is global per bot; a push wakes only the pushing Client's long poll or webhook | code `ClientManager.cpp:190`, `ClientParameters.h:38`, `Client.cpp:18839-18850` |
| F15 | Client queues wait for TDLib requests that may need the network: getCallbackQueryMessage, getRepliedMessage, sticker sets | code `Client.cpp:18945-18998, 19781-19817` |
| F16 | With PFS, any 401 on a main session other than AUTH_KEY_PERM_EMPTY logs out. This is true today as well | code `Session.cpp:934-967` |
| F17 | TDLib has bot-specific branches for session_count > 1: differenceTooLong is not an error there; updatePtsChanged resets pts to 1 | code `UpdatesManager.cpp:2168-2175, 4608-4618, 3056-3066` |
| F18 | The bot is almost never idle: 1-110 active requests at 15-s samples; URL videos stay active 20-60.9 s | measured: the production report of 2026-12-07 sections 01-04 |

---

## 2. The design in one page

### 2.1 Timeline

```
t0  ClientManager: Pausing (getUpdates held, other methods -> A)
    A: answers the parked long poll; pauses the webhook; getOption(session_count)
       hot iff --tdlib-restart-hot-handover && the start setOption(xsingle) succeeded && N >= 2   [else cold, unchanged]
       (superseded by V2 and V16: decided in Preparing; with the flag always hot, cancelled if an option failed)
       hot Pausing does not wait for 0 active requests
t1  A Paused -> ClientManager Draining (ALL requests held) -> A.continue_restart; cut deadline = t1 + 2 s
    A: setNetworkType(None)
    A: wait until now >= max(network-off answer, last TDLib update) + 0.1 s          [quiet: no update mid-processing]
    A: setOption(xkeep_temp_auth_keys=true); setOption(xinvoke_without_updates=true)
       TDLib hook (0003): save the delayed PTS/QTS now, stop saving, cap the acknowledged QTS at the saved value
       == the xinvoke answer is the cut S; from now on A buffers every TDLib update ==          [V33: only with QTS]
    A: setDatabaseEncryptionKey("")  (binlog barrier)
    A, file-GC scheduler: copy td.binlog -> the other slot (tmp + fsync + rename), size/mtime check (redo once)
    A, file-GC scheduler: write dir_/db (tmp + fsync + rename + dir fsync)  == COMMIT ==
       any failure before COMMIT: cancel = options -> empty (TDLib saves again), replay the buffer normally, network on
    A: is_retired_; replay the buffer through the gate; WebhookActor hangup; setNetworkType(Other); P2 ok
t2  ClientManager: old_client_ = A; client_ = B (successor, pointer slot; xsingle=true, xkeep=true, xinvoke=empty)
    webhook restore -> B; held queries -> B (FIFO); restart counted; state None; global slot released; dedup on
t3  A: finishes its in-flight requests (wrapped, gate on, saves nothing, acknowledges QTS <= S)
    A closes when idle, or after 3600 s
t4  A hangs up -> B.on_predecessor_closed -> xkeep empty -> B's watchdog drops A's stale key (<= 5 s)
    malloc_trim; dedup: B only checks and erases, TTL 24 h
```

### 2.2 Why each step is there

- **Quiet period:** ensures no received update is half-processed at S (est.).
- **Hook:** makes the saved state exactly the state at S (measured S10).
- **Barrier:** makes the file complete.
- **Size check:** prevents a torn tail.
- **Pointer write:** the only irreversible step, so it is last.

Offline, the whole cut took 0.106-0.108 s: network off under 1 ms, quiet 0.101 s, options under 1 ms, barrier about 2 ms, copy about 1 ms for 14.6 KB. The successor was authorized 1.7-2.4 ms after creation (measured `evidence/dryrun.out`).

---

## 3. TDLib td-patch 0003 (measured +39/-9, 6 files)

File: `handover/0003-hot-handover-sessions.patch`. It has a description header in td-patches format and applies with the repository's CMake mechanism. On a scratch copy of the repository, CMake printed "Applied .../0003-hot-handover-sessions.patch to TDLib sources" and rebuilt 42 files in 173 s with 0 warnings. A reverse check makes CMake skip the patch once applied (measured `evidence/cmake-build-run.out`, `build.log`, `evidence/apply_check.out`). clang-format with TDLib's style changes nothing. With all x-options unset, behavior is identical to today: the unpatched baseline checks pass with the patched binary.

### 3.1 NetQueryDispatcher.cpp (+5/-2): xsingle_main_session

- get_session_count() returns 1 while xsingle is set.
- get_use_pfs() and is_premium keep reading the raw session_count. PFS stays on and the file session counts are unchanged.
- The bot branches that read session_count are unchanged (F17).

Measured, S5 with session_count = 4 and xsingle set:

- getOption still returns 4;
- one main session;
- no warning;
- all main queries use temporary keys.

### 3.2 Session.cpp (+12/-3): xinvoke_without_updates wrapper

On primary sessions every query except auth.bindTempAuthKey is prefixed with 0xbf9459b7. The decision is made at send time.

Measured:

- S2: 4/4 queries wrapped, innermost.
- S3: runtime switch plus reconnect; msgs_state_req instead of a resend.
- S10: the retired getDifference is wrapped.

### 3.3 TempAuthKeyWatchdog.h (+3): xkeep_temp_auth_keys

While the option is set, dropTempAuthKeys is postponed.

Measured:

- S7: nothing for 12 s; after clearing, the call goes out after 3.08 s.
- S6: the control case drops within 3 s.

### 3.4 UpdatesManager.h/.cpp (+13/-4) and OptionManager.cpp (+6): retirement (new in v2)

```cpp
void UpdatesManager::set_retired(bool is_retired) {
  // the saved state is copied for another instance of the bot, which will receive all updates after it
  timeout_expired();                                  // save the delayed PTS and QTS now
  retired_qts_ = is_retired ? max(qts_manager_.db_pts(), 0) : -1;
}
// run_get_difference:  int32 qts = retired_qts_ >= 0 ? retired_qts_ : get_qts();
// confirm_pts_qts:     send(pts, retired_qts_ >= 0 ? retired_qts_ : qts);
// save_pts / save_qts: ... && retired_qts_ < 0
// OptionManager::on_option_updated: case 'x': "xinvoke_without_updates" -> td_->updates_manager_->set_retired(value)
```

Why PTS is not capped: the docs tie acknowledgement and deletion only to QTS (F9). Message boxes are trimmed by size, 5,000,000 for the common box (F10). Capping PTS would make each of A's gap fills refetch everything since S.

Measured in S10, with the fake DC answering and pushing:

| Check | Patched | Unpatched |
|---|---|---|
| Saved state 24 ms after setOption, before the barrier | pts 103 / qts 53 | pts 102 / qts 52 |
| Saved state after 2 more updates | stays 103 / 53 | 104 / 54 |
| QTS passed by the retired instance's getDifference after applying 54 | 53 | 54 |
| Clearing the option resumes saving (105/55) | yes | yes |

The table shows that the cap and the frozen state work. It also shows that without the flush the copy could miss the last state (F11).

### 3.5 Offline wire test totals

- Patched: 31/31 baseline and 16/16 patch checks.
- Unpatched with `--expect-unpatched`: 31/31 baseline pass and 16/16 patch checks fail, so the checks detect a missing patch.

(measured `evidence/wire_test.out`, `evidence/wire_test_unpatched.out`)

### 3.6 CMake guard (`stage3/guard.cmake`, 13 lines)

It requires both markers, `"xsingle_main_session"` and `retired_qts_`. Results: patched PASS, unpatched FAIL, partially patched FAIL, no patch file PASS (measured `evidence/guard_test.out`).

Stage 3: the guard is in `BA/CMakeLists.txt`, unconditional (V9), with markers of td-patches 0003 and 0004; `stage3/guard.cmake` is the superseded draft.

---

## 4. Bot API changes (about +320/-20, est.)

The per-site list is in appendix C. In short:

- **Start policy:** with the flag on, every instance sets xsingle=true, xkeep = successor ? true : empty, and xinvoke = empty, before setTdlibParameters.
- **Guard:** hot iff the flag is on, the start setOption(xsingle) succeeded, and raw session_count >= 2. Otherwise the cold path runs, byte for byte as today. (Superseded by V16: with the flag every restart is hot, and a restart is cancelled if an option failed at the start; without the flag the cold path runs, byte for byte as before.)
- **Hot cut:** reuses GoingOffline and Offline with a 0.1-s quiet period and a 2-s deadline, then Retiring (S, buffer, barrier, copy, pointer = commit), then retired.
- **Gate:** at Client::on_update entry (section 6.2), with a static_assert on UpdateType::Size == 29.
- **Dedup:** per bot, for channel and supergroup messages and for polls (section 6.3).
- **Wakeup forwarding:** A's forwarded updates wake B.
- **Slots and pointer:** only database_directory alternates, between dir_ and dir_/1/. cert.pem, files_dir_ and the logout rmrf stay at dir_.
- **ClientManager:** old_client_ plus a link-token bit. The hot switch reuses finish_restart (webhook restore first, then the held queries). The global slot is released at the switch, with one handover per bot. A successor that fails is recreated at once. ClientInfo is erased only when both instances are gone.
- **Timeouts:**
  - the drain timeout bounds Pausing (default 30 s, unchanged meaning);
  - RESTART_HOT_CUT_TIMEOUT = 2 s;
  - RETIRED_INSTANCE_MAX_LIFETIME = 3600 s, because failing an in-flight request would break the requirement; the bound only catches stuck requests.

Reused unchanged:

- restart selection, cooldown and backoff;
- restart_queries_ with its limits;
- Pausing (long-poll answer, webhook pause, generations);
- WebhookActor pause and hangup;
- the webhook restore builder;
- BotStatActor and BotMetrics; two instances add up per bot (code `BotMetrics.cpp:133-148`).

---

## 5. State machines

### 5.1 ClientManager (per bot)

| State | Routing | Events |
|---|---|---|
| None | client_ | check_restarts → Pausing. Not selected while old_client_ is alive |
| Pausing | getUpdates held; others → A | P1 ok → Draining. P1 error → None (cancel, backoff 300 s × failures) |
| Draining | all held (up to 10000, then 429) | P2 ok and A retired → hot switch (section 2) → None. P2 ok, not retired → Closing (cold, unchanged). P2 error → None (cancel; held → A) |
| Closing | all held | cold path unchanged |
| (A draining, overlapping None) | → B | A hangs up → B.on_predecessor_closed, malloc_trim, dedup TTL. B hangs up and not closing → recreate the successor at once. Shutdown → close both; erase when both are gone |

### 5.2 Client A (old instance)

| State | Action | Exit |
|---|---|---|
| Pausing (hot) | Long-poll answer, webhook pause, getOption | Drain-timeout deadline → cancel; ready → Paused |
| Paused | wait | continue_restart → Draining |
| Draining (hot) | setNetworkType(None) at once | GoingOffline |
| GoingOffline | wait for the answer | ok → Offline; error, or cut deadline → cancel (network on) |
| Offline (hot) | quiet 0.1 s after the answer and after the last update | cut deadline → cancel; quiet → send both options → Retiring |
| Retiring | xinvoke answer = S, buffer on; barrier; copy and pointer | any error before the commit → cancel (reset options, replay buffer normally, network on, webhook resume); commit → Retired |
| Retired | gate on; serves only in-flight work; saves nothing; acknowledges QTS <= S | idle or 3600 s → td_api::close → stop → hangup. logOut/close requests can't reach A (they are routed to B) |

### 5.3 Client B (successor)

- Created on the pointer slot with successor options. Options set before setTdlibParameters run before any session (code `Td.cpp:860-873, 914-916`).
- Authorized from the binlog in ms. Its first network call subscribes it, and TDLib runs getDifference from S (code `UpdatesManager.cpp:1851-1893`; `Session.cpp:703-714`).
- on_predecessor_closed → xkeep empty.

---

## 6. Cut protocol and the exactly-once argument

### 6.1 The cut S = the setOption(xinvoke) answer

**I1.** TDLib saves PTS/QTS at the hook and never after it (measured S10). The copy is that state plus channel PTS. Channel PTS may still be saved after S, but channel-box updates after S go through dedup, so either way is safe.

**I2.** Updates and results reach the Client through one ordered callback stream (code `Client.cpp` TdCallback → send_closure_later).

- Every update received before the answer is pre-cut and is handled normally by A. Its PTS/QTS are in the copy, so B does not refetch it. Items still in Client queues finish after the network is back.
- Every update after the answer is post-cut. It is buffered until the commit and then gated. (V33: only the updates with
  QTS are buffered, because only their delivery depends on the commit; A handles the others at once.)

The quiet period rules out an update whose processing in TDLib straddles S (mailbox race, est.).

### 6.2 Gate in A after the commit (traced origins)

| td_api update (Bot API type) | TDLib origin | Class | Action in A |
|---|---|---|---|
| updateNewMessage / updateMessageEdited, private or basic group | updateNewMessage/updateEditMessage (PTS) | common box | forward via dedup (V17; designed as "drop; B gets it from S", refuted in section 6.7) |
| the same, supergroup or channel | updateNewChannelMessage/updateEditChannelMessage (channel PTS) | channel box | forward via dedup |
| updatePollAnswer | updateMessagePollVote, qts (tl:419) | QTS | drop |
| updateChatMember (my_)chat_member | updateChatParticipant/updateChannelParticipant/updateBotStopped, qts (code `DialogParticipantManager.cpp:1620-1777`) | QTS | drop |
| updateNewChatJoinRequest | updateBotChatInviteRequester, qts | QTS | drop |
| updateChatBoost | updateBotChatBoost, qts (code `BoostManager.cpp:505-520`) | QTS | drop |
| updateMessageReaction(s) | updateBotMessageReaction(s), qts (code `UpdatesManager.cpp:3295, 3324`) | QTS | drop |
| updateBusinessConnection | updateBotBusinessConnect, qts (code `BusinessConnectionManager.cpp:1020-1035`) | QTS | drop |
| updateNewBusinessMessage / Edited / Deleted | updateBotNew/Edit/DeleteBusinessMessage, qts | QTS | drop |
| updatePaidMediaPurchased, updateManagedBot, updateNewGuestQuery, updateUserSubscription | updateBotPurchasedPaidMedia, updateManagedBot, updateBotGuestChatQuery, updateBotStarsSubscription, qts (code `UpdatesManager.cpp:3229-3403`) | QTS | drop |
| inline query, chosen result, callback (3 kinds), shipping, pre-checkout, custom event/query | updateBot* without pts/qts (tl:382-511) | unsequenced | forward and wake B |
| updateStopMessageDraft | updateUserTyping push, or a local echo of A's own request (code `DialogActionManager.cpp:125-137, 405-418`) | unsequenced | forward and wake B |
| updatePoll | updateMessagePoll, plus messages and local timers (code `PollManager.cpp:495-508, 2556`) | multiple origins | forward via dedup |
| all others (users, chats, send results, files, ...) | state | | pass; A needs them for its in-flight requests |

### 6.3 Dedup

- One object per bot, shared by A and B on one scheduler, so no lock is needed (F14).
- During the overlap both instances insert `key → instance`. An update is skipped only if the other instance inserted the key. After A closes, B only does check-and-erase, with a 24-h TTL. The set therefore holds only overlap entries (est. thousands).
- Message key: `chat_id:message_id:edit_date:hash(to_string(content))`. Including the content removes the 1-s edit_date collision (critic-protocol #10).
- Poll key: `poll_id:hash(to_string(poll))`.

### 6.4 Acknowledgement

A passes QTS <= S in every getDifference and ConfirmPtsQts (measured S10). So no QTS event after S is deleted before B fetches it (F9), whatever the timing of B's start. The live run with `--successor-delay=2` and the block/unblock prompt checks this.

### 6.5 Requests

- Each HTTP query lives in exactly one Client: A until P1, held during the cut, B after P2.
- A answers its own in-flight queries in the same MTProto sessions (F8), so no RANDOM_ID_DUPLICATE side effects are introduced. TDLib already retries that error (measured: the production report of 2026-12-07: 84 delays, 0 failures).
- A never logs out (code `NetQueryDispatcher.cpp:313-333`).

### 6.6 Session budget

- At most 2 instances per bot, each with 1 main session per DC: 2 <= N on every DC. TDLib already opens N per DC today (F2).
- File sessions double during the overlap. Whether the server counts them is unknown (est.; the earlier "measured" claim was withdrawn). The E1 soak with `--upload-every` checks it.

### 6.7 Subscription semantics: hard gate E4 (corrected; the premise refuted in production)

- **Per connection, as documented (F7):** after S, A's reconnected connection is unsubscribed. A sees only pushes resent from its session queue, which are pre-S in server order but post-S in A's order. The gate drops them and B fetches them from S.
- **Per session:** A would keep receiving about half of the pushes. B notices a missing update only when its next update in that sequence arrives (0.7-s gap timer) or at its 300-360-s ping (code `UpdatesManager.cpp:3150-3161`, `OnlineManager.h:37`). Nothing is lost, thanks to the QTS cap, but delays could reach minutes. That breaks the requirement, so E4 must report per connection.

The make-before-break contingency of v1 is removed.

**Correction after production (v10.3.2).** Updates are delivered per session, randomly among the active main sessions:
"each update will be delivered via only one of the currently active sessions, chosen randomly" (doc
https://core.telegram.org/api/datacenter). E4 passed only on a test bot with `session_count` 0, whose A ran 1 main
session with `--ignore-session-limit=1`, and with channel posts, which have their own boxes and were deduplicated
(measured `evidence/live-2026-12-07/summary-subscribe-1796674169.txt`: "A ran although the server allows 0 main
session(s)"). In production a bot with `session_count` 20 had 19 main sessions in A and 1 in B after the switch;
`invokeWithoutUpdates` on A's queries didn't take A's sessions out of the push routing, so A kept receiving a part of
the updates, the PTS stream of the common box split between the instances, and both ran `getDifference` about once a
second during the overlap. In 11 hours 886 messages of private chats and basic groups were missing, 97% of them during
an overlap (the owner's logs, analysed offline, not in the repository):

| Cause | Messages | Mechanism |
|---|---|---|
| `overlap`, `retired_drop` | 587 | A's TDLib delivered the message, and A's gate dropped it by design (section 6.2); B never received it |
| `overlap`, `unseen` | 276 | A held the update after a gap of PTS, and the answer of its own `getDifference` moved the PTS past it without the message, so TDLib skipped it silently (`MessagesManager::skip_old_pending_pts_update`); Telegram's answers of `getDifference` sometimes omit a message, which was already pushed |
| `normal`, `unseen` | 23 | the same in a single instance (rare) |

A's acknowledgement of PTS isn't the cause (PTS stays uncapped, section 3.4), nor are the detector or failed sends.
Since then A handles new and edited messages of all chats and HandoverDedup delivers each one once, if both
instances receive it in the same state (section 6.2, V17; an edit during the overlap can make a duplicate, section 6.8,
case 9), and td-patch 0005 delivers a message, which TDLib skipped after `getDifference` (`BA/td-patches/README.md`).
The QTS-class updates are still dropped by A: the QTS cap makes B receive them with its `getDifference`, so none is
lost, but the delay of the "Per session" bullet above applies to them (section 6.8, case 10). During the overlap B runs
`getDifference` about once a second (est.: the gaps of PTS, which the pushes to A leave), so it fetches them within
about a second; an update pushed to A shortly before A closes waits for B's next update of the QTS sequence (0.7-s gap
timer) or its periodic check, up to minutes for a quiet bot. This delay is accepted for this release: the requirement
of the "Per session" bullet isn't met for the QTS-class updates.

### 6.8 Residual cases (documented)

1. **Unsequenced updates pushed while no connection is subscribed.** Between A going offline and B subscribing (about 0.1-0.5 s, est.) they depend on the server. Today's cold restart has a longer window.
2. **A cancel after S.** Post-S updates are buffered and replayed normally, so nothing is lost. A crash before A's next acknowledgement would refetch them (rare, est.).
3. **differenceTooLong or updatePtsChanged in B's catch-up (F17).** The same updates would be skipped by today's cold restart too, because after A closes they are reachable only through B's getDifference. The hot design does not increase this exposure, and the gap is shorter. It is detected: log and alert strings, harness fail patterns, open question 4.
4. **Webhook bots.** The pause waits until the bot's handler answers in-flight deliveries (code `Client.cpp:8663-8669`, `WebhookActor.cpp:355-397`). The sub-second guarantee is stated for polling bots only (Stage 6).
5. **Stale allowed_updates in A** for forwarded updates if the bot changes allowed_updates through B during the drain (est., negligible). Deduplication isn't affected: an instance remembers an update only when it adds it to the update queue, so an update, which A filters out with its stale mask (or never finishes), is delivered by B.
6. **A 401 in either instance destroys the shared key** (F16). Same as today; the overlap adds no new 401 source.
7. **A answers from its state at the cut while it gets the requests (V15).** After the commit A's connection is
   unsubscribed (section 6.7) and its gate drops QTS-class updates (section 6.2), so the caches of A's Client (chat and
   supergroup membership, administrators, business connections) and of its TDLib change only through its own requests
   (in production A keeps receiving a part of the pushes, so they change through them too, section 6.7).
   B delivers the updates of its first getDifference before it reports `connectionStateReady`: TDLib applies the
   difference before `StateManager::on_synchronized(true)` (code `TD/td/telegram/UpdatesManager.cpp:2366`, in
   `after_get_difference`), and `StateManager::loop` flushes the higher state 0.05 s later (code
   `TD/td/telegram/StateManager.h:74`, `TD/td/telegram/StateManager.cpp:155`). So requests are routed to B no later
   than B receives its first update for the bot, before the update is filtered by `allowed_updates` and added to the
   update queue (code `BA/telegram-bot-api/Client.cpp:19266`). The routing closure reaches `ClientManager` before the
   bot can receive that update, because B resolves the routing promise before it adds the update and wakes the long
   poll or the webhook, and all Clients run on one scheduler with `ClientManager` (F14); so a request, which the bot
   sends in reaction to an update of B, is answered by B. Residual: a request, which the bot sends before B's first
   update on knowledge from elsewhere, is answered from A's state. Example: an operator re-adds the bot to a supergroup,
   which it had left, after the cut and tells the bot through its own channel to post there; A's cache still says
   `left`, so `sendMessage` fails locally with `403 Forbidden: bot is not a member of the supergroup chat` (code
   `BA/telegram-bot-api/Client.cpp:9605`), where B could succeed. The window is at most 5 s; B connected 0.6-1.1 s
   after the cut in the live tests of 2026-12-10 (measured, before routing at the first update).
8. **Concurrent requests to one chat across the routing switch (V15).** Within one instance TDLib sends the messages of
   a chat in order: per-dialog chains `ChainId(dialog_id, content type)` (code
   `TD/td/telegram/MessagesManager.cpp:21443`, `:31419`) enforced with `invokeAfterMsgs`. A and B have independent
   chains on different connections, and at the routing switch both are online. So of two requests to one chat, which
   the bot sends without waiting for the answer to the first one, the first can go to A and the second to B, and B's
   message can reach Telegram first, for example while A resolves the chat or still reconnects. Nothing is lost,
   duplicated or failed; a bot, which waits for each answer, isn't affected. Not prevented (est. rare: the bot must
   pipeline requests to one chat at the instant of the switch); deferring the switch while A has queued or pending
   send-message queries, still bounded by the 5-s timeout, would prevent it.
9. **A message edited during the overlap (V17).** HandoverDedup compares a message by its chat, identifier, edit date
   and type of content (code `BA/telegram-bot-api/Handover.cpp`, `get_message_dedup_key`), so the copies of the two
   instances match only if both received the message in the same state; `getDifference` returns a message as it is
   now. A message, which one instance received before an edit and the other one after it, is delivered twice as
   `message`, the second time with the edit, and the `edited_message` of the edit isn't delivered. Two edits of a
   message with the same type of content in the same second have the same key: the second one is delivered twice, if
   one instance handles both before the other one, or not at all, if the other instance handles it first and the first
   instance never receives it (measured offline: `BA/test/handover/handover_test.cpp`, `test_dedup`). Since V17 this
   applies to private chats and basic groups too, where users edit their own messages. Est. rare: the edit must come
   between the push to one instance and the `getDifference` of the other, about a second during the overlap. Keying a
   new message without its edit date would remove the duplicate, but lose the edit, if only the instance, whose copy
   is skipped, received it; not done.
10. **QTS-class updates pushed to A (V17).** A drops them, and B fetches them with its next `getDifference` (QTS cap,
    section 6.7): within about a second during the overlap, but up to minutes for an update pushed to A shortly before
    A closes, until B's next update of the QTS sequence or its periodic check (est.). Accepted for this release.

---

## 7. What the bot observes (polling; est. unless marked)

| Phase | Duration |
|---|---|
| Pausing | ≤ 0.05 s poll plus the getOption round trip (ms) |
| Cut | network-off answer + 0.1 s + options + barrier + copy + pointer ≈ 0.11-0.2 s (measured offline 0.106-0.108 s; live binlog size and fsync est.) |
| B open | ms (measured 1.7-2.4 ms) |
| B connect | PFS handshake + bind + initConnection ≈ 0.1-0.5 s |

- **Requests:** held about 0.15-0.25 s, then queued in B until it connects. Maximum pause about 0.25-0.75 s.
- **Updates:** the TQueue backlog is served by B at once; new updates follow after B's getDifference, about 0.3-0.8 s.
- **A's in-flight requests:** about 0.15 s offline plus up to 0.7 s of gap fill.
- **Live pass target:** request and update pause ≤ 1.0 s.

---

## 8. Failure handling

| Failure | Result |
|---|---|
| Guard false | cold restart, unchanged |
| Pausing deadline, setWebhook/logOut/close in Pausing | existing cancel paths |
| network-off error, no quiet period, cut deadline (2 s) | cancel (network on) |
| setOption error, barrier error, copy error (redone once), pointer error | cancel: options → empty, buffer replayed, pointer unchanged (measured: dryrun "a failed pointer write cancels the handover; A stays active", "the cancelled retirement is undone in A") |
| B init failure or hangup during the drain | recreate the successor at once on the pointer slot |
| A exceeds 3600 s | A closes; its remaining requests get the closing error |
| logOut/close after the switch | go to B; when B is closed, ClientManager closes A too (its remaining requests fail); a real key loss reaches A as a 401 and A skips the cleanup |
| SIGKILL at any moment | restart opens the pointer slot: before the commit that is A's state; after it, S or B's later state. The start policy resets the persisted x-options (measured S9) |
| Power loss | pointer, copy and directory are fsynced; binlog durability as today |
| Downgrade with db=1 | documented: copy dir_/1/td.binlog back before downgrading, or normalize on a clean close (+6, est.) |

---

## 9. Metrics, logs and alerts

New WARNING log lines:

- `Hand over bot <id> to a new TDLib instance: cut in <s> s`
- `Retired TDLib instance of bot <id> closed after <s> s: <n> requests finished, <d> updates dropped, <f> forwarded, <k> duplicates skipped`
- `Cancel graceful restart ...` (existing)

The existing restart metrics count hot handovers, and the gate's drops count as filtered.

Alert on any of these strings:

- `AUTH_KEY_`, `Logging out`, `Invalidate main key`, `Destroy auth key`
- `Truncate`, `CRC`
- `from on updates_differenceTooLong`, `from updatePtsChanged`, `PTS changes from`, `PTS decreases from`

---

## 10. Tests

### 10.1 Done (measured)

| Test | Result | File |
|---|---|---|
| Wire test S1-S10 | 31 baseline + 16 patch checks; unpatched fails all 16 | `evidence/wire_test.out`, `evidence/wire_test_unpatched.out` |
| Harness selftest | 32/32 (new checks: QTS gate, prompted-but-missing, evidence minimum, x-option results, catch-up log line) | `evidence/selftest.out` |
| Dryrun | 3 hot handovers plus 1 cancelled, 35 checks, 0 failed; RESULT: PASS | `evidence/dryrun.out` |
| CMake-built harness dryrun | PASS | `evidence/dryrun-cmake.out` |
| CMake guard | 4/4 | `evidence/guard_test.out` |
| Compile | all changed files with build-pr3 warning flags, 0 warnings; files including the changed header, 0 warnings | `evidence/offline_results.txt` |

### 10.2 To write in Stage 3 (offline, `test/restart`)

Regression:

- the 18 existing scenarios with the flag off, and again with the flag on but the guard false.

New scenarios, with fake session_count = 4:

- hot_inflight
- hot_polling_pending (2 handovers, every queued update once and in order)
- hot_long_poll
- hot_webhook (including a self-signed certificate; cert.pem and webhooks_db survive)
- hot_queue_needs_network: the test hook keeps a new_message_queues_ entry pending across the cut; no request is held longer than 2 s and the item is delivered once
- hot_cut_failures: inject network timeout, setOption error, barrier error, copy-changed, pointer error; each cancels, A is unchanged, the pointer is unchanged, the options are reset
- hot_cut_deadline
- hot_kill_* in each phase, including between the pointer write and P2: authorization from the pointer slot, no TQueue loss, x-options reset at start
- hot_setwebhook_/getupdates_allowed_updates_/logout_/close_ during Pausing, during the cut and during the drain
- hot_restart_twice and hot_restart_all with 3 bots while A drains: the global slot is free, the per-bot exclusion holds
- hot_successor_failure: recreated at once with successor options; a webhook bot gets updates again without any request
- hot_local_mode_paths
- hot_test_dc (`:T` directory)
- hot_restart_without_flag_after_db1
- hot_metrics_stats_shutdown with 2 authorized instances
- malloc_trim at A's hangup
- hot_guard: an instance started without xsingle stays cold
- hot_single_session: no `#i` in session names, `for temp auth key` present, no `[session_count` warning

Unit tests:

- the gate table: every UpdateType classified, with a switch and the static_assert
- the dedup set: overlap insert, other-instance skip, check-and-erase, TTL, edits within one second
- the wrapper bytes

`test_docs.py` must pass.

### 10.3 Live

See appendix B.

---

## 11. Live protocol (Stage 2 TDLib level; Stage 4 server level)

### 11.1 Setup

- **T:** the bot under test.
- **P:** the poster, using api.telegram.org.
- **U:** the owner, for manual messages, buttons and block/unblock.
- **C:** a channel with P and T as admins.
- **Optional G:** a supergroup with Bot-to-Bot mode.

### 11.2 Rates (below documented limits)

- P posts every 5 s, plus 4 posts around each cut: at most 16 per minute (doc https://core.telegram.org/bots/faq, 20 per minute per group).
- T: chat actions 1/s, a message every 10 s, an in-flight URL video or upload before each cut, probes every 50 ms from -1 to +2 s (getMe locally; testNetwork 4/s).

### 11.3 Logs

Events JSONL, summary and TDLib log (td_requests tag disabled; get_difference tag at verbosity 2).

### 11.4 Pass criteria

1. Every post exactly once and in order.
2. Every m<k>, b<k> and chat-member update exactly once.
3. Every in-flight request completes in A with exactly one channel copy.
4. 0 failed requests.
5. Pause ≤ 1.0 s, with at least 3 posts and 10 requests around each handover.
6. All handovers switched.
7. 0 AUTH_KEY, session or catch-up lines.
8. A closes before its timeout.
9. Every x-option is set.

Abort at the first AUTH_KEY_* line or logout.

---

## 12. Stages and gates

See appendix A.

- G0: N ≥ 2.
- G1: E1, E4 (per connection) and E2/E3 pass.
- G2: Bot API offline suite green.
- G3: server-level live tests pass.
- G4: 7-day canary clean.

---

## 13. Risks (highest first)

1. **Server rules differ from the docs:** file sessions counted, delayed enforcement. Mitigation: guard, one main session, 24-h soaks, abort criteria.
2. **The patch is missing from a build.** Mitigation: CMake guard for both parts and the `hot_single_session` test.
3. **Subscription is per session.** The E4 hard gate was meant to stop the rollout, but it passed only on a test bot with `session_count` 0 and channel posts; production showed random per-session delivery (section 6.7), which A's forwarding through dedup (V17) and td-patch 0005 handle.
4. **Multi-session catch-up anomalies (F17).** Detection only; the exposure equals today's cold restart.
5. **Lower main-session throughput** (1 instead of N) for flagged bots. Measure it in E1; variant: cap at N/2 (est.).
6. **Unsequenced updates in the unsubscribed window.** Same exposure as today, with a shorter window.
7. **Maintainers say binlog copying "has unpredictable effects".** tdlib/td#3199, quoted through a summarizer. Mitigation: quiescent cut, flush, barrier, size check, alternating slots, soaks.
8. **Memory:** two instances during the drain (up to 3600 s in pathological cases).
9. **Webhook bots** keep the handler-bound pause.
10. **Delayed watchdog sync in B** drops B's own file-session temporary keys once, which is existing behavior (measured S6 except-list = main keys).
11. **tmp_sessions drops to 1 during an overlap** (est., rare).
12. **Downgrade with db=1.**

## 14. Open questions

1. N for the production and test bots, and whether it is stable (Stage 0).
2. Subscription per connection or per session (E4). Answered by production: per session, randomly among the active main sessions (section 6.7).
3. Are a session's queued pushes resent to an unsubscribed reconnect? (E4c)
4. Do multi-session bots receive differenceTooLong or updatePtsChanged on short gaps? (get_difference log lines in E2/E3)
5. Does T receive P's channel posts? (E0)
6. Do file sessions count toward tmp_sessions? (E1 soak)
7. Live connect time of B with PFS.
8. If N < 2: the only compliant alternatives are no overlap plus random_id replay (TDLib does not expose random_id for bots), or session continuation. Both are much larger changes (official-docs section 7).

---

## 15. Disposition of the critic findings

### critic-protocol-tdlib

| # | Finding | Decision and evidence |
|---|---|---|
| 1 | QTS acknowledged beyond the cut | **Accepted.** doc api/end-to-end (F9); code `UpdatesManager.cpp:503-529, 2270-2280`. Fixed by the 0003 retire hook; measured S10 (the retired instance passes qts 53 after applying 54). Rejected sub-points: capping PTS, because only QTS is acknowledged (F9, F10); and keeping A offline until B is ready, which is unnecessary with a deterministic cap |
| 2 | xsingle only on B | **Accepted.** F4. Start policy plus guard |
| 3 | Offline stall on queues | **Accepted.** F15. Arrival classification at S, buffer until the commit, 2-s cut deadline |
| 4 | Per-session fallback analysed wrongly | **Accepted.** Section 6.7; E4 is a hard gate; make-before-break removed |
| 5 | Multi-session bot branches | **Partly accepted.** Detection and an open question added. Rejected "switch A to forwarding": it cannot recover updates already dropped, and the exposure equals the cold restart's (section 6.8 point 3) |
| 6 | Snapshot timed from network-off | **Accepted.** Flush in TDLib (measured S10: unpatched 102/52 vs patched 103/53), plus quiet measured from the last update |
| 7 | Torn record | **Accepted.** Size and mtime check, redo once; UpdatesManager no longer appends after S |
| 8 | TDLib logout path during the overlap | **Accepted as a residual risk**; the optional TDLib change is rejected. Same as today (F16); no new 401 source, and xkeep prevents mutual key drops |
| 9 | Evidence overstated | **Accepted.** Wording fixed |
| 10 | Dedup key collision | **Accepted.** Content hash; skip only in the other instance |
| 11 | Cancel after the pointer write | **Accepted.** The pointer write is the commit and comes last; tested in the dryrun |
| 12 | (1) gzip, (2) non-home DCs | (1) **Rejected.** After retirement A sends only gap fills and the remainders of its in-flight requests; Bot API payloads are small (text 4096, caption 1024; est.). (2) **Accepted as a note.** 1 + 1 ≤ N per DC, and TDLib already opens N per DC (F2); abort on AUTH_KEY_* on any DC |

### critic-botapi-tests

| # | Finding | Decision and evidence |
|---|---|---|
| 1 | xsingle on A | **Accepted** (same as protocol #2) |
| 2 | Hot cut waits on queues | **Accepted** (same as protocol #3) |
| 3 | One timeout with three meanings | **Accepted.** Drain timeout 30 s for Pausing; 2-s cut deadline; 3600-s retired lifetime |
| 4 | Pointer write last | **Accepted** |
| 5 | Bot API not built; size underestimated | **Accepted.** Re-estimated at +320/-20 (est.); the botapi-handover regression logs are evidence only for that prototype; the TDLib part is measured |
| 6 | Missing offline scenarios | **Accepted.** All 13 items are in section 10.2, plus an env-gated injection hook and the static_assert |
| 7 | Harness vacuous passes | **Accepted and implemented.** Minimum samples, dense probes, unconfirmed prompts fail, options criterion (measured selftest) |
| 8 | TDLib logs leak api_hash and the token | **Accepted, with a corrected fix.** Setting the tag to 2 would enable the lines, because VLOG logs when verbosity ≥ tag level (code `TD/tdutils/td/utils/logging.h:59`, `TD/td/telegram/Logging.cpp:129-141`). The harness sets td_requests to 1024 and refuses verbosity ≥ 3 without `--allow-verbose-log` |
| 9 | Harness tests TDLib, not the server | **Partly accepted.** The QTS prompt, probes and delayed successor are done now; server mode is specified for Stage 4, because it needs the Bot API patch |
| 10 | Webhook delay not stated as a failure of the requirement | **Accepted.** Stated explicitly; Stage 6 |
| 11 | Successor recreated only on the next request; slot vs options | **Accepted.** Recreate at once; the slot comes from the pointer, the options from the successor role |
| 12 | Gate classification fragile | **Accepted.** Traced table (section 6.2); updatePoll via dedup |
| 13 | Restart slot serializes all bots | **Accepted.** Global slot released at P2; per-bot exclusion |

---

## 16. Files

- `td-patches/0003-hot-handover-sessions.patch` (the drafts `handover/0003-hot-handover-sessions.patch`, +39/-9 in 6 files, and `handover/0004-elastic-main-sessions.patch` merged) and `td-patches/0004-successor-temp-key.patch`: the production TDLib patches since Stage 3.
- `telegram-bot-api/Handover.h/.cpp` and the hot handover code in `Client` and `ClientManager`: Stage 3; tests `test/restart/hot_handover_test.py` and `test/handover/handover_test.cpp`.
- `handover/0006-test-only-fake-session-count.patch`: a test-only td-patch, applied in the harness image after the td-patches of the repository (before Stage 3: after `handover/0004-elastic-main-sessions.patch`, a copy of the draft in `evidence/elastic/patches/`) and never in the server; its current form is described in `handover/README.md`. Its option `xtest_session_count` makes an instance act as if the server allowed that many main sessions (the main session count, PFS and the file session counts), so that test bots whose server allows 1 can test the reserve-1 policy (`--sessions=reserve1 --fake-session-count=N`, with `--ignore-session-limit=1`).
- `handover/wire_test.cpp` (S1-S19; S11-S19 check td-patch 0005) and `handover/fake_dc.h`: the offline wire test (real TDLib against a fake DC that answers and pushes), target `wire-test`.
- `handover/continuation_test.cpp` (C0-C13): the offline test of td-patch 0008, which continues the main sessions of a closed instance in the next instance of the bot in the process, against the MTProto session layer of the fake DC (`FakeDc::set_session_layer`: per-session `seq_no`, outbox until `msgs_ack`, queue, re-send on a new connection, `new_session_created`, `bad_msg_notification`, a strict server, two live connections of one session); C7 documents that without the option a callback query, and a message omitted by `getDifference`, queued for a main session of the retired instance are lost, C1 that with it the next instance receives them; target `continuation-test`.
- `test/restart/continuation_test.py`: the same hot handover with the real server against `restart-test-fake-dc --handover`, which serves both instances with the session layer; built with the harness (`0007`): every message and callback query reaches the bot once, the repeats of the continued sessions are skipped by the query ring, and without continuation the updates queued for the old instance after its network-off are lost.
- `handover/handover_harness.cpp`, `README.md`, `Dockerfile`, `CMakeLists.txt`, `slow_http.py`: the live harness.
- `handover/run_tests.sh` and `handover/RUNBOOK.ru.md`: the runner of all live and offline steps and the complete procedure for the owner and a local agent.
- `stage3/guard.cmake`: the draft of the CMake guard for Stage 3, superseded by `CMakeLists.txt`.
- `evidence/`: offline results.
  - `wire_test.out`, `wire_test_unpatched.out`: the wire test with patched and unpatched TDLib.
  - `wire_test-cmake.out`: the wire test built by the `wire-test` target of `handover/CMakeLists.txt`.
  - `selftest.out`, `dryrun.out`, `dryrun-cmake.out`: the harness selftest and dry runs.
  - `guard_test.out`, `apply_check.out`, `cmake-build-run.out`, `offline_results.txt`: the guard, patch application and build checks.
- `evidence/research/`: the reports of the research agents (`official-docs`, `tdlib-sessions`, `botapi-handover`), the first design (`design-v1`), the first prototype (`prototype-v1`) and the two critiques, whose dispositions are in section 15.
- `evidence/drafts/`: early drafts: the first design's TDLib patch, the session wrapper probe, and `botapi-prototype-v0/`, the Bot API prototype of the first design with its offline test logs (evidence only; Stage 3 starts from this final design).
- `evidence/raw-agent-results/hot-handover-sessions/`: the workflow script, its journal and its structured result.
- `evidence/live-2026-12-07/`: the anonymized results of the first live runs on test bots, with their analysis: no key invalidation, subscription per connection (only for a test bot with `session_count` 0 and channel posts; see section 6.7 for production), exactly once, in-flight requests completed, reserve 1 works, and a pause of about 2 s caused by the successor's temporary key.
- `evidence/live-2026-12-11-vps/`: the anonymized server-level acceptance of PR #17 on a VPS, with its analysis: 50 hot handovers with the successor key, request pause p50 0.162 s and max 0.405 s, update pause p50 0.173 s, exactly once; the two control runs failed only because the manual actions were made after the runs had ended.
- `evidence/live-2026-12-12-vps/`: the anonymized diagnostic runs on the same VPS, with their analysis: three control runs without the successor key pass, with the routing to the old instance (request pause up to 0.53 s) and without it (up to 1.8 s); Telegram's limit on bot logins stopped a hot run before its first restart.
- `evidence/live-2026-12-12-vps-1-session/`: the anonymized server-level run of V16 on the same VPS: 10 hot handovers of a test bot with `session_count = 0` (no temporary keys, 2 main sessions on the permanent key during each), request pause p50 0.116 s and max 0.175 s, update pause p50 0.155 s and max 0.421 s, exactly once, no `AUTH_KEY_` line.
- `evidence/elastic/`: research and offline experiments on changing the number of main sessions of a running instance (drafts 0004 and 0005); recommends reserving 1 main session per instance instead of the cap of 1 of section 3.

---

## Appendix A. Stages

- Stage 0 (zero risk, production): read the running server's log, `docker logs <container> 2>&1 | grep -E '\[session_count:|Generate new session_id|Destroy auth key|AUTH_KEY_'`. Gate G0: the text '[session_count:N]' with N >= 2 for the production bot, and harness stage0 PASS for the test bot T, including that T receives P's channel posts. If N < 2, stop: the bot stays on today's cold restart, and the alternatives in section 14 apply.
- Stage 1 (done offline as a prototype; measured): TDLib td-patch 0003 (+39/-9, 6 files). CMake applies it automatically, and a CMake guard checks both of its parts. Offline wire test S1-S10 (31 baseline + 16 patch checks); harness selftest 32/32; dryrun with 3 hot handovers and 1 cancelled handover, 35 checks. Gate G1a: all green (met).
- Stage 2 (live, the owner's server, test bots only, harness from handover/): E0 stage0; E1 overlap for 10 min, then a 24-h soak with --upload-every=600; E4 subscribe, a hard gate that must report per-connection subscription; E2/E3 handover --count=10 with manual prompts (m<k>, b<k>, block and unblock), once with --inflight=url, once with --inflight=upload, and once with --successor-delay=2. Gate G1: no AUTH_KEY_*, session or catch-up error; RESULT: PASS for each run; E4 per connection.
- Stage 3 (code, behind --tdlib-restart-hot-handover; implemented, see "Status" at the beginning): the Bot API patch, about +320/-20 lines (est.), per the code_sites. With the flag off, the 18 existing restart scenarios must pass unchanged, and again with the flag on but the guard false. Then the new offline scenarios of section 10.2, without the update-injection hook (V13); the gate, dedup and forwarding inside `Client` are covered by the server-level live test. Gate G2: test/run_all.sh is green, the new scenarios are green, and a code review is done.
- Stage 4 (live, server level, test bots): server mode of the harness. Its consumer and load go over HTTP to the patched server, and handovers are triggered through the stat port. Runs: polling with 200 handovers in a soak; a webhook run (a delivery pause equal to the handler time is expected); kill -9 in every phase; ?restart=all with 3 bots; 5-20 concurrent slow requests across every cut. Gate G3: all pass criteria of section 11.4.
- Stage 5 (production canary): enable the flag on the production server; since V16 it hands over every bot, a bot with session_count 0 or 1 with 2 main sessions on its permanent key during the overlap. Watch the alert strings of section 9 and the restart metrics for 7 days. Gate G4: 0 forbidden lines, 0 failed restarts caused by the handover, and the update pause stays below 1 s in the logs.
- Stage 6 (optional): move the live WebhookActor into the successor so that webhook bots also switch in a fraction of a second (about 40 lines, est.). Make hot handover the default for bots with session_count >= 2.

## Appendix B. Live tests

- L0 (zero risk, production server): docker logs <container> 2>&1 | grep -E '\[session_count:|Generate new session_id|Destroy auth key|AUTH_KEY_'. PASS = the text '[session_count:N]' with N >= 2 and no Destroy auth key or AUTH_KEY_ lines.
- E0 (test bot T): hh stage0 --observe=60. PASS = 'G0: the server allows at least 2 main sessions (session_count = N)' with N >= 2, 1 main session with a temporary key, no [session_count warning (proves 0003 is in the binary), and 'the bot under test receives the poster's channel posts'.
- E1 (overlap): hh overlap --duration=600, then hh overlap --duration=86400 --upload-every=600. PASS = no AUTH_KEY_*/SESSION_*/catch-up line on any DC, both instances stay authorized, no post lost, no request failed. Record the first-receiver distribution.
- E4 (hard gate): hh subscribe --phase=60 --offline=8, pressing b1/b2/b3 at NOW. PASS = 'the subscription is per connection'. If it reports per session, stop: A would drop pushes that B notices only at its next update or 300-s ping (section 6.7). It passed only on a test bot with `session_count` 0 (A with 1 main session) and channel posts; it doesn't show the delivery to a bot with many main sessions, which production refuted (section 6.7), so A no longer relies on it for messages (V17).
- E2/E3 (hot handovers, TDLib level): hh handover --count=10 --interval=60 --drain-timeout=300 --inflight=url, and again with --inflight=upload. At each NOW: send m<k>, press b<k>, then block and unblock T. PASS = RESULT: PASS, which includes: every #n exactly once and in order; every m<k>, b<k> and chat-member update exactly once; every in-flight v<k> completed in the retired instance with exactly 1 channel copy; 0 failed requests; update and request pause <= 1.0 s above the baseline median, with >= 3 posts and >= 10 requests around each handover; all handovers switched; no AUTH_KEY_*, session or catch-up line; no retired instance closed at the timeout; every instance set its x-options.
- E3d (delayed successor, QTS race check): hh handover --count=5 --successor-delay=2 --manual-every=1, blocking and unblocking T at every NOW. PASS = every chat-member update and m<k> exactly once: a chat-member update delivered by B although A dropped it, an m<k> by the instance, which handled it first (since V17 A no longer drops messages of private chats); the pause criteria are skipped.
- L1 (server, polling, Stage 4): harness server mode against the patched server with --tdlib-restart-hot-handover; trigger with curl -f -H 'Authorization: Bearer <stat token>' 'http://127.0.0.1:<stat port>/?restart=<T id>' every 60 s, 200 times; load of 5-20 concurrent slow requests (getChat/getChatMember plus 3-5 URL videos per minute). PASS = the criteria of E2/E3 over HTTP, plus the logs 'Hand over bot ... cut in <s> s' with s < 0.5, and 0 'Failed to restart'.
- L2 (server, webhook): the same with a local webhook receiver whose handler sometimes waits 20 s. PASS = no duplicates or losses; the delivery pause equals the handler time (documented behavior), requests pause < 1 s.
- L3 (crash): kill -9 the server in each phase (Pausing, during the cut, right after the pointer write, while A drains, after A closed), then restart. PASS = authorization from the pointer slot with no new login, update_ids continue, no update lost; duplicates only for updates in flight at the kill.
- L4 (many bots): ?restart=all with 3 bots under load while one in-flight request is pending in each. PASS = all switched, other bots not blocked by a draining instance, one handover per bot at a time.
- L5 (canary, production): the flag on the production server for 7 days. PASS = 0 forbidden lines (AUTH_KEY_, Logging out, Destroy auth key, Invalidate main key, Truncate, CRC, 'from on updates_differenceTooLong', 'PTS changes from'), every hot restart switched, update delivery gaps < 1 s in the logs.

## Appendix C. Code sites

| File | Site | Change | Lines |
|---|---|---|---|
| td-patches/0003-hot-handover-sessions.patch (TDLib td/telegram/net/NetQueryDispatcher.cpp) | NetQueryDispatcher::wait_dc_init is_premium (:247); get_session_count (:364-368); get_use_pfs (:371-373) | get_session_count() returns 1 while xsingle_main_session is set, for every DC's main proxy. PFS and the upload/download session counts keep reading the raw session_count, so PFS stays mandatory and the file sessions are unchanged. Measured: wire test S5/S8. | +5/-2 (measured) |
| td-patches/0003 (TDLib td/telegram/net/Session.cpp) | Session::connection_send_query (:1151-1165 after the patch); include td/utils/Gzip.h | When is_primary_ is true and xinvoke_without_updates is set, every query except auth.bindTempAuthKey goes out as invokeWithoutUpdates#bf9459b7 + query. A gzipped query is sent uncompressed. The decision is made at send time, so resends are wrapped too. Measured: S2, S3, S9, S10. | +12/-3 (measured) |
| td-patches/0003 (TDLib td/telegram/net/TempAuthKeyWatchdog.h) | TempAuthKeyWatchdog::timeout_expired (:120-122) | While xkeep_temp_auth_keys is set, auth.dropTempAuthKeys is postponed by RESYNC_DELAY (5 s), so neither instance deletes the other's temporary key. Measured: S6, S7. | +3 (measured) |
| td-patches/0003 (TDLib td/telegram/UpdatesManager.h) | public: void set_retired(bool); private: int32 retired_qts_ = -1 | A new method and the QTS of the saved state at retirement (-1 when not retired). This adds a member, so all 36 files that include UpdatesManager.h are recompiled, which the CMake patch mechanism does. | +3 (measured) |
| td-patches/0003 (TDLib td/telegram/UpdatesManager.cpp) | run_get_difference (:505); save_pts (:591); save_qts (:608); new set_retired (:637-641); confirm_pts_qts (:2282) | set_retired(true) calls timeout_expired(), which saves the delayed PTS and QTS at once, and sets retired_qts_ = the saved QTS. While retired: save_pts and save_qts write nothing; getDifference and ConfirmPtsQtsQuery pass retired_qts_ instead of the applied QTS, because the passed QTS acknowledges updates and the server deletes them (doc api/end-to-end). set_retired(false) resumes saving. Measured: S10, all 3 patch checks pass patched and fail unpatched. | +10/-4 (measured) |
| td-patches/0003 (TDLib td/telegram/OptionManager.cpp) | include UpdatesManager.h; on_option_updated case 'x' (:752-757) | Setting xinvoke_without_updates calls td_->updates_manager_->set_retired(value) synchronously, before the setOption answer. Hooks don't run for options set before setTdlibParameters (code OptionManager.cpp:403), so the successor's explicit reset doesn't trigger it. | +6 (measured) |
| CMakeLists.txt | the patch check block after the 0002 guard (:44-60) | If td-patches/0003 exists, require the marker "xsingle_main_session" in NetQueryDispatcher.cpp and retired_qts_ in UpdatesManager.cpp; otherwise fail configuration. Draft: docs/hot-handover/stage3/guard.cmake. Tested on 4 trees: patched, unpatched, partially patched, no patch file (measured guard_test.out). | +13 (measured draft) |
| td-patches/README.md | patch table and the guard paragraph | A row for 0003, the rule that the server sets all 3 x-options at every start, and the guard. | +6 (est.) |
| telegram-bot-api/ClientParameters.h | after tdlib_restart_cooldown_ (:131) | Add bool tdlib_restart_hot_handover_ = false. | +1 (est.) |
| telegram-bot-api/telegram-bot-api.cpp | options next to tdlib-restart-drain-timeout-seconds (:297) | Add the flag --tdlib-restart-hot-handover. | +4 (est.) |
| telegram-bot-api/Client.h | restart block (:1668-1686); constructor; members | RestartState gains Retiring: S is taken, updates are buffered, the barrier, copy and pointer are in progress. New constants: RESTART_HOT_QUIET_DELAY = 0.1, RESTART_HOT_CUT_TIMEOUT = 2.0, RETIRED_INSTANCE_MAX_LIFETIME = 3600. New members: is_successor_, hot_sessions_, is_hot_restart_, is_retired_, retired_time_, last_tdlib_update_time_, database_dir_, std::shared_ptr<HandoverDedup> dedup_, instance id. New declarations: is_dropped_by_retirement, on_predecessor_closed, wakeup_updates. | +22/-1 (est.) |
| telegram-bot-api/Client.cpp | Client::start_up (:8945) | database_dir_ = dir_ + "1/" if the file dir_/db contains '1', else dir_. cert.pem, files_dir_ and the logout rmrf of dir_ stay at the token root. TDLib's storage scanner ignores 1/ (code TD FileStatsWorker.cpp:141, FileLoaderUtils.cpp:255-257). | +5 (est.) |
| telegram-bot-api/Client.cpp | on_update_authorization_state, WaitTdlibParameters (:9769-9790) | Set the persistent x-options explicitly, next to message_unload_delay. xsingle_main_session = flag ? true : empty, with a callback that records hot_sessions_ when it succeeds. xkeep_temp_auth_keys = is_successor_ ? true : empty. xinvoke_without_updates = empty. Set database_directory_ = database_dir_. | +12/-1 (est.) |
| telegram-bot-api/Client.cpp | Client::restart (:8647-8672) and can_finish_restart_pause (:8687-8691) | Guard: send getOption("session_count"); is_hot_restart_ = flag && hot_sessions_ && N >= 2, otherwise the cold path runs byte for byte (superseded by V2 and V16: Client::prepare_hot_restart in Preparing; with the flag always hot, cancelled if an option failed). In hot mode Pausing doesn't wait for 0 active requests, only for the long-poll answer, the webhook pause and the getOption answer. The drain timeout keeps bounding Pausing. | +13/-1 (est.) |
| telegram-bot-api/Client.cpp | check_restart (:8703-8776), on_restart_network_disabled (:8778-8791) | Hot branch. Draining goes to setNetworkType(None) at once, with no queue precondition. Offline waits until now >= max(network-off answer, last_tdlib_update_time_) + 0.1 s; the cut deadline is t(continue_restart) + 2 s, and expiry cancels. Then it sends setOption(xkeep_temp_auth_keys=true) and setOption(xinvoke_without_updates=true) and enters Retiring. | +22 (est.) |
| telegram-bot-api/Client.cpp | new on_restart_retired / on_restart_database_saved / on_restart_database_copied | The xinvoke answer is the cut S: from now on TDLib updates go into pending_updates_. Then setDatabaseEncryptionKey("") (barrier). Then a task on the scheduler of webhook certificates (implemented; the file GC scheduler of the draft has long tasks) copies td.binlog to the other slot (tmp + fsync + rename), checks size and mtime before and after (redone once), and writes dir_/db (tmp + fsync + rename + directory fsync), which is the commit. After the commit on the Client: is_retired_ = true; replay pending_updates_ through the gate; webhook_id_.reset() (WebhookActor::hangup, which doesn't erase webhooks_db, code WebhookActor.cpp:801-805); setNetworkType(Other); restart_promise_ ok. | +45 (est.) |
| telegram-bot-api/Client.cpp | cancel_restart (:8804-8823) | Allowed only before the commit. If the options were sent, reset xinvoke_without_updates and xkeep_temp_auth_keys to empty (TDLib saves again), replay pending_updates_ without the gate, network on, webhook resume. After the commit it is never called (logOut/close close A anyway). | +6 (est.) |
| telegram-bot-api/Client.cpp | Client::on_update (:9891-9895); factor the replay loop out of :9821-9827 | Set last_tdlib_update_time_ (except updateConnectionState and updateFile). Retiring after S: push to pending_updates_ and return. is_retired_: if is_dropped_by_retirement(update), count it as filtered and return. | +9/-6 (est.) |
| telegram-bot-api/Client.cpp | new Client::is_dropped_by_retirement | A switch over td_api ids with static_assert(UpdateType::Size == 29). Dropped: updateNewMessage and updateMessageEdited in private chats and basic groups (common box, PTS); updatePollAnswer, updateChatMember, updateNewChatJoinRequest, updateChatBoost, updateMessageReaction(s), updateBusinessConnection, updateNewBusinessMessage, updateBusinessMessageEdited, updateBusinessMessagesDeleted, updatePaidMediaPurchased, updateManagedBot, updateNewGuestQuery, updateUserSubscription (QTS; origins traced in section 6.2). Everything else passes: queries, custom events, polls, drafts and state updates. | +35 (est.) |
| telegram-bot-api/Client.cpp + ClientParameters.h | add_new_message (:18858), add_update_poll (:18911); new HandoverDedup | The dedup object is per bot, owned by ClientInfo and shared by A and B; all Clients run on one scheduler (code ClientManager.cpp:190 create_actor), so it needs no lock. During the overlap A and B insert key -> instance, and an update is skipped only if the other instance inserted it. After A closes, B only does check-and-erase, with a 24-h TTL. Key for channel and supergroup messages: chat_id:message_id:edit_date:hash(to_string(content)). Key for polls: poll_id:hash(to_string(poll)). | +36 (est.) |
| telegram-bot-api/Client.cpp | add_update_impl (:18809-18856) | If is_retired_, forward the wakeup to ClientManager, which wakes B's long poll or WebhookActor. A has neither: the long poll was answered at Pausing and the webhook was hung up. | +3 (est.) |
| telegram-bot-api/Client.cpp | on_closed logout cleanup (:10389) | Skip the webhooks_db erase and the rmrf of the shared directories if is_retired_. A real loss of the key reaches B, which cleans up. | +1/-1 (est.) |
| telegram-bot-api/Client.cpp | new on_predecessor_closed; retired lifetime check in timeout_expired | B sets xkeep_temp_auth_keys = empty, and its watchdog drops A's stale key within 5 s. A closes with td_api::close (never logOut) when it is idle (handlers_, cmd_queue_, pending sends and download listeners empty) or after RETIRED_INSTANCE_MAX_LIFETIME. | +15 (est.) |
| telegram-bot-api/Client.cpp | test hook, enabled only by an environment variable in test builds | Inject td_api update objects (updateNewChat, updateUser, updateNewMessage in private and channel chats, updateNewCallbackQuery, updateChatMember, updatePoll) into a Client, so that the gate, buffer, dedup and wakeup can be tested offline. | +15 (est.) |
| telegram-bot-api/ClientManager.h | ClientInfo (:66-107) | Add td::ActorOwn<Client> old_client_, td::uint32 client_bit_, std::shared_ptr<HandoverDedup> dedup_. | +4 (est.) |
| telegram-bot-api/ClientManager.cpp | create_client_actor (:183-194), raw_event (:914-929) | Link token = id \| client_bit_; Container ids keep the low 8 bits for type and generation (code TD Container.h:118-146), so the bit is masked before lookup. Pass is_successor and dedup_. | +8/-4 (est.) |
| telegram-bot-api/ClientManager.cpp | on_restart_closing (:434-443) -> finish_restart (:464-497) | If the P2 answer came from a retired Client (hot): old_client_ = move(client_); client_bit_ ^= 1; create the successor; webhook restore query first; send the held queries (FIFO); restart counted; state None; restarting_client_id_ = 0, which frees the global slot; dedup on; malloc_trim moves to A's hangup. Otherwise go to Closing (cold, unchanged). | +16/-3 (est.) |
| telegram-bot-api/ClientManager.cpp | hangup_shared (:960-988), close (:53-71), check_restarts can_restart (:316-319) | Identify the instance by its token bit. If old_client_ hangs up: B.on_predecessor_closed, dedup enters TTL mode, malloc_trim. If B hangs up while A drains and the server isn't closing: recreate the successor at once on the pointer slot with successor options. Erase ClientInfo only when both instances are gone. close() closes both. can_restart is false while old_client_ is alive: one handover per bot, other bots may restart. | +20/-3 (est.) |
| telegram-bot-api/ClientManager.cpp | get_stats, dump_statistics, add_bot_metrics; new wakeup_successor | Guards for an empty client_ while B is being recreated; forward the wakeup. | +10 (est.) |
| README.md, RESTARTS.md, METRICS.md | option table; a new 'Hot handover' section | Document the flag, the guard, the cut, the 2-s cut deadline, the 3600-s retired lifetime, the polling/webhook difference, the alerts, the downgrade note (open slot dir_/db), and that the existing restart metrics count hot handovers. test_docs.py requires the option row. | +60 docs (est.) |
| test/restart/fake_auth.cpp, test/restart/restart_test.py | fake database; new scenarios | fake_auth writes config pmc session_count = 4. New scenarios are listed in section 10.2; the existing 18 run with the flag off and again with the flag on but the guard false. | +5 and +500-650 (est.) |
| handover/ (repository root; experiment tooling, not part of the server) | handover_harness.cpp, fake_dc.h, README.md, CMakeLists.txt, Dockerfile, slow_http.py, 0003 patch | Live harness for Stage 2, as finalized in this revision: new cut order, cancel with option reset, size-checked copy, pointer as commit, dense probes, block/unblock QTS prompt, --successor-delay, --cut-timeout, --unconfirmed-ok, stricter criteria, td_requests log tag disabled, get_difference tag logged. | 2813 + 662 + 275 lines (measured file sizes) |

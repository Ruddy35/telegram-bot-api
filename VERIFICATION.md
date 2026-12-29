# Verification

This document lists the claims about the changes of the fork, and for each claim how it is proven or tested, the
command to repeat the check and the result. All tests run without network access. KiB and MiB are 1024 and 1048576
bytes; kB, MB and GB are 10^3, 10^6 and 10^9 bytes.

```
test/run_all.sh <build dir> [<harness build dir>]   # all tests below except the long experiments, guard_check.sh and
                                                    # mutations.py; with the build of the harness of handover/ also the
                                                    # tests of the real TDLib against the fake DC and the end-to-end test
                                                    # of session continuation; prints ALL TESTS PASSED
```

What a release must pass besides that, is in [Before a release](#before-a-release).

| Claim | Evidence | Command | Result |
|---|---|---|---|
| A graceful restart doesn't fail requests, lose or duplicate updates, or change the webhook | Integration scenarios with a real server | `test/restart/restart_test.py` | All outcomes below pass |
| An instance, which sent millions of TDLib requests, can still be restarted, and a webhook keeps opening connections: a slot of `td::Container`, which isn't reused after an overflow of its generation, isn't counted | A test of `td::Container` with the real generation step; servers, whose slots overflow after 255 releases or whose request slot was reused 16777215 times | `container-test`; `test/verify/container_overflow.py` with the modified servers described below | Pass; with the original `Container.h` the test fails, every restart after an overflow is cancelled, and a webhook stops after 255 of 300 updates |
| A hot handover doesn't fail requests, lose or duplicate updates, or change the webhook, and pauses requests for about 0.1 seconds offline; after the switch requests go to the old instance until the new one is connected, except the requests of the update delivery, `close` and `logOut`; with `--tdlib-restart-hot-handover` every restart is a hot handover, a bot with 1 main session is handed over without the key step, and a restart, for which an option of the TDLib patches is missing, is cancelled, never made as a usual one; the restart policies hand bots over, and the memory limit of the server doesn't restart bots while an old instance is alive; the metrics count a handover once, as a restart when the new instance is authorized or as a failure `successor_failed`, count every cancelled restart by its reason for the bot and for the server and every key step by its result, and show the old instances alive | Integration scenarios with bots, which may open 4 main sessions or 1; the scenarios of graceful restarts with the option; unit tests of the classification table of the update gate, in which the old instance handles new and edited messages of all chats and drops only the updates of the QTS sequence, the counts of dropped updates by type for its log line, the deduplication class, also with messages of private chats and basic groups in both orders and after the old instance is closed, the methods, which go to the new instance at once, and the copy; checks of the sources, that the deduplication of messages in `Client` doesn't depend on the type of the chat and that the log line of the closed old instance has the counts by type; the gate, deduplication and wakeup inside `Client` and the connection of the new instance don't run offline | `test/restart/hot_handover_test.py`, `test/restart/restart_test.py --server-arg=--tdlib-restart-hot-handover`, `handover-test` | All outcomes in [Hot handovers](#hot-handovers) pass |
| Messages of private chats and basic groups, which the server didn't receive from TDLib or the old instance of a hot handover dropped, are counted after 60 seconds by phase and cause, logged without chat identifiers, and counted as recovered if they come later; the detector is always on and cheap, the number of messages it received by source shows that it isn't blind, and the messages it received again are counted by phase; a message received again outside of the overlap and a recovered message are logged with the first receipt of the message, at most 10 lines of a bot a minute, and every such repeat gets one outcome, which is counted and logged, `skipped: already queued as a message update` for a message, which an instance queued before | Unit tests of `MessageGapDetector`, of its first receipts, of its metrics and log lines, of the limit of lines, with a micro-benchmark; checks of the sources, that `Client::on_update` passes every update to the detector at the gate of the old instance, `ClientManager` sets the phase at every transition, the metrics and log lines are written, and `Client` gives every repeated new message one outcome; offline servers export the server totals with 0, no series of bots and no log line of a missing message. A real server, whose TDLib receives updates from a fake DC: a message applied twice by TDLib, 11 more copies of it beyond the limit of lines, the bot's own message received again, a message missing for 60 seconds and received later, a message of instance 1 received by instance 2 after a restart, a message, whose update `allowed_updates` excluded, received again with and without the exclusion, and a callback query, which the instance still handles at the shutdown; live `handover/server_test.py` requires that `tgbotapi_checked_messages_total` grows at least by the private messages of a run, and that no message is missing | `handover-test telegram-bot-api/Client.cpp`, `test/restart/restart_test.py`, `test/restart/hot_handover_test.py`, `test/restart/repeated_message_test.py`; live `handover/server_test.py` | Pass offline; see [Missing messages](#missing-messages) for the cost |
| Every line of the `Client` of a bot and of its TDLib instance has the log tag `<bot id>.<n>`, where `<n>` numbers the TDLib instances of the bot from 1, so the lines of the old and the new instance of a hot handover differ | Every server of the scenarios of graceful restarts and hot handovers: every tag has the number, and the numbers of each bot start at 1 without gaps; after a restart the new instance logs with the number 2; the warning of TDLib and the lines of `Client` through the fake DC have the tag of their instance; checks of the source of `Client::start_up`; `handover/server_test.py` reads the tag with and without the number | `test/restart/restart_test.py`, `test/restart/hot_handover_test.py`, `test/restart/repeated_message_test.py`, `handover-test telegram-bot-api/Client.cpp`, `handover/server_test.py selftest` | Pass |
| The build requires td-patches 0003, 0004, 0005 and 0008, of 0005 and 0008 their current versions, and can be configured again | CMake on fresh copies of the repository with unpatched TDLib, also with the 0005 of v10.3.3, v10.3.4, v10.3.5, v10.3.8 or step 3 of RC2, the 0003 of v10.3.5, or the 0008 of v10.3.5, of steps 1-4 of RC2, of its review fixes or of round 2 of its final verification (before and after its small fixes) applied manually (32 cases) | `test/handover/guard_check.sh`, run manually, because it needs an unpatched TDLib directory | Pass |
| TDLib of a bot delivers once a new message of a private chat or a basic group, whose update it held after a gap of PTS and skipped, because the answer of `updates.getDifference` moved the PTS past the update without the message (td-patch 0005); it doesn't deliver again a message, which it sent as an update or which was deleted, at a cold start an update with a PTS up to the PTS of the start, or a message sent at least half of `message_unload_delay` ago, and it doesn't deliver an update with an unknown user (since step 1 of RC2 the decision is by the identity of the message, see the row of the step below); it logs the outcome of every such update after it, the rare ones as lines and the frequent ones as counts at most every 10 seconds and at the close; it doesn't apply a chain of PTS updates, whose sum of `pts_count` matches the span, although it repeats a PTS and misses another one; it logs it and fills the gap with `getDifference`, so the bot receives each message once and the message of the missing PTS (until v10.3.6 it also rejected the answer to the repair of a single missing PTS with a later message, a message, which the chat had, or the held message itself; since then it processes it, see [below](#the-answers-to-repairs)); it logs pushes and `getDifference` results dropped after `Td::clear` and the updates held at the close, with bounds and without the content of messages, and counts the dropped pushes, which the limit of lines didn't log, in the next line or at the end of the close, names the first held update of `Filling gap`, the messages of the `get_difference` lines and an update, which it can't parse, without their content; it logs `updates.differenceTooLong` with `session_count` > 1 as a warning | Real TDLib against a fake DC, which pushes the updates and answers `getDifference` without the message, with it, and in slices, pushes a deleted message again, a message of an unknown user without the user and 9 messages sent 504-496 seconds ago with `message_unload_delay` 1000, and checks the summary lines after 10 seconds (S11); answers with `updates.differenceTooLong` (S12); pushes an update twice and never the update before it, pending before the first `getDifference` and postponed during a slice of `getDifference`, and then the missing update late; an update with 3 PTS, which contains another update, seven copies of one update, and an update without messages with `pts_count` 0 beyond three copies of another one, and answers each `getDifference` with the missing message (S13); answers the repair of a single PTS, with the tag `get_difference` at verbosity 2 (S14, [below](#the-answers-to-repairs)); pushes containers of a bot update with QTS and 6 messages without a pause until the connection closes, while the instance closes with a running `getDifference`, and checks that the logged and the counted dropped pushes are consecutive pushes after the held ones (S15); closes instances with 7 pending messages and a QTS update, with 3 postponed messages and, as a control, with nothing held but a counted repeated message, and pushes an update, which TDLib can't parse (S16) | `wire-test` of `handover/CMakeLists.txt`, scenarios S11-S18 (`WIRE_TEST_ONLY=S11,S12,S13,S14,S15,S16,S17,S18` runs only them), run by `handover/run_tests.sh offline` or manually (`handover/README.md`), because it is built with the test-only patches of `handover/`; `test/restart/repeated_message_test.py` (real server, see "Missing messages") | Pass; without the patch its 64 checks fail and the 42 other checks of S11-S18 pass: TDLib applies a repeated update twice or more often, so the bot receives its message twice, and loses the missing message; it applies the answer of a repair with a later message, which the bot receives twice; it logs neither lost updates at the close nor a summary at the close, and its `Filling gap` contains the text of the held message; with the patch of v10.3.4 (commit b5ac5d7) 34 of these checks fail (the chains, the repairs, the lines at the close and the privacy checks of S13-S16); with the patch of commit 8d8eea1 a message sent 504 seconds ago was delivered; with the patch of commit 08a7ec2 the counts of the walk of a chain were wrong; each of 20 mutations of the parts of the patch of this version fails a check (offline mutation runs): a chain applied in either function, no `getDifference` after a refused chain, four mutations of the former check of a repair, the `get_difference` lines without identifiers, without the limit of 16 ranges or without merging consecutive identifiers, `Filling gap` with the whole update, no line of held updates, the line without the limit of 5 messages or without the postponed updates, no summary at the close, no line of a dropped push, without the limit of 20 lines or of 5 updates, no line of a dropped result of `getDifference`, the dump of an update, which can't be parsed, no count of the unlogged pushes at the end of the close (2026-12-18); and so does each of the 15 earlier mutations of the skip outcomes and of the walk of a chain, which still apply: no date guard, `>` instead of `>=`, a fixed delay of 1800 seconds, the age with the inverted sign, no deleted check, a missing PTS listed off by one, the summary without its interval or without resetting its counts, an early update counted as an old one, the order of the last PTS, no limit of 5 listed PTS, no `, ...` after the listed repeated PTS, updates with `pts_count` 0 skipped, the PTS not reset before the walk, every chain taken for exact (the 2 earlier mutations without the log of a chain are now the ones, which apply a chain); S15 also shows a gap of the sensor at the close of an instance with its network on: of 20000 pushes 44-148 reached TDLib before `Td::clear`, but were neither held at `UpdatesManager::hangup` nor logged as dropped (in the queue of `UpdatesManager` or handled after its hangup); the old instance of a hot handover with session continuation is closed offline after its quiet wait, so it receives no such pushes |
| The next TDLib instance of a bot in the process continues the main sessions of a closed instance with their `session_id` (td-patch 0008, option `xcontinue_main_sessions`), so that it receives once what the Telegram server kept for them; a session never has two live connections at once; a failed session and the sessions of another bot aren't continued (since step 2 of RC2 the main session `#0` is released at the cut and continued, and a handed over session lives by events instead of 10 seconds: next rows); a session, which the server forgot or refuses, falls back to a new one, and a session is continued by one `Session` only, also when it fails at once; an answer to a query of the closed session, which the server sends again, is acknowledged and dropped without closing the connection; `auth.dropTempAuthKeys` keeps the keys of the handed over sessions until the new instance registers them, and not the key of `#0`; a line about each main session closed with its instance, failed or closed after an update, which can't be parsed, with the counters of its updates, without cost per update | Real TDLib against a fake DC with the MTProto session layer of a server (per session a `seq_no` and an outbox of unacknowledged messages, a queue, the re-send on a new connection, `new_session_created`, `bad_msg_notification` for a bad `msg_id` or `seq_no`, a record of two live connections of a session), with and without the option: a hot handover with callback queries and messages queued for the sessions of the old instance and for the session, which prepared the key of the new one, a callback query and a message received, but not acknowledged, `msg_id`s 20 seconds ahead of the clock of the server, another key in the copy of the database, a forgotten session, a strict server, which refuses every message of a session, a strict server, which refuses a continued session at once, answers of 300 KiB to queries of the old instance, which the fake DC held until its close, a next instance held 11 seconds after the release and the close (W23), a growth while the old instance is alive and offline, a close with the network on during the growth, a session, which fails after it bound the key of the new instance, two bots, and an update, which can't be parsed | `continuation-test` of `handover/CMakeLists.txt` (scenarios C0-C13, C9b, W23, R0 and R8), run by `handover/run_tests.sh offline` or manually (`handover/README.md`), because it is built with the test-only patches of `handover/` | Pass: 154 checks (`baseline: 73 passed, 0 failed; today: 14 passed, 0 failed; continuation: 67 passed, 0 failed`, step 2 of RC2); without the option the new instance opens new `session_id`s and loses the callback query and the message omitted by `getDifference` (C7, today's behaviour); without the patch the checks of the continuation failed in the run of 2026-12-18, before step 1 of RC2 (36 checks: 27 of the continuation and 9 baseline checks, which need its lines; the 11 checks of today's behaviour pass); 21 of 23 mutations fail a check: the hand-over before the connections are closed (with the window widened to 0.2 seconds), at a network change, `seq_no` or the last `msg_id` not carried, the duplicate checkers carried, the failed flag and the rule of a live name both ignored, no keys of handed over sessions in `auth.dropTempAuthKeys`, a lookup without the permanent key, no limit of 10 seconds and the session `#0` handed over (both behaviours were replaced in step 2 of RC2), no new `initConnection` with a taken key, no `getDifference` after the first continued session, no "Give up", the re-sent `new_session_created` of the closed session taken for a new one, no lookup of the session of the key of the new instance, no "created anew" warning, no line at the close of an instance, no count of unacknowledged messages, unparsed updates or of the time since the creation; and so do the 4 mutations of 2026-12-18: the flag of a continued entry removed (C9b: the replacement considers the session again, `Don't continue ...`), the flag and the clearing of the key of the entry removed (C9b: the replacement continues the refused session again, 12 `bad_msg_notification`s), the answers to queries of the closed session counted as dropped packets (C13: `Too many dropped packets`, 6 connections of the sessions and "Give up"), and no immediate acknowledgement of them (C13: not acknowledged in 15 seconds: TDLib delays an acknowledgement up to 30 seconds, `ACK_DELAY` of `td/td/mtproto/SessionConnection.h`, unless it sends something else, and a continued session without queries sends nothing sooner); 2 mutations survive: the hand-over a few microseconds before the close of the connections in the same event of the actor, which is equivalent, and the failed flag alone, which isn't: in the tests `SessionProxy::on_failed` runs nested in the event of the failing `Session` and opens the next session with the name before the failed one closes, so the rule of a live name stops the hand-over; when `SessionProxy::on_failed` runs from its mailbox, for example after a failure, which `Session::send` detects while `SessionProxy::send` runs it at once (`Session::send` runs `loop`, whose `connection_flush` reads the socket), `Session::close` runs in `close_session` before the replacement exists, and only the failed flag stops the hand-over; no offline test makes that order deterministic, so it is checked by review |
| A message of a private chat or a basic group is queued as an update of the type `message` at most once, whichever instance of the bot and whatever path of TDLib gave it again, while the detector remembers its first receipt; a copy, whose first copy wasn't queued, is queued; the outcome `already_queued` is counted also during the overlap, and the deduplication of a hot handover decides and counts as before, but doesn't remember a copy, which the guard skips, so that the edit of the message, which the other instance receives, is delivered | Unit tests of the queued bit of the first receipt (unknown, set, the decoding of the receipt with the bit, an instance number of 1000, repeats, identifiers 1024 or more below the highest one, an overwritten entry, the memory) and of the orders AA, AAB, ABA, BAA, AB and BA of two instances with the real `HandoverDedup` and detector in the order of `process_new_message_queue`, with the guard before the deduplication as a mutation; the order A `message`, B the copy after the edit, A `edited_message` with the same key, whose edit was lost, when the deduplication remembered B's skipped copy (the model of that order as a mutation), and an edit, which both instances receive; checks of the sources; a real server with TDLib and a fake DC: a message pushed under 2 PTS and 11 more times, a repeat by the next instance of a cold restart, a message excluded by `allowed_updates`, which is queued later once; with both instances of a hot handover a message pushed twice to the old instance and once to the new one | `handover-test telegram-bot-api/Client.cpp`, `test/restart/repeated_message_test.py`, `test/restart/continuation_test.py` (harness build) | Pass: `already_queued` 13 and 1 message delivered of 13 copies; before the change 12 copies were delivered; mutations in [Mutations of the release](#mutations-of-the-release) |
| With `--tdlib-restart-hot-handover` the server skips an update without a sequence, which an instance of the bot queued before: a query by its kind and identifier among the queries queued in the last 120 seconds, at most 4096, shared by the instances and independent of the overlap, a poll by the state of its last queued update in the last 120 seconds (a state, which comes back after another one, is delivered, also when the other instance received the repeat), and chosen inline results, stopped drafts and custom events by the cross-instance keys, which the old instance leaves for 60 seconds after its close (a later identical update is delivered), built only while the deduplication is active; it counts and logs them; a quiet bot keeps nothing | Unit tests of the ring (insert, repeat, kinds kept apart, the eviction of the oldest query at 4097 and after 5000, the expiry after 120 seconds with the next query and with the call of every second, the memory of a full ring freed, the poll states with a retracted vote, their expiry and their limit, 5000 updates of one poll), of the keys of the old instance after its close (a copy within 60 seconds skipped, an identical update after it delivered, a message key kept for a day) and of a retracted vote across instances in the order of `add_update_poll`; checks, that every adder of these updates uses the ring or the keys, that a key is built after `need_deduplicate_update` and that `ClientManager::run_periodic_tasks` forgets old queries; a real hot handover with session continuation, in which the new instance receives again 2 callback queries, which the old one queued, but didn't acknowledge | `handover-test telegram-bot-api/Client.cpp`, `test/restart/continuation_test.py` (harness build) | Pass: `tgbotapi_bot_repeated_queries_total{type="callback_query"} 2` and 2 lines `Skip repeated callback_query <id> of bot <id>, received again by instance 2`; mutations in [Mutations of the release](#mutations-of-the-release) |
| The old instance of a hot handover is closed with its network on by its gate (step 3 of RC2, report of 2026-12-20, A5): never while it gets the requests of the bot, then by its lifetime limit, a logged failure, or, when it has nothing to handle, with session continuation after TDLib answered `xrelay_updates` again (it holds no update from a result of its requests, K5), without session continuation at once; never offline and never after a quiet wait; the messages and callback queries, which a closing instance drops, are logged | Servers with the hooks `retired_lifetime_seconds` and `disable_session_continuation`; the order of the routing and the close; an old instance with an active request; with both instances of a hot handover against the fake DC, a callback query and a message pushed to a main session of the old instance in the overlap; a callback query, which an instance handles at the shutdown | `test/restart/hot_handover_test.py <build dir> hot_retired_close hot_inflight hot_routing`, `test/restart/continuation_test.py` (harness build), `test/restart/repeated_message_test.py` | Pass: no `Disable network` line, no `offline for`; `Dropped 0 received messages and 1 callback queries of bot <id> while closing` |
| A hot handover with the real server delivers once what the Telegram server kept for the main sessions of the old instance (session continuation, td-patch 0008, on by default with `--tdlib-restart-hot-handover`, off with `--tdlib-restart-no-session-continuation`, `TELEGRAM_TDLIB_RESTART_NO_SESSION_CONTINUATION` in the Docker image, or the hook `disable_session_continuation`): callback queries, which the old instance queued, but didn't acknowledge, a callback query queued for a session of the old instance during the cut, and a callback query and a message queued for it after it disabled its network, which `getDifference` doesn't return; no session has two live connections; the new instance keeps the `session_id`s | `restart-test-fake-dc --handover`: the session layer of `handover/fake_dc.h` for both instances, the key of the new instance created with the test RSA key, the bound keys of the main sessions of the old one in its database, pushes to chosen sessions, pushes, when a session goes offline, lost acknowledgements, a held request, which keeps the old instance online; the option at the start of an instance | `test/restart/continuation_test.py <harness build dir>/bot-api [--without-continuation]` (`handover/README.md`; run by `test/run_all.sh <build dir> <harness build dir>`), `test/restart/hot_handover_test.py <build dir> hot_continuation_option`, `test/test_docker.py` | Pass: 19 checks; without continuation 19 checks: the old instance doesn't disable its network, delivers the callback query and the message pushed to it before its close and closes with network, and nothing is repeated |
| The scheme of the switch of a hot handover "relay and continue" (RC2 of the report of 2026-12-20, implemented by steps 1-4, the review fixes and the rounds of the final verification) delivers every update to getUpdates exactly once in every order of its events, with the real rules of HandoverDedup started in Preparing, an atomic or a non-atomic `getDifference` and the paths of a cancel, the lifetime of the old instance and a successor failure; v10.3.5 and v10.3.5 with its timers replaced by ideal events lose updates | The exhaustive model of `test/handover/model/` without time: sessions of the server with parking and re-sending (R1, T1), `getDifference` omitting any subset (T2), PTS, QTS, seq and channel updates, edits, callback queries and updates without an identifier, the relay, the clean point, the release of `#0`, the guard of the server; the authorization of the next instance and its second attempt; the state x event matrix of 6.4; 31 mutations | `python3 test/handover/model/model_check.py` (in `test/run_all.sh`; `--full --results FILE` for three updates and three sessions, about 18 hours of processor time, continues after an interruption) | Pass (2026-12-22: 766 bounded configurations, 86 845 845 states; acceptance 6.8.1: the complete `--full` on the same model, 1 247 configurations, 1 574 812 163 states, none left out: RC2 on 33 sets, v10.3.5, the variants and each of the 31 mutations on all 27 sets of `--full`, those of I6 also on 5 sets of round 3; the explorer packs a state exactly, without a hash, and forgets the states, which no step can reach again, which it asserts on every step, and gives the same results as the former one in all 766 bounded configurations; numbers of every set and mutation in `test/handover/model/README.md`, "Acceptance 6.8.1") with the documented open issues of `test/handover/model/README.md`: K1 (an edit delivered by the new instance before the old one delivers its message, a rollback across the instances), K3 (the residue of dual routing, counted exactly) and K5 (the lifetime of the old instance, a logged emergency transition); K2 and K4 were removed in step 3; the race of vanilla TDLib in normal work in `GAP_SEQ_SETS` (an update without an identifier in a container with a seq, which a `getDifference` of TDLib's own passed, `<item>@gap`): `cs1@gap` in 44 and 67 final states (atomic, non-atomic), `us1@gap` in 74 and 101, pinned by `GAP_SEQ_LOSSES`, so that more such losses fail; never after a `getDifference`, which RC2 forced or which ended in the switch (`@rc2`); also with a session of the old instance, which the next one can't continue (`REPLACED_SETS`), 0 losses; otherwise 0 losses and duplicates of RC2, 103 of the 104 expected cells of the matrix visited (the unvisited one requires no effect), no impossible cell or effect and no required effect missing, v10.3.5 loses on every set, 30 of 31 mutations killed (`relay_not_fifo` is harmless in the model, which orders the copies by PTS; in the code W14 kills TM55) |
| Step 1 of RC2 (report of 2026-12-20, 4.11): TDLib of a bot decides a skipped new message, an edit and a message of a channel by the identity of the message (I5): it delivers it unless it sent the message, or this or a newer version of it, as an update; a message loaded otherwise, for example by `getMessage`, isn't a delivered one (P7); the rule "PTS up to the start" holds only at a cold start (P9), never for the next instance of a hot handover (4.12 p. 1), which also postpones the updates of its first `getDifference` instead of dropping them; a session, which continues a session of the old instance, drops the `msg_id`s, which the old one received (seeded duplicate checkers, P1), and processes the updates without a sequence of a container with an old seq (I6), which other sessions drop (P8); HandoverDedup starts in Preparing and is reset by a cancel; every outcome except "known" is a line with the identifier, at most 20 a second | Real TDLib against the fake DC: a cold instance and the next instance of a hot handover (`xsingle_main_session` before `setTdlibParameters`) get skipped messages, a message loaded by `getMessage`, edits of a delivered and of an unknown message, the same and an older edit again, an update with the PTS of the start, a container with seq 2 twice, posts of a channel in order, an old post and an edit of a post, and a push during the first `getDifference` (S17; S11 and S13 with the new rules); with the session layer a hot handover, in which the server re-sends to the next instance Q4 during its first `getDifference` (W7), Q0 and M0, which the old instance received (P1), Q2s in a container with an old seq (W6), and M5, whose PTS the next instance passed before it grew (W5, the loss L2 of the report); the real server end to end (`test/restart/continuation_test.py`); unit tests of HandoverDedup started before the commit and cancelled; the mapping of the rules and mutations of the model to the code (`test/handover/model/README.md`, "The model and the code") | `wire-test` (S11, S13, S17) and `continuation-test` (C1) of `handover/CMakeLists.txt` with the test-only patches (`handover/README.md`); `handover-test`; `test/restart/continuation_test.py <harness build>/bot-api` | Pass: wire 70 baseline and 79 patch checks, continuation 62 baseline, 14 today and 48 continuation checks, end to end 19 checks with and 19 without continuation; with the patches 0005 and 0008 of v10.3.5 18 checks of S11, S13, S16 and S17 fail and 6 of C1: the next instance loses Q4, Q2s, M2 and M5 (the loss L2 of the report: their PTS is up to the start of its last `getDifference`) and receives Q0 again; all 10 mutations of the code of TDLib are killed (offline mutation runs, 2026-12-20): `TM1-s_rule_successor`, `TM2-identity_uses_have_message`, `TM3-identity_ignores_edit_date`, `TM9-edit_rollback` and `TM6-oldseq_unrestricted` by S17, `TM4-successor_drops_postponed` by S17 and C1, `TM8-old_rule` by S11 and C1, `TM5-oldseq_dropped`, `TM7-no_seed` and `TM10-no_continued_notice` by C1; all 5 mutations of the server are killed by `handover-test`: HandoverDedup started at the commit, not reset by a cancel or by a refused restart, a cancel, which keeps the entries or keeps remembering. Since step 3 the relay copies what a continued session drops as a repeat of what the old instance received, but didn't process, because it was closing |
| Step 2 of RC2 (report of 2026-12-20, 4.11): the main session `#0` of the old instance of a hot handover is handed over at the cut by facts. With `xfirst_main_session` (td-patch 0003) `#0` gets no new queries in every path of `SessionMultiProxy` (`send`, `resize_sessions`, `init`, `close_idle_sessions`; P10), its queries, which it didn't send yet, are sent by other sessions, and TDLib reports `xfirst_main_session_idle`, when it has no query in flight; the pause of the server ends only after that fact. `xrelease_first_main_session` (td-patch 0008) closes `#0` and hands it over, and is answered only after the session is published (P5); the server saves and copies the database only after the answer, so the next instance's `#0` continues it. A handed over session lives in the table by events (until it is continued and the continuing Session is closed, or its key expires), not 10 seconds (P6, 4.12 p. 3), and `auth.dropTempAuthKeys` keeps its key meanwhile. A cancel gives `#0` back to the old instance (a new `#0` continues the released session, also when the cancel comes during the release), and so does the second failure of the next instance; with session continuation the key step of td-patch 0004 is skipped | Real TDLib against the fake DC with the session layer: a query in flight in each main session at the start of the pause (W11), the release held by the test-only hold point of `handover/0090-test-only-hold-hooks.patch` (W22), a message parked on `#0` after the release, whose PTS the old instance's `getDifference` passed (W2), a callback query received and not acknowledged by the old instance on `#0` (P1), a resize and a change of `use_pfs` of the old instance in the overlap (W25), a cancel during and after the release (W8), the next instance held 11 seconds while another bot hands over sessions and syncs its keys, and a second attempt after the first one closed (W23, W23b); the real server end to end with three held requests, one of them in `#0` until the pause excluded it, and a callback query pushed to the released `#0`; the server's calls (`handover-test`); `test/restart/hot_handover_test.py`, whose key-step scenarios now run without session continuation, and whose failed cuts release and give back `#0`; CMake on fresh copies of `td/` with the patches applied by CMake twice, by hand and with former versions (`test/handover/guard_check.sh`) | `continuation-test` (W23, R0, R8) with the test-only patches of `handover/`; `test/restart/continuation_test.py <harness build>/bot-api`; `handover-test`; `test/restart/hot_handover_test.py`; `test/handover/guard_check.sh` | Pass: continuation 73 baseline, 14 today and 67 continuation checks (R0 and R8: 9 baseline and 18 continuation checks), wire 70 and 79 checks, end to end 24 checks with and 20 without continuation, guard check 16 cases (new: 0003 of v10.3.5 and 0008 of step 1 applied by hand are refused); 8 of 9 mutations of TDLib are killed (offline mutation runs, 2026-12-20): `TM11-send_to_first`, `TM12-reopen_first`, `TM13-idle_with_queries`, `TM14-release_answered_early` and `TM16-released_not_published` by R0, `TM17-hold_ignored` by R8, `TM15-record_ttl_expires` by W23, `TM19-no_resend` (the unsent queries of `#0` aren't sent by other sessions) by `hot_inflight` of `test/restart/hot_handover_test.py` with the harness server: offline the queries of `#0` are never sent, and the pause ends at its deadline; the unmutated control passes; `TM18-entry_dropped_at_continue` survived here: dropping the entry, when it is continued, instead of when the continuing Session closes, differs only in a race of threads between the drop and the registration of the key by the continuing Session with `TempAuthKeyWatchdog`; since round 2 of the final verification the hold point H8w makes the race deterministic, and W23b of the all-orders driver kills TM18 (see the row of the wire level below); all 8 mutations of the server are killed by `handover-test`: `xfirst_main_session` not sent, the pause without the fact "idle", the database saved without waiting for the release, no reset of `xfirst_main_session` at a cancel or at the start, a fact "idle" counted before the answer to the option, `#0` not given back after the second failure of the next instance, the key step not skipped; an unmutated copy passes. Since step 3 the relay copies what `#0` of the old instance received, but didn't process, and the seeded `#0` of the next instance drops as a repeat |
| Step 3 of RC2 (report of 2026-12-20, 4.11): the relay of pushes of td-patch 0008 and the close of the old instance by facts. With `xrelay_updates` every push, which a session of the old instance parses, is copied in the same step of the Session, before its receipt can be acknowledged and whatever the close flag is, to a journal of the bot in the process (`td/telegram/net/UpdateRelay.h`); the next instance takes the journal and becomes the consumer under one mutex (P13), handles the copies as pushes of a continued session, and copies its own pushes until it is normal (K2); the request is answered at the clean point: the relay markers came through the path of the pushes, and TDLib holds nothing (a running `getDifference` isn't waited for, 4.12 p. 2). The pause waits for it; the cut goes on at the answer to network-off without a quiet wait; the gate closes the old instance with its network on, never while it gets requests, by its lifetime as a logged failure, otherwise after TDLib answered `xrelay_updates` again (K5); the network-off close, its rounds, quiet waits, hooks and lines are gone; a cancel and a second failure of the next instance stop the relay; the next instance stops it after its authorization; the versions of messages outside of the common box and of edits are queued once by the instances, also when the old one queued them before the start (K4) | The exhaustive model with the decisions K1-K5 (`test/handover/model`); the journal on real threads under ThreadSanitizer, with 9 mutations of the header (`relay-test`); real TDLib against the fake DC with the session layer: a push held in a gap, whose `getDifference` the fake DC holds, at the start of the relay (W1), copies kept in the journal before the next instance exists and sent at once after its subscription (W14), a push to the continued `#0` of the next instance (K2), the instances in one `ConcurrentScheduler` as in the server (R3); the real server end to end with a callback query and a message pushed to the old instance in the overlap; the hot handover scenarios of the server with the new hooks `fail_relay_updates`, `ignore_relay_clean` and `ignore_database_saved`; the server's calls and the queued versions (`handover-test`); CMake on fresh copies of `td/` (`test/handover/guard_check.sh`) | `python3 test/handover/model/model_check.py`; `relay-test` (also in a ThreadSanitizer build); `continuation-test` (R3) with the test-only patches of `handover/`; `test/restart/continuation_test.py <harness build>/bot-api`; `test/restart/hot_handover_test.py`; `handover-test`; `test/handover/guard_check.sh` | Pass (2026-12-20): `relay-test` 129 checks, also under ThreadSanitizer without a report, and its mutations RM1-RM9 (no mutex at publication, a subscription in two steps, own copies sent or taken back, the journal erased with a producer or unread, a full journal dropping the direct copies, the journal cleared at the subscription, the index of producers read without its mutex) are killed, two of them by a ThreadSanitizer report; R3 8 baseline and 10 continuation checks, continuation-test 81 baseline, 14 today and 77 continuation checks, wire 70 and 79 checks; end to end 26 checks with and 20 without continuation (A relays, reaches the clean point before the cut, is closed with network; B subscribes and stops the relay; the query ring skips only the relay copies of Q1 and Q2); every scenario of `hot_handover_test.py`, the cuts take 0.0035 seconds; guard check 17 cases (new: 0008 of step 2 applied by hand is refused); the server mutations SM14-SM23 (the pause without the clean point, no `xrelay_updates`, the gate without the check of the relay, a cancel or a successor failure without the stop of the relay, the finish of the next instance before its authorization, no queued versions, no `xupdate_relay_id`, the lifetime before the routing, the quiet wait back) are killed by `handover-test`, an unmutated copy passes; TDLib mutations (offline runs of 2026-12-20): `TM20-no_publish`, `TM21-clean_at_once` (the request answered without the markers and the holds), `TM23-successor_no_copies` (K2) and `TM24-no_subscription` are killed by R3; `TM22-markers_ignored` (the clean point without waiting for the markers) survives: it differs only when a push, which a Session parsed before the relay, is still in the queue between the Sessions and Td at the start of the relay, which no offline test can order without the hold points H2 and H3 of report 6.6, which aren't implemented; the model's `no_clean` covers the rule, and the code is checked by review. Not covered: the hold points H1-H3 and H5-H9 with the enumeration of their orders, W3, W4, W9 and W10 with real TDLib (W9 and W15 are covered by `relay-test`), W12, W13, W16-W21, W24 and W26 for the relay |
| Step 4 of RC2 (report of 2026-12-20, 4.11 and 6.7): with the real server and both TDLib instances against the fake DC every update reaches `getUpdates` exactly once by its identity through a hot handover, at every boundary of its phases, which the fake DC holds by facts: messages of the private chat, supergroups and channels, edits of messages, which the new instance never saw, callback queries, chosen inline results and poll states, pushed in the normal phase; in the pause, while the old instance holds a message after a PTS gap and its `getDifference` is held (W1: the clean point waits and names the gap); in the cut to sessions without a connection (also to the released `#0`); in the overlap while the first `getDifference` of the new instance is held (W7); right after the old instance closed (parked for the continuation) and to the continued sessions. Also: the lifetime close of an old instance, which never becomes idle, with a held message, which `getDifference` never returns and only the relay gives to the new instance (W10, `Drop held` lists it); the cancel of the pause by its deadline and of the cut after the release of `#0` (W8: the new `#0` continues it); a refused relay; two failures of the new instance (4.8 row 7: the bot, created again from the copy of the cut, gets again the messages and posts, which the old instance delivered after the cut, the documented residue of this emergency path, which is checked exactly; nothing is lost); the rule S at a cold start (W27). The diagnostics of 7.4 and 5.4: TDLib numbers each `getDifference` and repair of one PTS with its source and the kind of its result, logs the received update state, the clean point with its markers and what it waited for, the relay counters of each instance at its close, every held message in `Drop held`, and the known skipped updates of channels separately; the detector of missing messages counts a range, which can be own unconfirmed sends, with the cause `outgoing_unconfirmed` (5.1, 5.2). No check of the tests of hot handovers asserts anything about elapsed time (since stage 5 the source check of `test/test_docs.py` also finds a time compared with an expression, a wait, a list of times, a value assigned from the clock and an order of events by the times of their log lines; since the review of round 3 (F1) also, in C++, a difference or an offset of times of the test, of lines or of messages, the time of a line in an order, and a local or a condition derived from them, with which it found 8 checks, now replaced by facts or the order of lines: the 10 seconds of a validity of the hand over, which no longer exists, in C9b, a window of 3 s and a bound of 6 s of the watchdog in `wire-test` S6 and S7, the order of three lines by their times in `wire-test`, two bounds of 0.1 s and 0.2 s in `successor-key-test`, and the bound of the micro-benchmark of the detector of missing messages in `handover-test`; the single-order W23 moves the clock of the table of handed over sessions by the test hook instead of waiting 11 s; the checks of hot handovers order events by the order of the log lines; three checks of times reported by the server or TDLib, not of elapsed time, are listed with their reasons: the uptimes of the instances at one request, the validity of a temporary key, and the rate limit of the summary line of td-patch 0005. A wait before a check of an absence remains, where an absence can only be observed over a time and no elapsed time is asserted: `hot_handover_test.py` `hot_key_cancel_logout` (5.5 s past the 5-second test hook of the key step) and `hot_option_failure` (8 s, four periods of the 2-second interval), `wire-test` S7 (12 s while the option is set)) | The real server against `restart-test-fake-dc --handover` (new commands `epush`, `ipush`, `ppush`, `cpush`, `gpush`, `mpush-gap`, `rpush`, `release-held`, `release <session> <query>`; held `getDifference`, answers to repairs of one PTS and to `msgs_state_req`, `updates.getChannelDifference`), with the 6 server mutations of 6.7; `relay-test` with the counters of each instance; the wire test with the new summary and every held message; the detector in `handover-test`; a check of the sources of the tests (`test/test_docs.py`, `TestSourcesTest`), which finds a comparison of a time quantity with a number in a check; CMake on fresh copies of `td/` with the versions of 0005 and 0008 of step 3 | `test/restart/continuation_test.py <harness build>/bot-api [<scenario>...]` (scenarios `kinds`, `lifetime`, `cancel_pause`, `cancel_cut`, `relay_refused`, `successor_failure`, `cold_start`; `--without-continuation` runs `kinds`), run by `test/run_all.sh`; `handover-test`; `relay-test`; `wire-test`; `python3 test/test_docs.py`; `test/handover/guard_check.sh` | Pass (2026-12-21): 115 checks with continuation, 24 without; the scenario `kinds` delivers 113 updates exactly once, A's clean point waited for its markers, a PTS gap and postponed PTS updates, B took the journal of the pause and the cut, the relay counters of A at its close count its copies, and `kinds` passed 4 runs in a row; the server mutations of 6.7: the request `xrelay_updates` not sent (A never relays; in `lifetime` B loses the held message) is killed by `kinds`, `lifetime`, `cancel_pause` and `relay_refused`; `xfirst_main_session` not sent by `kinds`, `lifetime` and `cancel_cut`; the guard started at the commit by `kinds` (two chosen inline results delivered twice); a cancel without the reset of the options by `cancel_pause` (the relay isn't stopped) and `cancel_cut` (no new `#0`); the gate without the routing survives the end-to-end test, because offline the new instance is connected within milliseconds after the switch, and is killed by `hot_handover_test.py` (`hot_routing`: requests never routed, `hot_inflight`: `getMe` fails with `500 restart`) and by `handover-test`; the release of `#0` not awaited survives it, because offline the release is published before the new instance starts and the hold point of `handover/0090-test-only-hold-hooks.patch` can't be set through the server, and is killed by `handover-test` and at the wire by `continuation-test` R0 (TM14 of step 2); the unmutated control passes. `relay-test` 136 checks, also under ThreadSanitizer without a report, and its mutations RM1-RM12 (RM10-RM12 of the counters of each instance) are killed |
| Review fixes of RC2 (stage 5, the review of the implementation): the clean point is strict: no running `getDifference` (4.12 p. 2); the relay markers come through the path of the pushes (I4 (a), the hold point H2 of `handover/0090`); the next instance keeps its update state at the cut state, neither saved nor confirmed beyond, until its Client is authorized (`xsuccessor_authorized`), and copies its own pushes until then; the journal is kept for a second attempt also after the close of the old instance; the relays identify instances by identifiers, which are never reused (the second attempt got the address of the failed first one and skipped its copies: found by the end-to-end test); after a second failure the old instance takes over the copies of the failed attempts (`xrelay_updates=false`), delivers them once and is closed with its network off (4.8 rows 5-7); a full journal is logged at once and fails the release of `#0`, which cancels the handover (row 8); I6 is limited by the seq of a `getDifference`, which started after the continuation (P8); the gate of the old instance asks for the clean point only after a pause with the relay, and accepts the answer only if the instance is still idle after the handler of the answer; an unknown `session_count` cancels a handover with session continuation; during a handover the server forgets no remembered query, poll state or version; the checks of hot handovers compare the order of log lines, not their times. The size against the estimate of 4.11 (about +560/-60 in TDLib): lines added/removed in the content of the patches from v10.3.5 to this release 0003 +93/-32 to +231/-35, 0005 +516/-18 to +649/-19, 0008 +348/-18 to +1489/-45, and the server (the numstat of `git diff v10.3.5 -- telegram-bot-api`) +541/-188; the diagnostics of 7.4 (the numbering of getDifference, the wait reasons of the clean point, the counters per producer of the relay) stay in 0008, which the review asked to split off (open) | The exhaustive model with the authorization of B in the sets with a failure of B, the limit of I6 and the mutations `markers_ignored`, `successor_saves_state`, `journal_erased_at_close`, `i6_limit_at_continuation` (each killed by a loss) and the variant `i6_unbounded`; `relay-test` 167 checks, also under ThreadSanitizer, with the relay mutations RM1-RM18 (RM13-RM18 of stage 5); `handover-test` with `test_rings_pinned_during_handovers` and the checks of the sources; continuation-test R9 (4.8 rows 5 and 6), R9b (row 7), R10 (H2, I4 (a), 4.12 p. 2) and R11 (I6); `continuation_test.py successor_takeover`; `hot_handover_test.py hot_unknown_session_count`; the TDLib mutations TM22 and TM25-TM30 and the server mutations SM24-SM35 | `python3 test/handover/model/model_check.py`; `relay-test`; `handover-test <Client.cpp>`; `continuation-test ... --only=R9,R9b,R10,R11`; `test/restart/continuation_test.py <harness build>/bot-api successor_takeover`; `test/restart/hot_handover_test.py <build> hot_unknown_session_count` | Pass; every mutation killed: TM22 (it survived in stage 3 without H2), TM25-TM30 by R9, R9b, R10 and R11; SM24-SM35 by `handover-test`; RM1-RM18 by `relay-test` under ThreadSanitizer; the model mutations by a loss |
| Completion of the review fixes of RC2 (stage 7): the strict clean point doesn't wait for a first synchronization, which never ended (an instance without network: every push is postponed until it ends, so it holds nothing, if it holds no postponed update), so the hot handovers with session continuation aren't cancelled by it; the cross-thread paths of the relay and of session continuation have no data race: the Sessions of two TDLib instances publish, B subscribes, A takes over the copies and the instances close on their own threads, A's Sessions send into B's `UpdatesManager`, and both instances share the table of handed-over sessions; the sets of `--full` (three updates, three sessions of A) lose and duplicate nothing beyond the documented K1, K3 and K5 | `hot_handover_test.py` (27 scenarios, among them the 11 with session continuation, which the clean point without the exception cancelled offline); a ThreadSanitizer build of the harness targets `continuation-test`, `telegram-bot-api` and `restart-test-fake-dc` (`-fsanitize=thread`; the server with `-DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF`, because the replaced `malloc` of the heap sampler is called while libtsan initializes, before any code of RC2) running continuation-test R0, R3, R8, R9, R9b, R10, R11 and `continuation_test.py` kinds, successor_failure, successor_takeover; R11 waits for the result of B's first `getDifference` before it makes the PTS gap (that `getDifference` starts before `#0` is continued, so it can't set the limit of I6; under ThreadSanitizer it was answered after M90 and M91 were created and returned both, so no gap followed: an order the test assumed, found with a kept log); the RC2 rows of the sets, which only `--full` has, judged by the rules of `model_check.py` section 1, one job at a time (the 11 sets of `--full` with three updates, three sessions of A, a failure of B and updatesTooLong in the pause: 24 jobs, 31 041 298 states; `test/handover/model/README.md`, results of stage 7) | `test/restart/hot_handover_test.py <build>`; `TSAN_OPTIONS=log_path=... continuation-test ... --only=R0,R3,R8,R9,R9b,R10,R11`; `test/restart/continuation_test.py <TSAN build>/bot-api kinds successor_failure successor_takeover`; `model_check.py --full` | Pass: all hot scenarios; continuation-test 29 + 42 checks and the end-to-end test 72 checks under ThreadSanitizer with 0 reports (a racy sanity program gives a report with the same options); R11 5 of 5 after the fix (3 with ThreadSanitizer); the full sets: 0 losses and duplicates of RC2 beyond K1 (rollbacks across the instances with an edit), K3 (up to 3 deliveries of a dual-routed `u1`) and K5 (a loss of `r1` only through the lifetime of A, none without it); the strict and the relaxed clean point reach the same 4 348 555 states; `--full` judged by `model_check.py` on 646 configurations, 406 477 682 states (RC2, the matrix, v10.3.5, the variants and 13 mutations on all 26 sets; `no_seed` on its 3 largest sets is beyond the memory of the container, and 12 mutations, which the bounded run kills, weren't run on the larger sets): passed |
| Final verification of RC2, round 2 (B1; the repetition was replaced by the identity of a container in the residue of round 3, below): the limit of I6 of a continued session comes from a `getDifference`, which started after the continuation, by facts also when the next instance continues several sessions at its resize: every continued session of a closed instance forces a `getDifference` (td-patch 0008, `Session::continue_session`; before, only the first one did), and a `getDifference`, during which a session was continued, is followed by one more (`UpdatesManager::after_get_difference`, `Run getDifference #<n> from on a continuation during getDifference`); before, the sessions continued while the `getDifference` forced by the first one ran left the limit to an unrelated `getDifference`, and a dual-routed update without an identifier in a container with a seq could be delivered twice in the normal phase (P8); the session `#0` released at the cut still forces nothing (a `getDifference` of A after a cancel would make an update in flight on its own session old and lose it, which the model shows) | The model: the resize of B as one step per continued session, which interleaves with the forced `getDifference`, and the set `us1` with three sessions and dual routing; RC2 must deliver a dual-routed `us` of the normal phase of B once with atomic and non-atomic `getDifference`; the mutations `i6_no_getdifference_after_continuation` (the code before) and its halves `i6_getdifference_not_repeated` and `i6_first_continuation_forces_only`. continuation-test R12 (B grows from one main session to three: the limit from a `getDifference` started after both continuations, by the order of the log lines), R12b (the order of B1 by facts: the fake DC holds the `getDifference` forced by S_1, while B grows again and continues S_2) and R12c (S_2 continued after the forced `getDifference` ended), each with a callback query routed in a container with the next seq to S_1 and S_2, also under ThreadSanitizer; the TDLib mutations TM31 (the code before), TM32 (no repetition) and TM33 (only the first continued session forces); the CMake guard of the fix and the case `review-0008-applied-manually` of `guard_check.sh` | `python3 test/handover/model/model_check.py`; `continuation-test ... --only=R12,R12b,R12c`; `test/handover/guard_check.sh` | Pass: the bounded model 656 configurations, 80 060 422 states (RC2 `us1 normal-BB` 1 atomic and non-atomic, it was 2 non-atomic; the three mutations killed by that duplicate, `i6_first_continuation_forces_only` only with three sessions); continuation-test 106/0 baseline, 14/0 today, 97/0 continuation checks; R3, R11, R12, R12b, R12c and the end-to-end `kinds`, `successor_failure`, `successor_takeover` under ThreadSanitizer with 0 reports; TM31 killed by R12b and R12c (Q delivered twice, no limit) and by the start of B (S_0 continued during its first `getDifference`, no limit until the resize), TM32 by R12b, TM33 by R12c; R12 alone saw both orders of the continuations and the forced `getDifference` in different runs, so only R12b makes the order of B1 by facts; `guard_check.sh` 21 cases |
| The wire level of RC2 (report of 2026-12-20, 6.6, acceptance 6.8.3; round 2 of the final verification): every scenario W1-W28 (and W1b, W18b, W23b) delivers every update exactly once by its identity at the TDLib boundary in every order of its held events; the clean point of the relay is checked again after the held PTS updates are applied after a repair of td-patch 0005 (td-patch 0008, found by W12) | The real TDLib against the fake DC with the session layer; the test-only hold points of `handover/0090-test-only-hold-hooks.patch` (H1a/H1b a push before and after its publication in the relay, H2, H3s/H3r the send and the arrival of a relay marker, H4, H5 the subscription of the next instance, H6/H8 the creation of a main Session, which continues a session, H8w the registration of a key with `TempAuthKeyWatchdog`, H7td/H7s the close of Td and of a main Session) and of the fake DC (H9: the answers of `getDifference`, acknowledgements, the re-send of an outbox); a driver (`handover/all_orders.h`) plays every order of the steps of a scenario, which their causes allow, by running it again with every prefix of choices; it waits only for facts (the reached and resumed lines of a hold point, the results of `getDifference`, lines and answers of the instances), a timeout only fails a run; the oracle is counted after every instance closed: no instance delivers an update twice, at least one does, an update without an identity at most as documented (RESTARTS.md: three deliveries); every instance runs in one `ConcurrentScheduler`, as in the server; TDLib mutations against the scenarios of each | `continuation-test <work dir> telegram_api.tl mtproto_api.tl --only=orders` (with the test-only patches of `handover/`; `test/run_all.sh` runs it with every other scenario) | Pass: 31 scenarios, 257 orders: W1 8, W1b 8, W2 12, W3 4, W4 3, W5 2, W6 2, W7 15, W8 4, W9 7, W10 3, W11 3, W12 12, W13 10, W14 10, W15 40, W16 5, W17 8, W18 12, W18b 18, W19 2 (I190 three times, the documented residue), W20 3, W21 12, W22 12, W23 8, W23b 6, W24 15, W25 6, W26 3, W27 2, W28 2, in about 140 s (the whole `continuation-test` 4.7 minutes: 106 baseline, 14 today and 128 continuation checks); wire-test, successor-key-test and `test/restart/continuation_test.py` (128 and 24 checks) pass with the hooks and the fix. Under ThreadSanitizer (the harness build of `continuation-test`) every scenario and R3, R10, R11, R12b pass; TSAN reports 4 to 8 data races, all in the vanilla TDLib code of the close of an instance, which the new scenarios reach more often: `Td::clear` resets the `TempAuthKeyWatchdog` of `Global`, while a Session, which starts on a thread of the network, registers its key through it, and `Td::close_impl` writes `close_flag_`, while `Td::send_update` reads it for the server time, which a Session updates; none is in the code of the td-patches or of the hooks (open). Before the fix W12 failed 3 of 12 orders (`xrelay_updates` never answered: the repair filled the gap, and nothing checked the clean point again). Mutations of TDLib (2026-12-21): killed by the scenarios: `TM1-s_rule_successor` (W2, 12 of 12 orders), `TM4-successor_drops_postponed` (W7, 7 of 15), `TM5-oldseq_dropped` (W6), `TM6-oldseq_unrestricted` (W28), `TM7-no_seed` (W18 1 of 12, W18b 18 of 18), `TM10-no_continued_notice` (W6), `TM12-reopen_first` (W25, 6 of 6), `TM13-idle_with_queries` (W11, 2 of 3), `TM14-release_answered_early` (W22, 12 of 12), `TM16-released_not_published` (W2, W22), `TM18-entry_dropped_at_continue` (W23b, 4 of 6: while H8w holds the registration of K_1 or K_2, the watchdog syncs without the dropped record), `TM20-no_publish` (W13, W14, W24), `TM21-clean_at_once` (W1, W12, W21, every order), `TM23-successor_no_copies` (W9, 7 of 7), `TM24-no_subscription` (W7, W9, W14), the new `TM34-no_check_after_repair` (W12, 3 of 12); not killed by the scenarios, but by the tests named before: `TM2-identity_uses_have_message` (S17), `TM8-old_rule` (S11, C1), `TM11-send_to_first` (R0), `TM15-record_ttl_expires` (the single-order W23 of the same run), `TM17-hold_ignored` (R8: a cancel during the release), `TM19-no_resend` (`hot_inflight`), `TM22-markers_ignored` (R10: in W1 and W21 the clean point also waits for the gap); W3, W4, W5, W8, W10, W15-W17, W19, W20, W23, W26 and W27 had no TDLib mutation of their own in round 2 (round 3 gave each one: "The wire level of hot handovers: a killing mutation per scenario" below) |
| Small fixes of round 2 of the final verification of RC2: (S4) the old instance accepts the answer of its clean point only if it sent no request to TDLib after the request of the clean point (a counter of requests), because TDLib can answer before such a request finishes and hold an update from its result (K5); (E2) the journal of the relay is kept for a second attempt of a failed next instance also when the next instance fails after the close of the old one and before the server handled that close, until the server says by the option `xsuccessor_last_attempt` (td-patch 0008), that it creates no other next instance: at the start of the second attempt and in a first attempt, whose old instance was closed before its authorization; (E4) during a long overlap the rings of queries, poll updates and message versions of the duplicate guard remember at most 65536 entries each, and forgetting one more is a failure, which is logged and counted, never silent; (S9) a version key is stored once | `handover-test`: the checks of the sources of the counter and of the server side of E2 (the second attempt and `on_predecessor_closed` tell the next instance, the option at every start), the unit test `test_ring_safety_limit` (the limit, the order of forgetting, the count, no failure without a handover, the count from zero at a new start); `relay-test` `test_second_attempt_after_failure_after_close` (also under ThreadSanitizer); continuation-test R9c (A closes, B fails without the option: the journal is kept, B' with the option at its start takes B's copies, delivers them once and erases the journal at its failure) and R9d (the option after the close of A: B erases the journal at its failure); `continuation_test.py successor_takeover` (only the second attempt is told); server mutations SM36-SM43 (source checks) and SM44-SM50 (unit test), relay mutations RM19-RM22 under ThreadSanitizer, TDLib mutations TM35-TM38 against R9c and R9d | `handover-test telegram-bot-api/Client.cpp`; `relay-test`; `continuation-test ... --only=R9,R9b,R9c,R9d`; `test/restart/continuation_test.py <harness build>/bot-api successor_takeover` | Pass: SM36-SM50 all killed, the control passes; RM1-RM22 all killed under ThreadSanitizer (RM1 by 34 reports in a separate run, because it makes the threads test run long), the control has 0 reports; TM35 (the rule before: the journal erased, when the consumer leaves without producers) killed by R9c, TM36 (the option ignored) by R9c and R9d, TM37 (only the option during the run ignored) by R9d, TM38 (the option not read at the start of the relay) by R9c; the E2E `kinds` found a flaw of the fake DC of `test/restart/` (1 of 2 runs, 3 of 3 under ThreadSanitizer): the answer to a repair of one PTS returned the deletion, which fills the gap of W1, with `pts_count` 1, which TDLib logs as an error (it expects 0 from the Telegram server, `UpdatesManager::on_get_pts_update`); the fake DC answers with 0 now, and `kinds` passed 4 of 4 runs and 2 of 2 under ThreadSanitizer; with the changes `test/run_all.sh` with the harness build passed (relay-test 179/0, the bounded model 656 configurations and 80 060 422 states, continuation-test 112/0 baseline, 14/0 today and 132/0 continuation checks with the 31 all-orders scenarios, `continuation_test.py` 129 and 24 checks), and under ThreadSanitizer R9, R9b, R9c, R9d, R3, R11, R12b and the end-to-end `kinds`, `successor_failure`, `successor_takeover` (73 checks) passed with 0 reports. Not covered: the model counts a failure of the next instance after the close of the old one as an emergency and doesn't judge it, so E2 rests on the tests; a next instance, which fails in the moment between the close of the old one and the option, leaves the journal (memory only, at most 100000 copies) until the next handover of the bot |
| Final verification of RC2, round 3 (N1; no instance repeats a `getDifference` since the residue of round 3, below): the old instance, which released its main session `#0`, runs no `getDifference`, which vanilla TDLib wouldn't run: only an instance, which never released its `#0` (the next instance), repeats a `getDifference`, during which a session was continued (td-patch 0008, `UpdatesManager::after_get_difference`, `on_release_first_main_session` from `xrelease_first_main_session`); the old instance waits for its next `getDifference` for the limit of I6 (`Process the containers with an old seq from the continued sessions until the next getDifference: the old instance runs no extra one`; K3), after it takes back `#0` after a cancel and after it continues the `#0` of a next instance, which failed twice; before, the repetition after the take-back made an update without an identifier in a container with a seq, which was in flight on its own session, old, and lost it | The model: the repetition only in B, the mutation `old_instance_repeats_getdifference` (the code of round 2), the option `--attribute` (a lost update in a container with a seq is `<item>@rc2`, if a `getDifference`, which RC2 forced or repeated, of the instance, which dropped it, was answered after its creation, else `<item>@gap`), the sets `m1,m2,cs1` and `m1,m2,us1` with dual routing, atomic and non-atomic, in the bounded run, which fail on any loss `@rc2`; a replay of every lost path of these sets in vanilla single-instance TDLib (model README, round 3); continuation-test R13 (the fake DC holds A's `getDifference` across the cancel after the release of `#0`, A's new `#0` takes back S_0 meanwhile; after the answer a callback query in a container with the next seq to A's own S_1 must reach the bot once), also under ThreadSanitizer with R12, R12b, R12c; the TDLib mutation TM39 (the code of round 2); the CMake guard of the fix and the case `round3-0008-applied-manually` of `guard_check.sh` | `python3 test/handover/model/model_check.py`; `continuation-test ... --only=R13,R12,R12b,R12c`; `test/handover/guard_check.sh` | Pass: the bounded model 678 configurations, 98 725 707 states, no loss `@rc2`, the mutation killed by `cs1@rc2` in 6 and `us1@rc2` in 12 final states, 29 of 30 mutations killed (`relay_not_fifo` survives); every loss of the new sets is the race of vanilla TDLib (a `getDifference`, which fills a PTS gap, makes the container old): vanilla single-instance TDLib with the same creations and routing of the server loses the same update in every lost final state, with the same arrival order in all but 2 or 3 per set, which need the arrival order of the dropping instance (the relay copy of a push, which A received while closing, reaches B after B's own next push, as a slower connection would); it can't explain the messages 149421624/625 (they have a PTS); continuation-test 116/0 baseline, 14/0 today, 134/0 continuation checks with the all-orders driver (31 scenarios, 257 orders); R13 in each of 7 runs, and in 3 under ThreadSanitizer, R12, R12b, R12c under ThreadSanitizer, 0 reports; TM39 killed by R13 (A ran `getDifference #2 from on a continuation during getDifference`, the query reached the bot 0 times), R12, R12b and R12c pass under it; wire-test 70/0 and 79/0; the end-to-end test 129 checks with continuation (with `cancel_cut` and `successor_takeover`) and 24 without; `handover-test` and `test_docs.py` pass; `guard_check.sh` 23 cases; the release build has 0 warnings |
| Final verification of RC2, round 3 (open items): (W26) an instance, which requests `getDifference` from the QTS of the cut state below its own QTS (the next instance until the server authorizes it, the old instance after the cut), skips the updates with QTS of the answer, which it applied before, as an applied push is skipped (td-patch 0008, `UpdatesManager::skip_applied_difference_qts_updates`, `Skip <n> updates with QTS up to <QTS>, which the instance applied before, ...`): vanilla TDLib applies the updates of a `getDifference` without a check of their QTS, so the next instance delivered an update with QTS once per `getDifference` until its authorization, also when the authorization came while the `getDifference` ran (the window is reachable in production: its first `getDifference` starts in TDLib before the Client is authorized, and a gap, a continued session or the repetition of B1 starts the next one); (S6/E6/T3) the journal of the relay keeps exact copies (a clone kept the network buffer of the push alive) and at most 100000 of them and 64 MiB of their bytes, and after the commit a journal, which didn't keep a copy, is broken until the next instance is authorized or the old one takes it over: the check of the old instance before its close fails with the error 409, and the server keeps it meanwhile, at the latest until its lifetime (`Keep retired TDLib instance of bot <id>: ...`; report 4.8 row 8): before, the old instance could close before the next one subscribed (after the routing timeout), and a push, which it received during its close, was lost, when the full journal didn't keep its copy; the residue of E2 (a journal kept until the next handover) is memory only, now at most these bounds, and no instance takes it (a new handover erases it); (TSAN) the reports at the close of an instance are two data races of vanilla TDLib, which are reachable with and without the td-patches, but harmless: the watchdog of `Global`, which `Td::clear` resets while a starting Session of the instance registers its key (an identifier of a dead or closing actor is dropped by the generation of its slot, whose memory is never freed, and the watchdog sends nothing after the close flag), and `close_flag_`, which `Td::close_impl` writes while `Td::send_update` reads it for the server time on the thread of a Session (only 5 drops the update, and it is set after every Session released its reference to Td); no change of TDLib; (W20) the removal of the pending update of a channel after `CHANNEL_PRIVATE` is asserted by the warning of td-patch 0008 | `continuation-test` W26b (5 orders, the authorization of B at every point of two held `getDifference`s from the cut QTS: `TM40-applied_difference_qts_updates_not_skipped` is killed in the 2 orders, in which the authorization comes after the request of the second one), W29 (a journal of 1 byte by the test-only option `xtest_relay_journal_bytes` of `0090`: 409 before B starts and after its subscription, clean after its authorization; TM41 and TM42 are killed), W20 (TM43 is killed in 3 of 3 orders); the whole `continuation-test` passes: 33 all-orders scenarios with 263 orders, 116 baseline, 14 today and 136 continuation checks; wire-test 70 and 79 checks; `test/restart/continuation_test.py` 129 and 24 checks; `relay-test` with `test_journal_bytes` and `test_journal_broken` under ThreadSanitizer, mutations RM23-RM27 of the bounds killed (RM2-RM22 still killed, RM1 hangs the test as before); `handover-test` checks the premises of the two races and the 409 branch of `Client::on_retired_relay_clean` in the sources (source mutations SM1-SM7 killed); under ThreadSanitizer W4, W18, W20, W26, W26b and W29 report only the two races (4 reports, classified by both accesses), and R3, R9-R9d, R11, R12-R12c, R13 none; `guard_check.sh` detects the 0008 of 7d63c99 as missing; the server side of the 409 is checked in the sources only, no end-to-end test fills the journal |
| Final verification of RC2, round 3 (6.8.3, a killing mutation per scenario): every scenario of the wire level (report RC2, 6.6) fails under a mutation of the mechanism, which it covers, and plays the orders of the events, which the report lists for it; the close of an instance is the held `td_api::close` (H7td), the acknowledgement of a push a held event of the fake DC (H9), the time, which a record of a handed over session lives, an event of the test (the clock of the table moved by `test_shift_handed_over_clock` of `handover/0090`) | The all-orders driver (`handover/all_orders.h`) with the new scenarios W1c, W3b and W11b and the changed W3, W4, W5, W8, W10, W11, W15, W17, W19, W23 and W26; 13 new TDLib mutations (TM44-TM53 with TM50a, TM52b and TM52c) and the old TM8, TM11, TM15, TM17, TM19, TM20, TM21, TM22 and TM2 against their scenarios | `continuation-test <work dir> telegram_api.tl mtproto_api.tl --only=orders` (with the test-only patches of `handover/`); the mutation runs of the verification (a TDLib patch applied to the harness td after `0090`, `--only=<scenarios>`) | Pass (2026-12-22): 36 scenarios, 292 orders, every one passes unmutated (`continuation-test` ALL OK: 116 baseline, 14 today and 139 continuation checks, 8.8 minutes); every scenario is killed by at least one mutation of its mechanism, see "The wire level of hot handovers: a killing mutation per scenario" below; TM2, TM50a, TM52 and TM52b survive their scenarios, for the reasons given there; with the new hook `wire-test` (70 and 79 checks), `successor-key-test` (25 and 38) and `test/restart/continuation_test.py` (129 checks with and 24 without continuation) pass; under ThreadSanitizer the 14 new and changed scenarios pass, and its 10 reports are the two known data races of vanilla TDLib at the close of an instance (no other); `test_docs.py` and `guard_check.sh` (24 cases) pass; the td-patches are unchanged |
| Review of round 3 of the final verification of RC2 (2026-12-22): (L1) the next instance of a hot handover keeps also PTS of channels and the date at the cut state until its Client is authorized (td-patch 0008, `UpdatesManager::keeps_cut_update_state`, `MessagesManager::save_kept_channel_pts`, saved by `on_successor_authorized`), as the common PTS and QTS, so that its second attempt, which opens the same database, gets again by its `getChannelDifference` the posts, which only the failed attempt got by its own: before, they reached no instance; (F1) the checks of the tests of hot handovers assert no elapsed time, also in C++ (see the row of step 4); (F2) W14 checks the FIFO of the relay; (F3) the losses of the race of vanilla TDLib in the model are pinned; documented then, fixed in the residue of round 3 (the next row): (C1) the cost of the table of handed over sessions under its mutex, (F4) a repeated `getDifference` of the next instance can make a container with a seq old on a main session of its own, which continues nothing | `continuation-test` W30 (new): A knows the channel, C3001 is never pushed, C3002 comes to B's `S_0` in a channel gap, B gets both by `getChannelDifference` and fails unauthorized, B' opens the same database and must deliver C3001 and request its first `getDifference` with the date of the cut state; the TDLib mutations `TM54-successor_saves_channel_pts`, `TM54b-successor_saves_date` and `TM55-relay_not_fifo` (W14); the extended source check of `test/test_docs.py` with its self-tests; `GAP_SEQ_LOSSES` of `model_check.py`; the findings and their judgement are in the verification's `round3-review.json` | Pass: W30 with the code before the fix failed in 2 of 2 orders (C3001 lost), with the fix it passes in 2 of 2; TM54 and TM54b are killed in 2 of 2 orders of W30, TM55 in 7 of 10 orders of W14 (all, in which the journal holds two or more copies: B delivers copies, whose PTS its first `getDifference` passed, in their order of arrival); the source check found 8 checks before the edits and none after; TM15 is still killed by the single-order W23, which moves the clock of the table instead of waiting; `test/run_all.sh` with the harness: 0 warnings, `model_check.py` 678 configurations (the pins hold, 29 of 30 mutations killed), `wire-test` 70 and 79 checks, `continuation-test` 116, 14 and 140 checks with 37 all-orders scenarios in 294 orders, `successor-key-test` 25 and 38 checks, `continuation_test.py` 129 and 24 checks; `server_test.py` selftest (184 checks) and dry (9 scenarios); under ThreadSanitizer W9, W12, W14, W20, W23, W30, C9b, R3, R9, R9b and the end-to-end `kinds`, `successor_failure`, `successor_takeover` with 0 reports; `guard_check.sh` 25 cases |
| TDLib doesn't change the log tag of a context, which actors on other threads share and read (td-patch 0009), so every line of a bot has the tag of its instance; the line `[#\0087968824.2]` of `hot_cold_without_flag` came from the former code | The former sequence of `GenAuthKeyActor::get_handshake_semaphore` and `Td::dec_stop_cnt` and the sequences of the patch with the real `ActorInfo::set_context` and `Actor::set_tag`, step by step and against an actor, which logs with the shared context on another thread; checks of the sources | `log-tag-test td/td/telegram` | Pass: the former sequence empties the shared tag and moves a tag of 17 characters to a new buffer, and about 10-13% of about 600000 lines get a wrong tag, 117-212 of them with a byte 0, the first one `[#\0087968824.2]`; with the patch 0 of about 1000000; with the sources without the patch 2 checks fail |
| Every answered request of a bot is counted exactly once, and the metrics page is valid | Scenarios compare the counted requests with the requests answered to the test; every page read by the tests is validated | `test/restart/restart_test.py` | Pass |
| Buffers, which TDLib allocates by the first use of a thread for the lifetime of the thread, aren't attributed to a bot | Exact memory of bots in the audit mode with and without `ClientManager::warm_up_threads` | `test/restart/hot_handover_test.py <build dir> hot_first_use_memory` | The part `tdlib` of the first bot is 0.4 MiB above that of an identical second bot instead of 2.4 MiB, and the first hot handover adds 7 KiB to the part `client` instead of 1 MiB |
| The total heap size is counted exactly | Comparison with statistics of glibc and jemalloc | `heap-sampler-test exact stress drift limits` | Equal to the byte |
| The memory estimate of a bot is unbiased and its reported standard deviation σ is right | A proof below; 1000 independent model heaps, the same in every run because of a fixed seed of the sampler, and 500000 with new samples; first allocations of 3990 new threads; 200 independent real servers | `heap-sampler-test bias first`, `verify_memory_accuracy.py offline` | Mean z within ±0.15 and coverage of 2σ 94.5-99% on model heaps; with new samples in each of 500 runs mean z of 200 heaps has the standard deviation 1/√200 and the mean within ±0.005 in every configuration (see [reliability of `bias`](#reliability-of-bias)); 93.8-95.2% on real servers; first allocations of new threads are sampled with the frequency `1 - 1/e` (within 5σ), and the allocation, which rechecks disabled sampling, is checked against a new countdown (a block with `p = 1` is sampled with its chunk as the weight) |
| Memory accounting doesn't break allocations | Concurrent stress of all allocation functions with pattern checks; all results and errors of each function | `heap-sampler-test stress api edge limits` | 0 errors with glibc and jemalloc, in the normal and audit modes |
| Memory accounting doesn't add latency or stalls | Concurrent A/B test of the server with and without memory accounting | `latency_ab.py` | No failures of 1080120 requests; an increase of p50, p99 and p99.9 latency is rejected; +0.9% CPU time per request |
| Residue of round 3 of the final verification of RC2 (2026-12-22): (F4) a callback query or another update without a sequence in a container with a seq, which a `getDifference` passed, while the container was on its way, is delivered once in a hot handover, whatever session it comes from, also a session of the next instance, which continues nothing (the server refused the continued one, or the old instance didn't hand it over); before, it was lost there, and also when a `getDifference` for a PTS gap passed it in the pause or the overlap. A container is told by its seq: an instance remembers the seqs, which a `getDifference` passed (td-patch 0008, `td/telegram/PassedSeqRanges.h`), so a repeat of a received container is dropped (P8, B1), no `getDifference` is repeated for the limit of I6 anymore, and the exception for the old instance (N1) isn't needed; in normal work TDLib isn't changed. (C1) An operation on the table of the handed over sessions uses only the records of its bot and the expired ones (`td/telegram/net/HandedOverSessions.h`) | The model: `--replaced`, one session of A, which B can't continue, with four sets (`REPLACED_SETS`); the exact final states of `GAP_SEQ_SETS` again; a dual-routed `us` created in the switch must be delivered once; the mutations `i6_received_again` (B1), `i6_only_continued_sessions` (F4), `i6_new_session_ignored`, `i6_ends_during_relay`, `i6_passed_in_scope_only` and the variants `getdifference_repeated` and `i6_always`; the comparison of the alternatives in the model README. `continuation-test` W31 and W31b (a new session of B, which continues nothing: the server forgot the key of S_1, or A didn't hand S_1 over), W32, W32b, W32c (a `getDifference` for a gap in the overlap, in the pause with a cancel, and before the relay started), each in every order, and R11, R12, R12b, R12c, R13; the TDLib mutations TM5, TM6, TM27, TM56-TM60, TM62 and TM63 (C9b); `relay-test`: the passed seqs against a set of all seqs (random getDifferences, containers and repeats, more than 1000 ranges) with TM64 and TM65, and the table against a full scan (200 000 random operations) and the counted uses of the records by one bot among 99 980 records of others, with TM61 and TM61b; the CMake guard of the fix and the case `round3d-0008-applied-manually` of `guard_check.sh` | `python3 test/handover/model/model_check.py`; `continuation-test ... --only=W31,W31b,W32,W32b,W32c,R11,R12,R12b,R12c,R13`; `relay-test`; `test/handover/guard_check.sh` | Pass: with the td-patches before the fix (for that run W31 and W31b waited for the end of a `getDifference` instead of the new line of the limit) W31 and W31b lost Q1310 in 2 of 3 orders each (every order, in which the answer comes after it), W32, W32b and W32c Q1323 in all 2, 6 and 3 orders; with it 0 of 17 orders fail. The model: 766 configurations, 86 845 845 states; `REPLACED_SETS` 0 losses (before `@rc2` in 6 to 62 and `@gap` in 21 to 169 final states of a set); a dual-routed `us` created in the switch is delivered once (before up to twice); 30 of 31 mutations killed. The TDLib mutations TM5, TM6, TM27, TM56-TM60, TM62 and TM63 are killed (TM56 by R12 and R12b: Q twice, the defect B1; TM57, the code before, by W31, W31b, W32b and W32c), and again TM15, TM46 and TM50, whose code changed, in the same orders as before; TM61, TM61b, TM64 and TM65 by `relay-test` (235 checks; an operation of one bot uses records at most 80 times among 99 980 records of others, a full scan 100 000 times). `test/run_all.sh` with the harness: 0 warnings, `wire-test` 70 and 79 checks, `continuation-test` 116, 14 and 148 checks with 42 all-orders scenarios in 311 orders, `successor-key-test` 25 and 38 checks, `continuation_test.py` 129 and 24 checks; `handover-harness` selftest and dry run; under ThreadSanitizer W6, W17, W23, W23b, W25, W31, W31b, W32, W32b, W32c, C1, C5, C9b, C12, R0, R3, R8, R9, R9b, R11-R13, the end-to-end `kinds`, `successor_failure`, `successor_takeover` and `relay-test` with 0 reports; `guard_check.sh` 26 cases |
| Test gaps of the final verification of RC2 (2026-12-22): four production lines of td-patch 0008 had no killing test: (1) a container, which an instance holds in a gap of seq, is processed, when a `getDifference` passed its seq (`process_pending_seq_updates`), (2) and (3) the authorization of the next instance saves PTS of channels and the date, which it kept at the cut state, and (4) the start of the relay of the next instance opens the scope of I6 (`start_successor_update_relay`), which matters, when its `#0` continues nothing | The all-orders scenarios W33 (1) and W34 (4), 6 orders each, and W30 (2, 3): the server authorizes the second attempt before or after the held answer of its `getChannelDifference`, and a cold start on its database follows; a TDLib mutation per line, TM66-TM69, which removes only it. The td-patches and the server are unchanged | `continuation-test ... --only=W30,W33,W34`; the mutation runs (`--only=W30,W31,W31b,W32,W32b,W32c,W33,W34`) | Pass: TM66 loses Q1333 in 6 of 6 orders of W33, TM67 lets a cold start deliver the posts again in 1 of 2 and TM68 start it from the old date in 2 of 2 orders of W30, TM69 loses Q1340 in 6 of 6 orders of W34; no other of these 8 scenarios fails under them; TM54 and TM54b are still killed in 2 of 2 orders. The whole `continuation-test` passes unmutated: 116 baseline, 14 today and 150 continuation checks, 44 all-orders scenarios in 323 orders, 0 failed (8 minutes); under ThreadSanitizer W30-W34 with their variants (31 orders) pass with 0 reports, and W12, W20, W24, W26, W26b and W30 three times with only the known data race of vanilla TDLib at the close of an instance (an earlier run found a data race of the test itself: W30, and by the code W12 and W20, replaced the extra answers of the fake DC without its mutex; `set_extra` takes it now); `test_docs.py` and `guard_check.sh` (26 cases) pass |
| A temporary key of a main session is dropped with the first `auth.dropTempAuthKeys` after it went out of use, by a fact on every path (its renewal, a lost key, a session, which nobody is going to continue), also during a hot handover, and no key in use is dropped; the release v10.3.6 kept the former key of a continued session and lost messages in normal work after every renewal ([below](#the-renewal-of-the-temporary-keys)) | A second table of the process with the keys of the live Sessions and the rule, which records are still needed (td-patch 0008); the exhaustive model `key_model.py`; the all-orders scenarios W35-W37 with the rules of the real server in the fake DC, on the branch and on v10.3.6 | `model_check.py --keys`; `continuation-test ... --only=W35,W35b,W35c,W36,W36b,W36c,W36d,W37,W37b,W37c`; the mutations TM70-TM79; `guard_check.sh` (the 0008 of v10.3.6 fails) | Pass (2026-12-23): the model of the keys has no fault in 12 sets and 5 more of `--full` (746 thousand states), 11 of 11 mutations killed; W35-W37c pass in all 50 orders, and with the td-patches of v10.3.6 34 of the 44 orders fail, in which TDLib continues a session, and none of the 6 of W35b; 12 of the 13 mutations, which were run (TM70-TM79, TM15, TM18, TM46), are killed on the wire, TM78 only in the model. The whole `continuation-test`: 116 baseline, 14 today and 159 continuation checks, 53 all-orders scenarios in 372 orders, 0 failed; `wire-test`, the end-to-end test in both modes, the bounded model and the other tests of `run_all.sh` pass; 23 scenarios under ThreadSanitizer with the known data race of `close_flag_` of vanilla TDLib only; `guard_check.sh`: 27 cases. W31 changed: a grown instance now drops a session, which it isn't going to continue, so the test keeps `xkeep_temp_auth_keys` set, until the third main session is allowed |
| No update in the answer to the repair of a single missing PTS (`updates.getDifference` with `pts_limit` 1) is lost, received twice or applied under a PTS, which isn't its own, and the send of an own message in it is confirmed at the PTS of the message, whenever the answer comes, also in both instances of a hot handover; v10.3.5 and v10.3.6 rejected such answers ([below](#the-answers-to-repairs)) | td-patch 0005: the update is processed with the PTS, which the server returned with it; td-patch 0008: the clean point waits for a running repair. The wire test: S14, and S18 with a message, a service message, an own message, an edit and a deletion as the update, with the missing PTS or a later one, in every order of the answer, the full `getDifference`, the push and the result of `messages.sendMessage`. The all-orders scenarios W38, W38b, W38c and W39 | `WIRE_TEST_ONLY=S14,S18 wire-test`; `continuation-test ... --only=W38,W38b,W38c,W39`; the mutations TM80-TM88 and TM34; `guard_check.sh` (the 0005 of v10.3.6 fails) | Pass (2026-12-23): the 230 cases of S18 and the 57 orders of the scenarios; with the td-patches of v10.3.6 74 of the 230 cases and all 48 orders of W38 and W38b fail; the 9 mutations TM80-TM88 are killed, and TM34 by W39. After the review S18 has 301 cases, of which 92 fail with the td-patches of v10.3.6, 154 without the patches and 7 with TM89; the checks of the patch in S11-S18 are 66. The whole `wire-test`: 73 baseline and 80 patch checks; without the patches the 42 baseline checks of S11-S18 pass and their 64 checks of the patch fail (127 of the 230 cases of S18). The whole `continuation-test`: 116 baseline, 14 today and 163 continuation checks, 57 all-orders scenarios in 429 orders, 0 failed; the end-to-end test `continuation_test.py` in both modes (129 and 24 checks; its fake DC answers a repair as the Telegram server now), `successor-key-test`, `repeated_message_test.py`, `hot_handover_test.py`, `handover-test`, `relay-test`, `log-tag-test` and `test_docs.py` pass; `guard_check.sh`: 28 cases; W38, W38b, W38c, W39, W1, W10, W12 and W21 under ThreadSanitizer with the known data races of vanilla TDLib only |
| A bot, which works for more than a day with renewals of every temporary key, hot handovers, lost connections, forgotten sessions and gaps, gets every update exactly once and confirms every send, except the losses in the documented limits of vanilla TDLib; the list of `auth.dropTempAuthKeys` never has a key, which nobody uses, and nothing, which the td-patches keep, grows ([below](#a-day-of-a-bot)) | A randomized run of the real TDLib against the fake DC with the rules of the production logs, 26 hours of a moved clock for every seed; the list of every state, which outlives a handover, with the fact, which ends it | `continuation-test ... --day-seeds=1,2,3,4` (`run_all.sh` runs these seeds at the same time); the mutations TM70-TM77, TM18, TM80, TM81, TM89 | Pass (2026-12-23): 40 of 40 seeds, 1 040 hours with 130 renewals and 240 handovers; the td-patches of v10.3.6 fail with the seeds 1-6 (295 updates and callback queries lost); 8 of 11 mutations are killed by 4 seeds, the other three by the all-orders scenarios |
| The review of v10.3.7 (2026-12-23), 8 findings: (key-table T1) a bot with `session_count` 2 lost in every hot handover what Telegram pushed to `#1` of the old instance after its close, and its key was dropped only by a poll, up to 5 seconds later; (tests T1 = normal work N1) no test of a repair, whose first held update has `pts_count` 2; (tests T2) the fake DC of W35-W37 answered repairs otherwise than Telegram; (T3) wrong numbers in this file; (T4) W36d never failed the request after the renewal; (N2) an instance, which wasn't started by a hot handover, lost skipped posts and edits of channels during its whole life; (N3) edits with a hidden date are told apart | td-patch 0003: with session continuation a bot with 2 main sessions uses both, and the reset of `xkeep_temp_auth_keys` causes the postponed request; td-patch 0005: only an update of a channel made before the cold start is old. The end-to-end scenario `two_sessions` and the edits with `edit_hide` in `kinds`, S17 and S18, W36d and W37c, the rule of the server about repairs in W16 and W35-W37c | `continuation_test.py <harness build> two_sessions kinds`; `WIRE_TEST_ONLY=S17,S18 wire-test`; `continuation-test ... --only=W16,W35,W35b,W35c,W36,W36b,W36c,W36d,W37,W37b,W37c`; the mutations TM89-TM92; `guard_check.sh` (the 0003 of v10.3.6 and the 0005 without the rule fail) | Pass (2026-12-23): each new test fails without its fix (TM90: a callback query, a post, a chosen inline result and a message lost after the close of the old instance; TM92: a post and an edit; TM91: W37c) or shows the gap of the tests (TM89: 7 of the 301 cases of S18). N3 is refuted: TDLib ignores `edit_hide` for bots (`MessagesManager.cpp`, `hide_edit_date`), so such an edit has its date, and three edits of one message with `edit_hide`, in the old instance, in the overlap and in the new one, come once each. The whole `continuation-test`: 116 baseline, 14 today and 164 continuation checks, 58 all-orders scenarios in 430 orders, 0 failed; the whole `wire-test`: 73 baseline and 82 patch checks; the end-to-end test in both modes: 143 and 24 checks; the day run: the seeds 1-40 again; `model_check.py` and its `--keys --full`; `guard_check.sh`: 30 cases; under ThreadSanitizer W16, W23, W23b, W35-W37c, W38c, `two_sessions`, `kinds` and the day run with the seeds 1 and 2, with the known data races of vanilla TDLib only. `test/run_all.sh` didn't parse with `sh`, since the day run was added (arrays of bash); it is fixed, and `test_docs.py` checks the scripts |
| The statistics port answers only requests with its access token and denies all requests while the token isn't set | Requests to every page with no, wrong, longer, shorter, differently cased and right tokens, other schemes and malformed credentials; the token in the option and in the environment variable | `test/restart/restart_test.py <build dir> stat_access options` | Pass |
| The Docker image passes options from environment variables and works | The entrypoint with a fake server; the real server started by the entrypoint; a container of the image | `test/test_docker.py` | Pass |
| During a hot handover updates are delivered, while the main session `#0` of the old instance has queries in flight, by `getUpdates` and by a webhook; only the cut and the start of the new instance delay them, and no update is lost, repeated under another `update_id` or skipped, whatever the poller does at the boundaries of the switch (v10.3.6 brought a pause for the whole wait, up to 10 seconds in production, which no test covered) | The fake DC holds the answer to a query in `#0`, for which the handover waits; the real server and real TDLib deliver updates of every kind meanwhile; the requests of the poller at every boundary, failures, cancels and changes of the webhook; random polls with seeds; mutations ("The delivery during the wait for the main session `#0`" below) | `continuation_test.py <harness build> slow_query slow_query_two_sessions slow_query_second_attempt slow_query_gap slow_query_allowed_updates slow_query_webhook webhook_changes cancel_wait close_in_wait random_polls`; `handover-test` (the order of the calls) | Pass (2026-12-24); v10.3.7 fails |
| An update older than all updates, which a main session remembers, and which Telegram sends again on a new connection, mostly at the cut of a hot handover, is acknowledged at once and skipped, and the session goes on, so no later update is lost; nothing is delivered twice; an old packet, sessions for files and sessions without continuation fail as before. In v10.3.8 the session failed, and what Telegram went on sending to it was lost ([below](#old-updates-which-telegram-sends-again)) | The production order and every other order of the re-send, of new updates and of the steps of a handover, with the measured rule of the server, which session gets the updates of a key; single and packed updates, a flood, the packets; the real server; the day run with old updates | `continuation-test ... --only=R14,W40,W40b`; `continuation_test.py <harness build> old_updates`; `continuation-test ... --day-seeds=1,2,3,4`; the mutations TM93-TM99; `guard_check.sh` (the 0008 of v10.3.8 fails) | Pass (2026-12-27): 84 orders, 40 seeds of the day run; v10.3.8 fails all 84 orders, the end-to-end test and 31 of 40 seeds; 7 of 7 mutations are killed |
| Between the cut and the commit of a hot handover, or its cancel, the old instance handles the answers of TDLib after the updates, which they need, so an answer about a chat or a user, which the instance didn't know, or whose title or name has just changed, is the same as without a handover, and every update is delivered once. Until v10.3.8 the instance kept all updates, but not the answers: such an answer failed a `CHECK` and crashed the server ([below](#answers-of-tdlib-in-the-cut)) | The answers to 13 kinds of requests and an update of every kind in one window between the cut and the commit or a cancel, with the real server and real TDLib: a preloaded library holds the thread, which read the answers from the socket, before the network was disabled, so the server isn't changed for the test; checks of the source of `Client::on_update` | `test/restart/continuation_test.py <harness build>/bot-api cut_answers cut_answers_cancel`; `handover-test` | Pass (2026-12-27): 90 checks; with the condition of v10.3.8 both scenarios crash at `Check chat_info != nullptr` and `handover-test` fails; without the buffer `my_chat_member` is delivered twice after the commit |
| A request, which sends a message, is answered, as soon as Telegram answers the query, which TDLib repeated after an error, whatever updates surround the answer: also if the answer has `pts_count` 0 and comes in a gap of PTS, during a `getDifference`, as the first update of a channel, during `updates.getChannelDifference`, also one, which doesn't return the message or ends before the answer, or during the first `getDifference` of a cold start; the send is confirmed once, a sent message is never reported as a failed one, and the log shows each such answer. Vanilla TDLib dropped the answer in some orders, and the request waited until the next full `getDifference`, up to 70 minutes in production, or forever ([below](#the-answers-to-repeated-sends)) | The matrix S19 of the wire test: real TDLib against the fake DC, 8408 orders of the answer and of the surrounding pushes, repairs and differences, for messages, albums, forwards and edits, in private chats, supergroups and channels, at a cold start and in both instances of a hot handover; the real server with sent messages in every phase of a hot handover; a mutation of each changed place; `guard_check.sh` with the patch 0005 of v10.3.8 | `wire-test` (`WIRE_TEST_ONLY=S19`); `test/restart/continuation_test.py <harness build>/bot-api sends`; `test/handover/guard_check.sh` | Pass (2026-12-28): 8384 of 8384 orders, 33 checks with the server; without the changes of TDLib 933 orders wait for another `getDifference`, forever or fail, and 553 have a wrong copy or an error; 10 of 10 mutations are killed; the 24 orders of a repeated edit show a defect of vanilla TDLib, which is left ([below](#the-orders-of-albums-forwards-channels-edits-and-handovers)) |
| No answer and no update of TDLib crashes the server, gives the bot a former name or text or gets lost, at whatever step of a hot handover it comes ([below](#the-order-test)) | The object files of the server with a fake `td::ClientActor`: 241 requests for all methods and 40 updates, each at every step of the handover, with the commit and eight cancels; a new method, handler or update without a case fails the test | `test/handover/order/order_test.py` | Pass (2026-12-28): 133 110 runs in 164 handovers; with the condition of v10.3.8 428 failures, 125 of them crashes |
| Within the documented limits the server works in the conditions of production: every request gets its right answer once and in time, every update comes once and in the order of its chat, `getUpdates` isn't late, and the process doesn't die, while two bots with 20 main sessions are handed over again and again, their keys are renewed and Telegram answers with errors, late, twice or not at all ([below](#the-whole-server-as-in-production)) | The unchanged binary under random load without a scenario against a fake Telegram server, whose rules were measured in production logs and which knows the right answers; the released versions fail in the ways of their incidents | `test/restart/world.py` | Pass (2026-12-28): 28 storms with 1 317 hot handovers and 284 228 requests, 4 days with the renewal of every key; v10.3.6, v10.3.7 and v10.3.8 fail with every seed |
| A session, which a hot handover continued, stays, however often its connections are closed; it is given up only after the server refused its messages 3 times without an answer to a query of the new Session between them (td-patch 0008) | The real TDLib against the fake DC: 10 closed connections of a healthy session with updates and answers between them, 5 connections without any data, a strict server, and every sequence of 4 events of a session; the whole server with 3 closed connections a second; 7 mutations | `continuation-test` C14-C17; `test/restart/world.py` | Pass (2026-12-28): 1296 of 1296 sequences; no session given up in 1 257 handovers with 52 942 lost connections ([below](#closed-connections-of-a-continued-session)) |
| The tests notice, when a fix of the hot handover is taken back ([below](#mutations)) | 31 mutations of one place each, compiled into the programs of the tests | `test/mutations/mutations.py` | Pass (2026-12-28): 31 of 31 are found |
| Documentation describes the code | All declared metrics are documented; all documented options and environment variables exist | `test/test_docs.py` | Pass |

## The wire level of hot handovers: a killing mutation per scenario

Acceptance 6.8.3 of report RC2 asks that every scenario of the wire level fails under its own mutation. The table lists
for every scenario of `handover/all_orders.h` the orders, which the driver plays (all of them pass with the code of the
branch), and the mutations of TDLib, which it kills, with the number of the failed orders (offline mutation runs of
2026-12-21 and 2026-12-22: the patch is applied to the harness td after `handover/0090`, `continuation-test` is rebuilt
and run with `--only=<scenarios>`; the unmutated td is restored and rebuilt after the runs). A scenario, whose mechanism
is vanilla TDLib, is killed by a mutation of the vanilla rule, which it relies on (TM8, TM49, TM52c).

| Scenario | Orders | Killing mutations (failed orders) |
|---|---|---|
| W1 a push held in a gap at the start of the relay | 8 | TM21 (8) |
| W1b a container of two messages held in a gap | 8 | TM21 (8) |
| W1c a push on its way to UpdatesManager (H2) at the start of the relay (new) | 3 | TM22 (2) |
| W2 a push parked on `#0` at the cut | 12 | TM1 (12), TM16 (12) |
| W3 a push parsed by A after its close began (H7td, H7s) | 4 | TM44 (1), TM20 (2) |
| W3b the same push, acknowledged before S_1 closes (new) | 3 | TM44 (1), TM20 (3) |
| W4 the acknowledgement of a push held in a gap left with the repair (H9, H7td, H7s) | 10 | TM20 (9) |
| W5 B's forced `getDifference` starts after the PTS of the parked M50 (H8, H9) | 4 | TM8 (4) |
| W6 a callback query in a re-sent container with an old seq | 2 | TM5 (2), TM10 (2) |
| W7 copies during B's first `getDifference` | 15 | TM4 (7), TM24 |
| W8 a cancel during or after the held release of `#0` (H4, H6, H9) | 3 | TM46 (3), TM17 (1) |
| W9 the next instance fails after its subscription | 7 | TM23 (7), TM24 |
| W10 the gate asks for the clean point while the gap is open, the close by the lifetime (H7td) | 12 | TM47 (3), TM21 (4), TM20 (11) |
| W11 a query in flight on `#0` at the pause, 6 new queries | 3 | TM11 (3), TM13 (2) |
| W11b queries, which `#0` didn't send yet, at the pause (new) | 2 | TM19 (1) |
| W12 an edit and a channel post held in gaps | 12 | TM21 (12) |
| W13 one message delivered by A and by B | 10 | TM20 (10) |
| W14 the copies before and during the subscription in order | 10 | TM20 (10), TM23, TM24, TM55 (7: in the orders, in which the journal holds two or more copies; B delivers the copies, whose PTS its first `getDifference` passed, in the order of their arrival, not by PTS, so W14 checks the FIFO of the relay; review of round 3, F2) |
| W15 two bots, callback queries | 40 | TM48 (40) |
| W16 a strict server refuses the continued `#0` (bad_msg 17) | 5 | TM49 (5) |
| W17 the server forgot a continued session | 8 | TM50 (6); TM50a survives |
| W18 updates without an identity unacknowledged at A's close | 12 | TM7 (1) |
| W18b 100 unacknowledged callback queries on `#0` | 18 | TM7 (18) |
| W19 an update without an identity on two routes, B authorized in every order | 6 | TM51 (3) |
| W20 a channel becomes private while its update is pending | 3 | TM43 (3) |
| W21 a callback query postponed during `getDifference` | 12 | TM21 (12) |
| W22 the release of `#0` held while B's `#0` is created | 12 | TM14 (12), TM16 (12) |
| W23 B's `#0` created before or after 10 seconds pass and another bot syncs | 8 | TM15 (5) |
| W23b B's growth and the registrations of its keys | 6 | TM18 (4), TM75 (2) |
| W24 a reply target loaded by B (P7) | 15 | TM20 (12); TM2 survives |
| W25 a resize and `use_pfs` of A in the overlap | 6 | TM12 (6) |
| W26 a QTS update held in a gap at the start of the relay (H7td) | 3 | TM52c (3); TM52, TM52b survive |
| W26b a QTS update fetched again before the authorization of B | 5 | TM40 (2) |
| W27 a cold restart and an old message again | 2 | TM53 (1) |
| W28 an old seq in normal work | 2 | TM6 (2) |
| W29 a broken journal of the relay after the commit | 1 | TM41 (1), TM42 (1) |
| W30 PTS of a channel and the date of a failed next instance, and a cold start after the second attempt (review of round 3, L1; new) | 2 | TM54 (2), TM54b (2), TM67 (1), TM68 (2) |
| W31 a callback query on a new session of B, whose former key the server forgot (F4; new) | 3 | TM5 (2), TM6 (3), TM56 (1), TM57 (2) |
| W31b a callback query on a new session of B in place of one, which A didn't hand over (F4; new) | 3 | TM5 (2), TM6 (3), TM56 (1), TM57 (2), TM58 (2) |
| W32 a `getDifference` of B in the overlap passes a callback query (new) | 2 | TM5 (2), TM59 (2) |
| W32b the same in A in the pause, with a cancel (new) | 6 | TM5 (6), TM57 (6), TM59 (6) |
| W32c the same in A, before or after the relay starts (new) | 3 | TM5 (3), TM57 (3), TM60 (1) |
| W33 a container, which B holds in a gap of seq, passed by a `getDifference` (new) | 6 | TM5 (6), TM6 (6), TM56 (6), TM59 (6), TM66 (6) |
| W34 a callback query on the new session of B's `#0`, which continues nothing (new) | 6 | TM5 (6), TM57 (6), TM69 (6) |
| W35 the renewal of the key of the continued `S_1` in normal work (2026-12-23) | 6 | TM70 (6), TM71 (6) |
| W35b the same, a session, which continues nothing: vanilla TDLib | 6 | TM71 (6) |
| W35c the same, the continued `#0` | 6 | TM70 (6), TM71 (6) |
| W36 the renewal of the key of A's `S_1` in every phase of a handover | 12 | TM18 (5), TM70 (5), TM71 (6), TM74 (1), TM76 (5), TM77 (9) |
| W36b the same, A's `S_0` before its release | 5 | TM18 (1), TM70 (2), TM71 (1), TM76 (2), TM77 (2) |
| W36c the same, B's continued `S_0` | 6 | TM18 (1), TM70 (6), TM71 (6), TM74 (3), TM76 (3), TM77 (3) |
| W36d the same, and the first request after the renewal fails | 6 | TM79 (2), and as W36c |
| W37 a handed over session, which B never continues | 1 | TM70 (1), TM72 (1) |
| W37b the session, which prepared a key for a next instance, after a cancel | 1 | TM70 (1), TM73 (1) |
| W37c as W37, and `xkeep_temp_auth_keys` is reset after the last registration of a key | 1 | TM70 (1), TM72 (1), TM91 (1) |
| W38 the only copy of the message of the missing PTS is in the answer to a repair, which comes during or after a `getDifference`, in A and in B (2026-12-23) | 24 | TM81 (24), TM45 (24), TM82 (4) |
| W38b the same with a message after the missing PTS | 24 | TM81 (24), TM82 (4), TM85 (24) |
| W38c the answers to the repairs before a `getDifference`, and a push of the same message | 6 | TM80 (2), TM83 (2) |
| W39 the answer to an own query of A fills the gap, while the gate waits | 3 | TM34 (1) |
| W40 old updates, which the server sends again in S_1, and new updates, in every phase of a handover (2026-12-27) | 42 | TM93 (42), TM94 (28 of 28), TM95 (28), TM99 (28 of 28) |
| W40b the same in `#0` | 42 | TM93 (42), TM94 (8 and 11 of 39 in two runs), TM95 (14), TM99 (30 of 30) |

A step, which doesn't complete, ends the exploration of its orders, so TM94 and TM99 have fewer of them.

On 2026-12-23 the fake DC of `continuation-test` got the answers of the Telegram server to a repair of one PTS (only the
first update, with its PTS in the state, [below](#the-answers-to-repairs)); before, it returned every later message with
the last PTS. The mutations of the scenarios with a repair (TM20-TM22, TM34, TM45, TM47 in W1, W1b, W1c, W4, W10, W12, W21)
were run again with it; their numbers in the table are the new ones. W21 has a gap of two PTS now, so that A runs a
`getDifference` and no repair. After the review of v10.3.7 the same day the repair follows this rule in W16 and W35-W37c
too, where it returns also an update of an unread session, as the Telegram server; the server assigns one message before
a gap of one PTS and two before a gap of two to the old session, and TM18 and TM70-TM79 were run again.

The mutations added in round 3 (each a patch of a few lines, written by the verification's `mkmut.py` against the
harness td with `0090`):

| Mutation | Change |
|---|---|
| TM44-relay_skips_closing | `Session::continue_update` copies a push to the relay only while the close flag of the instance isn't set |
| TM45-skipped_pending_unchecked | `skip_old_pending_pts_update` drops an old held update without the check of td-patch 0005 (vanilla) |
| TM46-released_not_taken_back | a released record of `#0` is never continued, so a cancel can't give `#0` back |
| TM47-clean_ignores_gap | `is_update_state_clean` ignores a running `getDifference`, a running repair, a PTS gap and postponed PTS updates |
| TM48-one_relay_for_all_bots | `UpdateRelays::get` returns one relay for every bot |
| TM49-refused_session_kept | bad_msg_notification 17 (msg_id too high) doesn't fail the session (vanilla rule) |
| TM50a-created_anew_no_too_long | no updatesTooLong after new_session_created of a continued session (vanilla rule) |
| TM50-created_anew_no_get_difference | TM50a, and no `getDifference` forced after the continuation of a session of a closed instance |
| TM51-own_copies_returned | the consumer of the relay gets its own copies back |
| TM52-applied_qts_update_again | a held update, whose QTS was applied, is applied again (vanilla rule) |
| TM52b-qts_update_applied_twice | TM52, and an applied or held QTS update isn't skipped or merged (vanilla rules) |
| TM52c-difference_from_next_qts | `getDifference` is requested from the QTS after the applied one (vanilla rule) |
| TM53-no_cold_start_rule | the rule "PTS up to the cold start" of td-patch 0005 isn't applied |
| TM54-successor_saves_channel_pts | `MessagesManager::set_channel_pts` saves PTS of a channel also while the next instance keeps the cut state (the code before the review of round 3) |
| TM54b-successor_saves_date | `UpdatesManager::set_date` saves the date also while the next instance keeps the cut state (the code before the review of round 3) |
| TM55-relay_not_fifo | `UpdateRelay::subscribe` gives the copies of the journal in the reverse order |
| TM5, TM6, TM27 (again) | I6 never, always, or without its end: `need_process_old_seq_updates`, `after_get_difference` |
| TM56-i6_received_again | in the scope of I6 every container with an old seq is processed, also a received one (the defect B1) |
| TM57-i6_only_continued_sessions | a container of a session, whose key continues nothing, is dropped (F4, the code before the residue of round 3) |
| TM58-i6_new_session_ignored | `UpdatesManager::on_new_main_session` does nothing |
| TM59-i6_ends_during_relay | the scope of I6 ends also while the relay is on |
| TM60-i6_passed_in_scope_only | the seqs, which a `getDifference` passed, are remembered only in the scope of I6 |
| TM61-table_full_scan, TM61b-table_full_scan_of_expirations | `HandedOverSessionTable` scans all records for one bot, or for the expirations (the code before C1; `relay-test`) |
| TM63-claimed_record_not_erased | the record of a continued session stays in the table, when the Session, which continued it, is closed (C9b counts the records); since 2026-12-23 the continuation itself erases it |
| TM18-live_keys_not_kept (again) | `add_used_tmp_auth_key_ids` leaves out the keys of the live Sessions, so a key is kept only after its registration |
| TM70-v10_3_6 | the rules of v10.3.6: the key of a continued record is kept, until its Session is closed, every record is kept, no request while two instances run |
| TM71-renewal_not_noticed | `Session::update_live_session` does nothing |
| TM72-unneeded_records_kept | a record with an index above the number of the main sessions is kept |
| TM73-successor_record_kept | the record of the session of td-patch 0004 is kept without `xprepare_successor_key` |
| TM74-records_not_awaited | `is_handed_over_session_needed` ignores `xkeep_temp_auth_keys` and `xsingle_main_session` |
| TM75-waiting_records_dropped | a grown instance keeps no record, which it didn't continue yet |
| TM76-no_request_in_handover | `drop_replaced_auth_keys` does nothing: a key replaced during a handover waits for its end |
| TM77-other_instance_ignored | the request during a handover keeps only the keys, which the watchdog itself registered |
| TM78-request_not_postponed | a request during a handover replaces the postponed one |
| TM79-unregistered_forgotten | the unregistered keys of a failed request are forgotten |
| TM80-order_guard | an answer to a repair with a known message, or with one, whose identifier isn't less than the one of the first held message, is dropped (v10.3.5 and v10.3.6) |
| TM81-late_dropped | an answer to a repair, which comes after the gap was closed or while `getDifference` runs, is dropped (vanilla) |
| TM82-repair_not_awaited | the clean point doesn't wait for a running repair |
| TM83-requested_pts | the update of the answer is applied under the requested PTS (vanilla) |
| TM84-send_not_marked | a confirmed own message isn't marked as known |
| TM85-next_dropped | an answer with a later PTS than the requested one is dropped |
| TM86-known_dropped | an answer with a message, which the chat has, is dropped |
| TM87-several_dropped | an answer with several updates is dropped (vanilla) |
| TM89-open_gap_answer_dropped | an answer in an open gap is dropped, if the first held update has another `pts_count` than 1 (vanilla, v10.3.5 and v10.3.6): 7 cases of S18 |
| TM90-session_reserved | a bot with `session_count` 2 leaves one main session to the next instance (v10.3.6): `continuation_test.py two_sessions` loses what is pushed to `#1` after A's close |
| TM91-reset_not_noticed | the reset of `xkeep_temp_auth_keys` causes no request, only the poll of the option |
| TM92-start_of_channel_ignored | every old update of a channel is old at a cold start (v10.3.6): S17 loses a post and an edit |
| TM88-late_empty_read | a late `differenceEmpty` is handled as one in time, which reads the held updates |
| TM93-too_old_update_fails_session | an update older than all remembered ones fails the session (vanilla, v10.3.8): R14 too |
| TM94-too_old_update_not_acked_at_once | its acknowledgement leaves with the next packet or after 30 seconds: R14 too |
| TM95-too_old_update_processed | it is passed on as a new update: the callback query and the inline result are delivered twice; R14 too |
| TM96-too_old_packet_processed | the rule applies to a packet, whose own `msg_id` is old, too: only R14 |
| TM97-every_session | the rule applies to sessions, which can't be continued, too: only R14 |
| TM98-unlimited_log | every old update is logged: only R14 (600 lines instead of 20) |
| TM99-rest_of_container_lost | the messages after an old update in its container are dropped: R14 too |
| TM64-oldest_range_forgotten, TM65-tail_of_range_lost | `PassedSeqRanges` forgets the oldest range instead of joining it, or the end of a range, from which a container was taken (`relay-test`) |
| TM66-pending_container_dropped | a container held in a gap of seq is dropped, when a `getDifference` passed it: the branch of I6 in `UpdatesManager::process_pending_seq_updates` is removed (vanilla rule) |
| TM67-kept_channel_pts_not_saved | `UpdatesManager::on_successor_authorized` doesn't call `MessagesManager::save_kept_channel_pts` |
| TM68-kept_date_not_saved | `UpdatesManager::on_successor_authorized` doesn't save the date |
| TM69-successor_start_no_scope | `UpdatesManager::start_successor_update_relay` doesn't open the scope of I6 (`start_processing_old_seq_updates`) |
| TM62-getdifference_repeated | a `getDifference`, during which a session was continued, is followed by one more (the code of B1 and N1) |
| TM15-record_ttl_expires (again) | a handed over record expires 10 seconds after the hand over; W23 moves the clock of the table by 11 seconds with `test_shift_handed_over_clock`, as the time would |

Mutations, which survive their scenario, and why:

- TM78 survives W36, W36c, W36d and W37 (it is killed in the model, `request_not_postponed`): vanilla TDLib repeats every
  request after 5 seconds, 6 times, and the repeated one drops, what the postponed one would have dropped.
- TM45 survives W4 and W10 (until 2026-12-23 it killed W10 in 1 of 12 orders): the next instance gets the copy of M41
  (M101) in a PTS gap of one and fills it with a repair, which returns M40 (M100); M41 is applied in order, never as a
  skipped update. It is killed by W38, where the answer to a repair comes after its gap was passed. W4's mechanism, the
  copy made when the Session parses the push, before its acknowledgement, is killed by TM20 (9 of 10; in the other order
  the old instance has the answer of its repair before its close and delivers M41 itself).
- TM34 survives W12 since 2026-12-23: the end of a repair checks the clean point now. The line, which it removes, is
  needed for a gap, which the answer to an own query fills: W39.
- TM50a survives W17: the `getDifference`, which brings the messages the server forgot with a continued session, has a
  second cause, the updatesTooLong of td-patch 0008 after the continuation of a session of a closed instance
  (`Session::continue_handed_over_session`, `need_get_difference`), which TM50 also removes (killed in 6 of 8 orders).
  A third cause, a continuation while a `getDifference` runs (the limit of I6 asked for the next one, until the residue
  of round 3), hid TM50 too, until W17 waited for the end of B's `getDifference` before B grows.
- TM52 and TM52b survive W26: the copy of QTS 52, which B postpones in its QTS gap, is dropped by vanilla TDLib, when
  a `getDifference`, which the fake DC answered before QTS 51 and 52 existed, returns an empty difference ("Drop 1
  pending QTS updates after receive empty difference"); the QTS gap is then filled by the next `getDifference`, so no
  applied update is held twice. TM52c, the `getDifference` by QTS, which W26 relies on, is killed (3 of 3); TM40 kills
  W26b, where the QTS updates are fetched twice.
- TM2 survives W24: in each of the 15 orders the skip check of R240 in B ("Deliver skipped updateNewMessage with server
  message 240 ...: added") found no loaded message, so W24 doesn't reach the case, in which a message loaded as a reply
  target and never delivered meets the check; TM2 stays killed by `wire-test` S17 (open).

W13 and W10 at the level of the server: the end-to-end test drives a server process, whose TDLib the hold points
can't hold (the test arms them in its own process), so these orders are played only in TDLib. The guard of the server
removes the second delivery whichever instance delivers first (`handover-test`, `test_dedup`, "in the other order"), and
`test/restart/continuation_test.py lifetime` closes the old instance by its lifetime (the hook
`retired_lifetime_seconds`), while its `getDifference` is held, the order, in which only the copy of the relay covers
the held message; the other order, the gap filled before the lifetime, is the normal close of `kinds`.

## The renewal of the temporary keys

**The defect of v10.3.6** (production logs of 2026-12-22 and 2026-12-23, 12 hours, one bot with 19 main sessions).
TDLib renews the temporary key of every main session once in 23-24 hours, 2 minutes before it expires, and tells the
server 0.1 s later to drop every key except those in use (`auth.dropTempAuthKeys`: "Delete all temporary authorization
keys except for the ones specified", https://core.telegram.org/method/auth.dropTempAuthKeys). td-patch 0008 of v10.3.6
kept the former key of a continued session in this list, until the Session, which continued it, was closed, so the
server kept the former session until its key expired. In 13 renewals 28 message identifiers were lost, in 21 gaps of
PTS, all 4.7 to 118.7 s after a renewal; the silent session of each gap (`Receive no updates from session with auth key`)
is the renewed one; the 3 of 5 checked identifiers, which Telegram still had, are incoming messages. v10.3.5, which
dropped the record after 10 seconds, lost nothing in 19 renewals. The lines of a renewal in both logs:

| Line | v10.3.5, 19 renewals | v10.3.6, 13 renewals |
|---|---|---|
| `Update auth key in session_id <S> to <K'>` | 0 | 0 |
| `Continued session_id <S> was created anew by the server` | +2 to 20 ms | +2 to 12 ms |
| `Run getDifference #<n> from updatesTooLong` | | +2 to 12 ms |
| `Start auth_dropTempAuthKeys except keys <...>` | +100 to 111 ms | +100 to 103 ms |

The lists of the last line are removed from the logs; by the code they have the former key in v10.3.6 and not in v10.3.5.

**What the server does** (assumptions of the tests, taken from these logs; the source is closed): it keeps a key with its
session, until the key is dropped or expires; it assigns some updates to a session, which nobody reads; `getDifference`
passes a part of them without returning them, and an answer never starts before the PTS, from which an earlier request
of the bot started. Callback queries, which no `getDifference` returns, weren't measurably lost: in the 13 windows of 118
seconds the bot received 0.992 ± 0.019 of the callback queries expected from the 6 minutes before and after (1.008 ±
0.016 in the 19 windows of v10.3.5); if the server had assigned a full share of 1/19 of them to the former session, the
ratio would be 0.947, 2.3 standard deviations lower.

**The window of vanilla TDLib.** Between the renewal and the arrival of the request, 0.1 s later, the server can assign an
update to the former session in every TDLib. If a `getDifference` passes it before the request arrives, or if it is a
callback query, nobody gets it. The `getDifference`, which the new session forces, starts 2 to 12 ms after the renewal. At
the rate of the losses of v10.3.6 (28 in 13 windows of 118 seconds) a window of 0.1 s loses 0.002 messages per renewal,
about one message in a month of this bot, which receives 14 messages per second (an estimate; no loss was seen in 19
renewals of v10.3.5). A `getDifference` after the answer of the request wouldn't return what an earlier one passed, and
the next gap of PTS brings everything else, so it would close nothing; the fix leaves this window as in vanilla TDLib.

**In a hot handover** `xkeep_temp_auth_keys` postpones the requests, until the next instance grew: 5 to 22 seconds from
the cut in the 11 handovers of these logs, and up to 5 seconds more, because the watchdog polled the option, if no key
was registered after its reset; now the reset causes the request (TM91). A key
renewed meanwhile, once in about two weeks for this bot (est.), would keep its former session for this time, also in
v10.3.5; now it is dropped at once, with the keys of both instances kept.

**The rule now**: the list has the keys, which the running main Sessions of the bot use in all instances of the process,
and those of the handed over sessions, which a Session is still going to continue
([td-patches/README.md](td-patches/README.md) lists the fact, which ends the use of a key on every path). Checked by

- the exhaustive model of the keys, `test/handover/model/key_model.py` (section 6 of `model_check.py`): 12 sets without a
  fault, 11 of 11 mutations killed, among them the code of v10.3.6;
- the all-orders scenarios W35-W37 of `continuation-test` with the rules of the server above, on the code of the branch
  and on the td-patches of v10.3.6 (a7af5ed) with the same tests (2026-12-23):

| Scenario | Orders | The branch | v10.3.6 |
|---|---|---|---|
| W35 the renewal of the key of the continued `S_1` in normal work | 6 | all pass | 6 fail: the messages before a gap of two PTS and a callback query lost, or the former key kept |
| W35b the same, a session, which continues nothing | 6 | all pass | all pass |
| W35c the continued `#0` in normal work | 6 | all pass | 6 fail |
| W36 `S_1` of A at any point from the start of the relay to A's close | 12 | all pass | 5 fail |
| W36b `S_0` of A before its release | 5 | all pass | 2 fail |
| W36c the continued `S_0` of B before or after A's close and B's growth | 6 | all pass | 6 fail |
| W36d the same, the first request fails | 6 | all pass | 6 fail |
| W37 `S_2`, which B with one main session less never continues | 1 | passes | fails |
| W37b the session, which prepared a key for a next instance, after a cancel | 1 | passes | fails |
| W37c as W37, `xkeep_temp_auth_keys` is reset after the last registration of a key | 1 | passes | fails |

W35 also checks that the lines of the table above come in the order of the production log. With v10.3.6 its log has the
signature of production: `Filling gap in PTS ... Receive no updates from session with auth key <the former key>`, and the
answer of this `getDifference` passes the PTS of the message without returning it. An update, which the server assigned to the
former session before the first request, is lost in the same orders of W35 and W35b, so as in vanilla TDLib: the callback query
in 3 of 6, the messages in the one, in which a `getDifference` was answered between them and the request; a message before
a gap of one PTS, which a repair fills, isn't lost. If A renews
a key within a second before its close, its watchdog has no time for the request, and the next one is that of B after its
growth, right after A's close (3 of the 12 orders of W36).

The mutations of the code are TM70-TM79 in the table of the
[wire level](#the-wire-level-of-hot-handovers-a-killing-mutation-per-scenario).

## The answers to repairs

**The defect of v10.3.5 and v10.3.6** (one bot with 19 main sessions, the logs of v10.3.5 and of 12 hours of v10.3.6). When
TDLib holds updates after a gap of one PTS, it requests the missing one (`UpdatesManager::repair_pts_gap`). td-patch 0005
rejected the answer, if the chat had its message, or if the identifier of its message wasn't less than the one of the
first held message, and relied on the next `getDifference`. The facts of the logs:

| Fact | v10.3.6 | v10.3.5 |
|---|---|---|
| Answers to repairs, each with one update | 18836 | not logged |
| The PTS of the returned state is the requested one | 18788 | |
| It is a later one | 48, of them 14 while the gap was still open (13 rejected, 1 ignored) | |
| Ignored answers in an open gap, because the first held update had `pts_count` 2 or more | 219; 34 of these gaps went to `getDifference`, the others closed before it | the same code |
| Rejected answers | 59 | 256 |
| of them with the update of the requested PTS, so rejected by mistake | 46: 41 own messages, 5 incoming ones | at least 209 |
| of them with a later update | 13, all own messages | |

After 17 rejections of v10.3.5 the log has the identifiers of the next `getDifference`: it omitted the rejected message in
10. So a rejected or ignored answer can be the only copy of a message. All 28 identifiers, which v10.3.6 lost in these
logs, belong to [the renewal of the temporary keys](#the-renewal-of-the-temporary-keys): the server had assigned them to a
former key, so `getDifference` omitted them. But in 8 of their 21 gaps TDLib already had the answer to a repair with the
missing message: it rejected one and ignored 7, whose first held update was the result of an own query with `pts_count` 2.
A rejected own message stayed unconfirmed, until a later copy came or TDLib requested it by its number (one of them was
reported as missing and then recovered).

**What the server does** (an assumption of the tests, taken from these logs): a repair returns the first update after
the requested PTS, which the server didn't hand over yet, and the PTS of its state is the PTS of this update. In all 13
rejected answers with a later PTS the difference of the PTS was at least the difference of the identifiers to the held
message, and in the one, which returned the held message itself, it was the PTS of this message; every later copy of the
148 messages, which a repair of v10.3.5 applied and which came again, had the PTS of the repair.

**The rule now** ([td-patches/README.md](td-patches/README.md)): the update is processed with the PTS of the returned
state, as if it were pushed, whenever the answer comes. If the server ever returned an update with another PTS than its
own, the result would be the one of vanilla TDLib, and the server of the bot would still remove a repeated message by its
identity. After a release compare the lines `Receive in the answer to the repair of PTS ...` with repeated incoming
messages of the phase `normal` ([METRICS.md](METRICS.md#repeated-and-recovered-messages)): such a repeat would refute the
assumption.

**The tests.** S14 has the lines of the log and the cases one after another in one instance: a later message, a message,
which the chat has as a reply target, the held message itself, messages, whose identifiers and PTS have different orders
(an own and an incoming one), an answer after the gap was closed and one with a message, which nothing else returns. Two
checks of the former S14 failed with the new rule, because they checked the rejection itself, with a state PTS, which
the server never returns (that of the requested PTS for a later message); they are replaced. S18 runs 301 cases, each in
its own instance (71 of them with a held deletion of 2 messages, `pts_count` 2, instead of a held message), and checks
that every update is received once, that the send of an own message is confirmed once and that it is never a new
message, if the answer has its `updateMessageID` (as all answers of the log), and that the saved PTS is the last one. In
W38-W38c both instances of a hot handover repair the same PTS, only the first answered repair has the message, and the
gate closes the old instance as soon as it reaches the clean point.

## Old updates, which Telegram sends again

**The loss in v10.3.7** (production logs of 2026-12-22 to 2026-12-25). Telegram sends the unacknowledged messages of a
session again, when a new connection carries it. At the cut the old instance A switches its network off and on, so all its
sessions open new connections, and in 2 of 66 handovers of v10.3.5-v10.3.7 4 sessions received updates, which Telegram
had created 15 to 50 minutes before, 3 to 16 milliseconds after they connected; it never happened outside of a handover.
A session remembers the `msg_id` of its last 1000 to 2000 updates, there of 14 to 35 minutes. Vanilla TDLib fails a
session, which receives an older one, because it can't tell, whether it is new, and opens another one with the same
temporary key. For a bot this loses updates: Telegram sends each update of a key to one session, and the log shows,
which: the last one with a query outside of `invokeWithoutUpdates`. A wraps all its queries after the cut, so the new
session got none, and Telegram went on sending the updates to the failed one for 72 seconds, until A closed. 48 messages
came back by repairs of missing PTS, one didn't, and callback queries can't come back.

**The change.** `SessionConnection::on_slice_packet` acknowledges such an update at once and skips it, and the session goes
on, if it can be continued (td-patch 0008, [td-patches/README.md](td-patches/README.md)). Whether an old update is new to
the bot, stays unknown, so one, which Telegram never sent before, is lost, as before; the log line names it.

**The rules of the server in the tests.** The day run and the fake DC of `test/restart/` gave the updates of a key to the
session, which the client used last, that is, to the one, which A opened instead of the failed one, and so didn't show
the loss. Now `handover/fake_dc.h` has the rule of the logs (`FakeDc::update_session`), keeps an update, whose
acknowledgements are lost, until the next ones, and sends 2100 newer updates, which make it old. The scenarios of
`handover/all_orders.h` name the session of a push; all of them but C7 and W31b name the one, which the rule chooses
([handover/README.md](handover/README.md)), so they and their mutations didn't change. In the end-to-end test a bot,
whose server was started again with the keys of its database, sends requests now, until its new sessions get the updates,
as a working bot does: until then Telegram sends the updates of a key to its former session. `close_in_wait` also had a
race of its own: it pushed updates, before the instance created after the method `close` had synchronized, and vanilla
TDLib drops a query, which comes during the first `getDifference` of a cold start; now it waits for the synchronization.

**The results** (2026-12-27).

| Test | With the change | v10.3.8 |
|---|---|---|
| W40, W40b: 7 steps in 84 orders | all pass | all fail |
| R14: 15 checks of the skipped updates | all pass | 14 fail |
| R14: 5 checks of packets, sessions for files and without continuation | all pass | all pass |
| `continuation_test.py old_updates`, the real server | 17 checks pass | fails at the wait for A's sessions after the cut: the session, to which Telegram sends the updates, is the failed one, which nobody reads |
| The day run, seeds 1-40 | 40 pass | 31 fail: all of them with old updates; 583 failed sessions, 88 updates with PTS and 23 callback queries lost |

In the 40 seeds of the day run 913 old updates were sent again, after the bot had received them, and none of them was
delivered again; of 928, which the fake DC never sent before, 374 were lost (the limit above), and the others came with
`getDifference`, with a repair or before they became old.

**ThreadSanitizer.** R14, W40, W40b, W23b and W35, the end-to-end scenarios `old_updates`, `kinds`, `two_sessions` and
`close_in_wait` and the seeds 1 and 3 of the day run pass; the 4 reports are the known races of vanilla TDLib.

**Callback queries in a container with an old seq.** A bench with old updates suggested a side effect: 10 callback
queries lost in 12 runs with the change, 1 with v10.3.8, because a session opened anew starts the rule of the handover
for containers with an old seq (I6). 200 runs show, that it was the chance of a few seeds:

| The day run, seeds 1-40 | Lost in a container with an old seq | in a handover |
|---|---|---|
| with the change, no old updates (`--day-old-share=0`) | 22 | 0 |
| v10.3.8 (TM93), no old updates | 25 | 0 |
| with the change, old updates (two runs) | 25 and 37 | 0 |
| v10.3.8 (TM93), old updates | 44 | 1 |

The loss is the one of vanilla TDLib in normal work, with and without old updates and handovers: a container with a seq,
which arrives, while a `getDifference` runs, or which waits behind a gap of the seq, is dropped after it, because the
answer has its seq, but not its callback query. In a hot handover it is processed once (I6). A failure of a session in
v10.3.8 can save such a query only between the failure and the end of the next `getDifference`, and the updates, which it
loses, are many more. In the day run a fifth of the callback queries of every second seed has a seq, and pushes are
delayed much more often than in production. There at most 3 of 100 callback queries come in a container with a seq, and in
48 hours of the logs of v10.3.4-v10.3.7 a `getDifference` filled a gap of the seq 37 times, about 18 times a day. Each
gap has exactly 101 numbers: the seq of Telegram jumps, and one container waits behind the jump. Of the 10 in the 12
hours of v10.3.6 3 fell in a hot handover and were processed, 7 were dropped, none of them near an old update. For
v10.3.8 to save one of them, the jump must come within about a second after a session failed: est. 0.8 jumps an hour,
4 failures in 66 handovers, 1 case in 70 000 handovers. So no order of events was found, in which the change makes
production worse, and the rule of normal work wasn't changed (the owner's decision).

## Closed connections of a continued session

**The defect** (td-patch 0008 up to v10.3.8). A continued session was given up after 3 closed connections within 60
seconds after its continuation, whatever came between them. The rule was for a server, which refuses the state of the
session, but it also met a healthy session in a bad network. What the server kept for the session was lost; and if it
happened in the old instance of the next handover, the replacement made only queries in `invokeWithoutUpdates`, so the
server went on sending the updates to the session, which nobody read. The whole-server run with 3 closed connections a
second for two bots lost 9, 19 and 32 updates in 3 seeds of 60 seconds. The complete logs of v10.3.5, v10.3.6 (12
hours) and v10.3.7 have 836 continued sessions, no line `Give up`, no line about a refused `seq_no` and 3 connections
closed with an error, each of a session, which failed for another reason (an old update). So it never happened there,
and Telegram accepted the state of every continued session.

**Which event proves what.** A server, which refuses a message, ignores it and answers with `bad_msg_notification`
(https://core.telegram.org/mtproto/service_messages_about_messages): 32 and 33 for the `seq_no`, 19 for a repeated
`msg_id`. After these TDLib closes the connection, after 16 and 20 it sends the message again, and after 17 it fails the
session at once. The server accepted a message of the new Session for certain, when it answers (`rpc_result`, also with
an error) a query, which this Session sent. Not a proof: an update or a pong, because they don't depend on the `seq_no`
of the client; the answer to a query of the closed Session; an acknowledgement, because TDLib reports the quick
acknowledgement of the transport in the same way, and it comes before the message is checked.

| Rule | What it does wrong |
|---|---|
| Before: any 3 closed connections within 60 seconds | gives up healthy sessions; after 60 seconds, for example, if the network was down first, a refused session is never given up |
| Count closed connections, between which the server sent nothing | a network, which fails right after the handover, before anything is received, gives up all main sessions at once; a refused session, to which updates or pongs come between the refusals, is never given up |
| Count closed connections, reset by an answer to a query of the Session | the same first case; a session without queries has no answer, so 3 closed connections give it up |
| Never give up after the first answer | the same two cases; a refusal, which begins later, is never answered with a new session |
| Count refusals only, for ever | three refusals in the whole life of a session give it up, although it worked between them |
| **Now: count refusals only, reset by an answer to a query of the Session** | see "What remains" |

The number 3 is the former one: a refusal costs only a new connection, and a `seq_no`, which is a little too low, is
right again after the next messages. The code of the error can't tell a refusal: a connection, which is closed with
`Broken pipe`, has the code 32 as well (`EPIPE`), so `SessionConnection` reports the refusal itself
(`Callback::on_message_refused`).

**The tests** (`handover/closed_connections.h`, the scenarios C14 to C17 of `continuation-test`, the real TDLib against
the fake DC).

| Scenario | What is checked | Result |
|---|---|---|
| C14 | 3, 5 and 10 closed connections of all three sessions, with updates and answers between them and the delays of TDLib; 3 more in the old instance during the next handover | the same `session_id`s, 105 updates, each once |
| C15 | 5 connections of every session at once, on which nothing is received, right after the continuation | the same `session_id`s, the queued updates once |
| C16 | every message of a session is refused with 32 or 33: at once, alone or with pongs and 2 updates between the refusals, after the first answer; 10 notifications 16 and 20 | given up after 3 refusals, the replacement and the other sessions work; not given up by 16 and 20 |
| C17 | every sequence of 4 of the 6 events: an answer (true or an error), an answer to a query of the closed Session, an update, a pong, a closed connection, a refusal | 1296 of 1296 as the reference says; 19 sessions given up, 7 handovers, 903 updates, each once |

C17 with 5 events passes too: 7 776 of 7 776 sequences, 228 sessions given up. 3 of its 19 runs said first, that a
session has no connection after a closed one: the fake DC read the last packet of the closed connection after the first
one of the next connection and moved the session back to the closed one. The fake DC is corrected; TDLib had got the
pong on the new connection in the run, whose log was complete.

The reference of C17 is three lines long: count the refusals, begin again at an answer, 3 give the session up. In C16
the updates come only between the refusals, because what the server sends after the last one is lost with the session.

| Mutation (`test/mutations/mutations.py`) | Killed by |
|---|---|
| The former rule (`closed-connection-refusal`) | C14, after the third closed connection |
| Refusals never give a session up (`refusals-not-counted`) | C16: not given up after 17 connections |
| An update counts as an answer (`update-is-acceptance`) | C16: given up with the connection #5 instead of #3 |
| A pong counts as an answer (`pong-is-acceptance`) | C16: not given up after 16 connections |
| The answer to a query of the closed Session counts (`old-answer-is-acceptance`) | C17 |
| An answer doesn't count (`acceptance-ignored`) | C17 |
| An error doesn't count as an answer (`error-is-no-acceptance`) | C17 |

**The whole server.** The mode `storm` of [the whole server](#the-whole-server-as-in-production) closed at most 2
connections of a session in a minute, because the defect was known; now the default mix closes 3 a second (`closes=3`)
without a limit (`losses=100`), which lose about 8 times more connections than before.

| Run | With the former rule (0fd479f) | Now |
|---|---|---|
| 4 storms of 30 seconds, as in `test/run_all.sh` | 0 of 4 pass, 10 updates lost | 4 of 4 pass |
| 4 storms of 60 seconds | 0 of 4 pass, 50 updates lost | No update lost; one seed failed with 7 late answers, see below |
| 28 storms of 300 seconds: 1 257 handovers, 275 916 requests, 52 942 lost connections | not run | No session given up; 26 of 28 pass, the other two show known limits of vanilla TDLib |
| 4 days (`day`, 24 hours each): 107 handovers, 82 488 requests, 4 028 lost connections | not run | No session given up; 3 of 4 pass, the other one failed by a mistake of the test |
| With the corrected test the 4 storms of 60 seconds, the failed day and 12 storms of 300 seconds, among them the failed seeds; the latter: 571 handovers, 123 155 requests, 22 993 lost connections | not run | All pass |

The four failed seeds aren't of this change. In one storm of 60 seconds a request of `auth.dropTempAuthKeys`, which was
on its way, dropped a key, which a session had bound 23 ms before; the session noticed it 30 seconds later, and 7 sends
waited for the `getDifference` in it (RESTARTS.md, "Limits": the request can meet the replacement of a key). In the 28
storms an album was answered in the order, in which TDLib confirmed its messages; and 2 callback queries were lost,
because the session replaced its key, while its connection was closed, and the instance closed before the first query
with the new key, so the test didn't know of the replacement. The test counts these two as the limits now, which they
are. And in one day the test created an update after its end and didn't wait for it.

The other tests with the changed td-patch and the last storms and days are in ["Before a release"](#before-a-release) and
[the whole server](#the-whole-server-as-in-production). The seeds 1-8 of the day run pass in one process, too.

**What remains.** A server, which refuses the state of a session by closing the connection without a notification,
can't be told from a bad network, so the session would have no working connection until the process restarts, as a
session of vanilla TDLib. Telegram isn't known to do so. And the replacement of a session, which Telegram really refuses
in the old instance of a handover, gets no updates.

## Answers of TDLib in the cut

**The crash of v10.3.8.** A production server aborted at `Check chat_info != nullptr` in the callback of `getChat`, 15.7
milliseconds after the start of the pause of a hot handover, one of 27. From the cut the old instance kept every update
except `updateAuthorizationState` until the commit, because the commit decides, who delivers some of them. The answers of
TDLib were handled at once. TDLib sends `updateNewChat` and `updateUser` before the answer, which mentions the chat or
the user, so an answer about a chat, which the instance didn't know, found an empty cache. New requests wait from the cut
on, but an answer, which a Session read from its socket, before its network was disabled, can reach the server later, and
an upload delayed by `Client::on_cmd` sends its first query to TDLib whenever its delay ends. The defect is as old as the
hot handover (v10.3.1). Without a crash the same window gave wrong answers with the code 200: `getChatAdministrators` with
an empty name, `getChatMember` with the former name, an edited message with the former text.

**The change.** `Client::on_update` keeps only the updates, for which the commit decides something: those with QTS, which
the old instance drops after it, because the new one receives them (`is_dropped_by_retirement`). The old instance handles
all others after the commit and after a cancel, with the same deduplication, so there is nothing to wait for. No answer
needs an update with QTS: only `updateBusinessConnection` fills a cache, and `getBusinessConnection` asks TDLib for an
unknown connection.

**The tests.** `cut_answers` and `cut_answers_cancel` (`test/restart/continuation_test.py`) have the queries of 13
requests in flight at the cut: `sendChatAction` about an unknown user, basic group, supergroup, `@channel` and `@bot` and
about a supergroup with a new title, `sendMessage`, `getChat` by identifier and by username, `copyMessage`,
`getUserProfilePhotos`, `getChatAdministrators` with an unknown creator and `getChatMember` of a renamed user.
`test/restart/hold_read.cpp` holds the thread of the Sessions right after `read`, until TDLib was told to release the main
session `#0`, as if the thread was preempted there, so TDLib gives all answers between the cut and the end of the cut.
Every answer must be the one of the same request about another chat without a handover, and `getUpdates` must return each
update once, also `my_chat_member` with QTS.

| Server | Result |
|---|---|
| With the change | 90 of 90 checks |
| The condition of v10.3.8 | both scenarios: `Check chat_info != nullptr`; `handover-test` fails |
| No buffer | `cut_answers`: `my_chat_member` twice; `handover-test` fails |

## The order test

`cut_answers` gives 13 kinds of answers to the server in one step of a handover. `test/handover/order/order_test.py`
gives it every kind of answers and updates in every step, so that no CHECK and no cache of `Client.cpp` depends on their
order in a handover without a failed test.

**How it works.** The server uses only `td::ClientActor` of TDLib. The target `order-test-server` is linked from the
object files of `telegram-bot-api` and from `test/handover/order/fake_client_actor.cpp`, a `ClientActor` without TDLib,
which passes every request to the test and gets every answer and update from it. So the tested code is the one of the
server, and the orders are exact: the test puts the answer, which ends a step, and the events after it into the mailbox
of the `Client` together. Markers between the events come back with the state of the `Client`; the test fails, if it
isn't the state of the step.

| File | What it does |
|---|---|
| `fake_client_actor.cpp` | The seam; also tells the class of the handler, which waits for an answer, by its vtable |
| `generate_json.cpp` | Writes the conversion of answers and updates from JSON by the generator of TDLib |
| `tl_schema.py` | Reads `td_api.tl` and builds an object of any type with its fields |
| `fake_tdlib.py` | The objects of a case in an old and a new version, and what TDLib answers |
| `cases.py` | 241 requests for all methods and handlers, and 40 updates |
| `stand.py` | The server, its fake TDLib and the steps of a handover |
| `order_test.py` | The plan, the comparison and the completeness |

**What is tested.** What TDLib does for a request is a group: updates and the answer, or a last update, for example
`updateMessageSendSucceeded`. A run holds one group, until the handover comes to a step:

- **the steps of the old instance**: after each answer in the preparation, while the webhook is paused, in the pause,
  before the network is off, after each of the answers of the retirement, during the copy, after the commit, after the
  requests go to the next instance; an update also at the clean point of the relay and while the instance is closed;
- **the updates in one step and the answer in a later one**, for a case of every class of handlers and for every update;
- **three states**: the first updates about the objects; updates, which change every object, which the server knows; an
  error;
- **the ends**: the commit and eight cancels, seven by a request of the handover, which TDLib refuses, and one by a
  failed copy, with the group before the cancel, right after it or around it;
- **the next instance**: requests, which wait for its authorization, with and without the updates about their objects
  before it, and requests before it is connected, after it and after the old instance was closed. It gets the updates
  with QTS, which the old instance received after the cut, before its authorization or after it, and the copies of all
  others from the relay in the same way or not at all: an update from the answer to a request has no copy, and without
  session continuation there is no relay.

**What must be right.** The answer is the one of the same request without a handover; no expected answer is written by
hand. The bot gets every update once with the same content, by `getUpdates` or by the webhook. TDLib gets the same
requests. Every request is answered, the server lives and exits with 0.

**What makes it complete.** The test reads the methods, the classes of handlers, the updates of `Client::on_update` and
the types of updates of the Bot API from `Client.cpp`, the updates from `td_api.tl`, and the instantiations of the
handlers, 268 now, from the symbols of the program. One, which wasn't handled in every step of every kind of handover,
and which isn't on a list in `order_test.py` with the reason, fails the test with its name. The updates, which the
server ignores, are built from `td_api.tl` and sent too. For every update, which changes an object, some answer must be
wrong without it: otherwise the test couldn't notice that the update comes too late.

```
cmake --build <build dir> --target order-test-server
python3 test/handover/order/order_test.py <build dir>/order-test-server    # ALL ORDERS ARE RIGHT
```

| Program | Result |
|---|---|
| With the change | 133 110 runs in 164 handovers, all right, in 69 s on 4 free cores |
| The same with ASAN and UBSAN, everything except `tdcore` | all right, no report, in 177 s |
| The condition of v10.3.8 | the CHECKs of `chat_info`, `user_info`, the title and `accepted_gift_types` in lines 1657, 1702, 7389, 7436, 7437 and 7547 of `Client.cpp`; former names, the former text of an edited message, a stopped poll, which is open |
| `updatePollAnswer`, `updateBusinessConnection` or `updateChatMember` isn't dropped by the old instance | 440, 440 and 492 runs, in which the bot gets the update twice |
| Each of the 41 updates, which the old instance handles, is on the list of the dropped ones (only the runs, which begin in the step `cut`) | 39 fail; the bot can't see, that `updateConnectionState` and the clock in `updateOption` come late |
| The next instance handles the updates of before its authorization, when it is connected | the CHECK of `chat_info` in the next instance |
| No buffer in the cut; the old instance drops nothing after the commit | 2064 and 6072 runs with an update twice |
| A cancel forgets the kept updates | 1648 runs with a lost update |
| A new method, handler, update and type of updates without a case | the test fails with the name of each |

The build with the sanitizers is a separate one: `cmake -DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF
"-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=undefined"`, because the accounting of memory
replaces the allocator, and `ASAN_OPTIONS=detect_leaks=0` for `cmake --build`, because the generators of TDLib don't free
their memory. CMake builds `tdcore` for the target too, although the program doesn't use it, and GCC 13 needs more than
40 minutes for each of `FileManager.cpp` and `MessagesManager.cpp` with these flags. So the build above has only the
other libraries and the object files of the target, linked with the same flags by hand.

**What it doesn't test.** That TDLib sends the updates about an object before the answer, which mentions it, is an
assumption of the fake TDLib. A second copy of the database, a next instance, which fails to start, and a handover
without session continuation are tested by `hot_handover_test.py` and `continuation_test.py`.

## The answers to repeated sends

**The hanging requests** (production logs of v10.3.5 to v10.3.8). Requests `sendVideo` weren't answered for minutes, three
of v10.3.8 for 882, 4210 and 4216 seconds, although the messages were in the chats. Telegram had answered the first query
with 500 `POSTPONED_TIMEOUT`, and TDLib repeats such a query with the same `random_id`. The answer to the repeated query
has the message, which Telegram has created already, with `pts_count` 0 (a conclusion by elimination: no log shows the
number; now `Confirm the send of ...` does). Vanilla TDLib drops an update with `pts_count` 0, whose PTS it reaches, while
a later gap is open. Then only a full `getDifference` helps, after which TDLib asks for the message by its number. The
places and the rules now are in [td-patches/README.md](td-patches/README.md).

**The matrix.** In S19 of the wire test the bot sends a video or a text, the fake DC creates the message X, answers
`POSTPONED_TIMEOUT` and gives the answer to the repeated query, pushes and differences in every order; then another push
proves, that TDLib handled everything, and only then a send, which hasn't ended, gets one more `getDifference`. The send
must end before it, exactly once, X must not be a new message, if it was sent as one before the answer, every message of
the user must come once, TDLib must log no error, and every answer with `pts_count` 0, which ended a send, must be logged
once without the text.

| Orders | Number | Without the changes: late, never or failed | With them |
|---|---|---|---|
| Private chat: PTS of X passed before the answer, 3 or 4 later pushes | 720 | 38 | 0 |
| Private chat: the gap at X is open, or a `getDifference` runs | 1012 | 0 | 0 |
| Private chat: a deletion of 2 messages around the PTS of the answer | 288 | 9 | 0 |
| Private chat: text, answered with `updateShortSentMessage` | 330 | 4, never | 0 |
| Private chat: a cold start | 36 | 15, never (text) | 0 |
| Private chat: other errors | 9 | 0 | 0 |
| `updateMessageID` without the message in `getDifference` | 8 | 4, failed, although X exists | 0 |
| Supergroup: the first update of the supergroup | 24 | 7 | 0 |
| Supergroup: PTS of X passed before the answer, or the gap at X is open | 384 | 195, 89 of them failed | 0 |
| Supergroup: `updates.getChannelDifference` runs | 384 | 47 | 0 |
| **All** | **3195** | **319** | **0** |

In 99 orders the server also got a sent message once more as a new outgoing one, which it ignores.

**The real server.** In the scenario `sends` the bot sends messages to the user and to a supergroup, a part of them with
`POSTPONED_TIMEOUT`: while the first `getDifference` of a cold start is held, in the normal phase, with the answers in
flight at the cut, in the overlap and after the close of A. Without the changes the first request of the start and the
first one to the supergroup aren't answered, and the old instance of the next handover stays open for them.

**Mutations** (one place taken back each):

| Mutation | Killed by |
|---|---|
| `process_pending_pts_updates` drops the answer | S19: 46 orders late or never |
| `process_postponed_pts_updates` drops it | S19: 5 orders |
| `process_all_pending_pts_updates` applies it as a new update | S19: X as a new message in 99 orders |
| `postpone_pts_update` drops the answer to a text | S19: 15 orders; `sends`: the request during the first `getDifference` isn't answered |
| The first update of a channel is dropped | S19: 6 orders; `sends`: the first request to the supergroup isn't answered |
| `process_get_channel_difference_updates` drops an answer, whose message the difference doesn't contain | S19: 259 orders |
| The same, but a second held copy of the message isn't told from the first one | S19: 66 orders with the error `Lost promise` |
| A message, which the bot received as a new one, isn't replaced | S19: 4 orders: the send failed, although the message exists |
| The line of the log is missing | S19: 1595 orders |

**What can still leave a send waiting**, as in vanilla TDLib: an answer with `updateMessageID`, but without the message, or
about an unknown user or chat, and `updateShortSentMessage` with `pts_count` 0 in a supergroup (no such answer is known
from Telegram); a bot, which loses the access to a supergroup or channel, before the held answer is handled (TDLib drops
the held updates of the chat then, and the send never ends). A send, whose query got four errors, ends with an error,
although Telegram can have created the message.

**The fake servers** were too kind or wrong until this change, so that no test could show these defects:

- `msgs_state_info` of `handover/fake_dc.h` said "received" about a query, which was lost with its connection, if a later
  one had come first on the next connection, so TDLib waited forever. It knows the `msg_id` of every received query now;
  the scenario C0 of the continuation test checks it with a raw client, and fails with the former rule.
- `test/restart/fake_dc.cpp` failed every `messages.sendMessage`. With the command `send` it creates the message now, and
  every difference returns it together with `updateMessageID`, as Telegram does: 17415 of 18836 answers to repairs in a
  log of v10.3.6 have a message and one other update. `message-ids off` switches it off for a test.

## The orders of albums, forwards, channels, edits and handovers

(2026-12-28) S19 of the wire test had only videos and texts in private chats and supergroups. It has 8408 orders now,
5213 of them new, on the real TDLib against the fake DC:

- two messages with one query, X and Y: an album (`messages.sendMultiMedia`) and a forward (`messages.forwardMessages`),
  whose first answer is an error, although the server created both, only X and Y with the repeat, or only X. The repeat
  returns both with `pts_count` 0 and the PTS of the server or each with its own PTS; before it the bot got both, one of
  them or none by a push, by a `getDifference` with them or by one, which passed them;
- supergroups and broadcast channels: the first update of the chat, X or Y outside of the channel difference, a running
  `updates.getChannelDifference`, also one, which ends below the PTS of the held answer, and `updateMessageID` alone;
- the first `getDifference` of a cold start and of the next instance of a hot handover, which keeps the updates;
- the old instance of a hot handover: it is retired before the repeat (then the repeat is sent in
  `invokeWithoutUpdates`, which is checked) or after it, gets no push anymore, and only the answer and its own requests
  can end the send; also with a next instance, which starts from a copy of its database and gets the message, before the
  old one gets the answer;
- edits, whose first answer is an error, although the server made them.

For every message the test tells apart: the send ends at once by the answer, after a request, which TDLib makes itself,
one second after a `getDifference` by `messages.getMessages`, only after the next `getDifference`, never, or with a
wrong error; a second copy of a sent message, a repeated or lost message of the user, an error in the log and a missing
line `Confirm the send of ...` are failures too. Y, which the server didn't create, must fail with 400 `Message was not
sent`.

| New orders | Number | Without the changes (257ea11): late, never or failed + wrong copies or errors | With them |
|---|---|---|---|
| Album in a private chat | 1641 | 31 + 183 | 0 |
| Forward of two messages in a private chat | 469 | 2 + 87 | 0 |
| Supergroup: album or forward | 732 | 258 + 0 | 0 |
| Supergroup: a message or an album, the running `getChannelDifference` ends below the PTS of the answer | 264 | 181 + 0 | 0 |
| Supergroup: `updateMessageID` alone | 27 | 4 + 0 | 0 |
| Broadcast channel: a text or an album | 156 | 68 + 0 | 0 |
| Cold start: album, or a text in a supergroup | 72 | 12 + 0 | 0 |
| Next instance at its start: video, text, album, supergroup | 540 | 12 + 36 | 0 |
| Old instance, private chat: video, text, album | 812 | 0 + 78 | 0 |
| Old instance, supergroup | 116 | 46 + 0 | 0 |
| Old instance, the next one gets the message first | 288 | 0 + 70 | 0 |
| Edit, whose repeat returns the edit | 72 | 0 + 0 | 0 |
| **All** | **5189** | **614 + 454** | **0** |

In a private chat the old instance ends every send without the changes too, because its own timer requests the missing
updates; it only got superfluous copies of the message. In a supergroup 46 of 116 orders ended only with the next full
`getDifference` or failed. Clean TDLib knows no hot handover; in 3169 of the other new orders (all except those, in which
the difference ends below the PTS) 371 ended late or failed there, and 320 had a wrong copy or lost a message of the user.

**The difference, which ends below the PTS of the answer.** These orders found one more place: with the first version of the
changes 49 to 62 of the 264 orders, in which a running `getChannelDifference` ends below the PTS of the answer, ended only
after the next full `getDifference`. `MessagesManager::after_get_channel_difference` requests the next difference then and
dropped all held updates, unless the first of them had `pts_count` 1; now it keeps them also for `pts_count` 0. If the
channel PTS never reached the PTS of the answer, the requests would repeat, as they do for `pts_count` 1 in vanilla TDLib.
The line `Failed to apply postponed updates of type ...`, which TDLib logs, when it drops them, isn't in the complete logs of
v10.3.4 to v10.3.7.

**One defect is left.** It is in vanilla TDLib, its orders are in the matrix, are reported as `known defect` and don't fail
the test, as long as the edit gets no other error. An edit, whose first answer is an error, although the server made it,
fails with 400 `message is not modified`, because the server answers the repeat with `MESSAGE_NOT_MODIFIED`, which
`EditMessageQuery::on_error` takes for a success only for users: 24 of 24 orders. In the metrics and the complete logs of
v10.3.5 to v10.3.7 with 259367 successful `editMessageReplyMarkup` one edit got a 500 error, and no edit ended with
`MESSAGE_NOT_MODIFIED`.

**Mutations** (one place of the changes taken back; the new orders without the 264, in which the difference ends below the PTS
of the answer, and without the repeated edits):

| Mutation | New orders, which fail | Former orders |
|---|---|---|
| `process_pending_pts_updates` drops the answer | 20 | 46 |
| `process_postponed_pts_updates` drops it | 5 | 5 |
| `process_all_pending_pts_updates` applies it as a new update | 454 | 99 |
| `postpone_pts_update` drops the answer to a text | 0 | 15 |
| The first update of a channel is dropped | 44 | 6 |
| The channel difference drops an answer, whose message it doesn't contain | 364 | 240 |
| The same, but a second held copy of the message isn't told from the first one | 72 | 66 |
| A channel difference, which ends below the PTS of the answer, drops it | 49 to 62 of the 264 | 0 |
| A message, which the bot received as a new one, isn't replaced | 8 | 4 |
| The line of the log is missing | 1211 | 1595 |

Not covered: basic groups (the same PTS as private chats), topics, `updateShortSentMessage` as the answer to a text in a
channel or a supergroup, which isn't known from Telegram (in an experiment 97 of 168 orders hung), and a bot, which
loses the access to the channel, before the held answer is handled (vanilla TDLib drops the answer, and the send never
ends).

## A day of a bot

The release tests missed the defect of v10.3.6, because no test lived as long as a temporary key. The day run
(`handover/day_run.h`, `continuation-test ... --day-seeds=<seed>`) runs a bot with three main sessions for 26 hours of
the clock of TDLib in about 80 seconds with the real TDLib against the fake DC. Every main session renews its key; the
updates, their delays, the messages of the bot, the lost connections, the forgotten sessions and six hot handovers, of
them one cancelled and one or two with a failed next instance, are chosen by the seed. The comment at the top of the
file has the rules of the server and the oracle; no check depends on elapsed time (`test_docs.py`). A repair
(`getDifference` with `pts_limit`) returns there the first update after the requested PTS with its own PTS, also one,
which the server assigned to the session of a former key, as in the production log of v10.3.6: in the 13 windows after a
renewal the bot got 929 such updates by a repair of the missing PTS. About 3 of 100 messages are never pushed, and
`getDifference` passes them, so that only the answer to a repair has them; the next update after a half of these gaps is
a message with a lesser identifier, after a part of the others a deletion with pts_count 2.

**The known loss is found.** Seeds 1-6 (2026-12-23), the numbers of the violations:

| Seed | v10.3.6 (a7af5ed): updates with PTS lost | callback queries lost | requests, which keep a replaced key | replaced keys kept after a request | The branch |
|---|---|---|---|---|---|
| 1 | 51 | 5 | 4 | 8 | no violation |
| 2 | 55 | 3 | 3 | 5 | no violation |
| 3 | 44 | 4 | 3 | 5 | no violation |
| 4 | 36 | 2 | 3 | 6 | no violation |
| 5 | 29 | 6 | 3 | 5 | no violation |
| 6 | 53 | 7 | 3 | 5 | no violation |

The updates are lost in the ways of production: a `getDifference` passes them, while the former key lives, or the answer
to a repair has the message, and v10.3.6 throws it away. So the run finds both defects of v10.3.6 without a scenario for
them.

**The branch** passes the seeds 1-40: 1 040 hours of the clock, 130 renewals (22 during a handover), 240 handovers (40
cancelled, 61 with a failed next instance), 70 810 incoming updates, 7 117 repairs, 4 852 `getDifference`s, 819 closed
connections and 159 sessions created anew by the server. Not delivered, all in the documented limits of vanilla TDLib
and counted apart (`RESIDUE` in the trace): 14 updates assigned to a former key before the first request after its
replacement (the delays of the pushes in the test are longer than in production, so the window is hit more often), 32
callback queries in a container with a seq, which a `getDifference` passed in normal work, and 523 of the messages,
which only a repair has, because TDLib repairs a gap of one PTS only, while no `getDifference` runs. In 2 handovers a
renewal at the cut made the session `#0` impossible to hand over (its new key wasn't bound yet), so the next instance
opened a new one, without another loss. Every check of the sizes (896) found no handed over session, three live
sessions, an empty journal, no marker, no running repair and no held update, and at most 16 passed ranges of seqs and
records of statistics of sessions (the limit of the check; at most 2 and 4 in the 88 checks of the seeds 1-4).

**Old updates** (2026-12-27). Since the release after v10.3.8 the day run has the measured rule, which session gets the updates of a key, and
the bot sends queries all the time. In three quarters of the seeds the server sends old updates again before a part of
the lost connections and in the handovers, at the cut or in another phase ([above](#old-updates-which-telegram-sends-again)).
A failed session is a violation. The seeds 1-40 passed: 1 617 old updates skipped, 297 of them during a handover, none
delivered again, and no session failed. They pass with the changed rule for the closed connections of a continued
session, too (2026-12-28): 1 588 skipped, 290 of them during a handover. Before that the seed 33 failed in 9 of 24 runs,
and in 3 of 16 with the former rule, by a mistake of the test: an old update, which the server never sent before, comes
by a `getDifference`, and in a handover both instances can get it so and deliver it, as every other update of the
overlap; the server skips one copy. The test allows it now, except twice by one instance; the seed 33 passes 16 of 16.

**Deviations, which the run found, and their causes.**

| Deviation | Cause |
|---|---|
| A session gets a new key again and again, without an end (2 of the first 24 seeds, in a handover during the renewal of `#0`) | Not of the branch: v10.3.6 does it too, and by the code (not by a run) vanilla TDLib. `TempAuthKeyWatchdog` makes one `auth.dropTempAuthKeys` at a time. If a session replaces its key, while the request waits for this session or is sent again in it, the request goes out with the new key, but its list doesn't have the key. If the server drops the key, with which the request came, the session gets the error -404, creates another key and sends the same request again. Whether the Telegram server does this, isn't known: `Invalidate tmp_key` isn't in the 12 hours of log of v10.3.6, and [the method](https://core.telegram.org/method/auth.dropTempAuthKeys) is described only as "Delete all temporary authorization keys except for the ones specified". So by default the fake DC never drops the key, with which the request came; `--day-drop-own-key` makes it do so and shows the loop (in 4 of 63 runs of the branch and in 1 of 51 of v10.3.6). Not changed: the request must meet a renewal within its own delay (est. 1 of 100 000 handovers and renewals; about 1 of 1000 cold starts, whose first request comes 0.1 s after the start, while a key with less than 2 minutes left is being renewed). A possible fix of 8 lines cancels the request in flight, when a key is registered (tried: no loop in 36 runs) |
| A request drops the new key of another session, once | The same race without the loop: the session gets one more key. Vanilla TDLib |
| The list of the first request after a renewal has the former key too (seen once), the next request, 1 to 5 seconds later, doesn't | Vanilla TDLib registers the new key and unregisters the former one by two messages, and the timeout of the watchdog came between them |
| A renewal of `#0` between the pause and the cut: `The session isn't handed over: the session has no bound temporary key`, and the next instance opens a new `#0` | A documented limit of the continuation; the key of the former session is dropped by the first request after the growth of the next instance |
| The first post of a channel is lost, if the second one comes first | Vanilla TDLib takes the PTS of a channel, which it doesn't know, from its first update; the run starts posts after the first one was delivered |

**Mutations.** The day run has no scenario, so it was tried on mutations of the mechanisms, on which it relies, with the
seeds 1-4 (the number of the seeds, which fail). TM89 is new: `on_get_pts_update` drops the answer to a repair, while
the gap is open, if the first held update has another pts_count than 1, as vanilla TDLib, v10.3.5 and v10.3.6 do. TM18
and TM70-TM77 were run, before the messages, which only a repair has, were added to the day run.

| Mutation | Killed | Mutation | Killed |
|---|---|---|---|
| TM70 the code of v10.3.6 for the keys | 4 | TM71 a renewal isn't noticed | 4 |
| TM18 the keys of the live Sessions aren't kept | 4 | TM74 the records, which the next instance is going to continue, aren't kept | 3 |
| TM77 the keys of the other instance aren't kept in a handover | 4 | TM80 the former guard of the identifiers | 4 |
| TM81 a late answer to a repair is dropped | 4 | TM89 an answer in an open gap is dropped | 4 |
| TM72 records, which nobody needs, are kept | 0 | TM75 a grown instance keeps no record | 0 |
| TM76 no request during a handover | 0 |  |  |

The last three survive: every next instance of the run has as many main sessions as the old one (TM72, killed by W37);
the request would have to come between the growth and the creation of the last session (TM75, killed by W23b); and with
TM76 the first request after a renewal in a handover comes late, but drops the key, so the losses before it are in the
window of vanilla TDLib (killed by W36 and W36c).

With the rule of the session, which gets the updates, and old updates (2026-12-27) the same mutations are killed by the
seeds 1-4: TM70, TM71, TM77, TM81 and TM89 by all four, TM18 and TM80 by three, TM74 by two; TM72, TM75 and TM76 survive as
before. TM93, the failure of a session by an old update as in v10.3.8, fails with all 31 of the 40 seeds, which have old
updates.

**ThreadSanitizer.** The seeds 1-7 pass (1 and 2 twice). The 3 reports are one data race of vanilla TDLib:
`Session::connection_send_query` reads the `msg_id` of the previous request of a chain (`NetQuery::invoke_after`, the
messages of the bot to one chat) on its thread, while `Td::on_result` clears this finished request on the main thread.
The lines are the same without the td-patches; the scenarios of all orders don't send such chains.

### What lives longer than a handover, and what ends it

Every state of the td-patches and of the server, which v10.3.6 and this branch added or changed since v10.3.5, that
replaced a time limit by a fact or can outlive a handover (`git diff v10.3.5..HEAD -- td-patches telegram-bot-api`).
"Day run" is the check of the sizes above.

| State | In v10.3.5 | The fact, which ends it | Safety net | Test |
|---|---|---|---|---|
| The record of a handed over session, whose key stays in the list of `auth.dropTempAuthKeys` | 10 seconds (v10.3.6: the close of the Session, which continued it: the defect) | A Session continues it, or refuses it at its creation, or no main session of the bot is going to continue it anymore | The expiration of the key | `key_model.py`, W23, W35-W37, TM15, TM70-TM75; day run: 0 |
| The table of the live Sessions | not there | The Session closes or replaces the key, in the same step | none | W35-W37, TM18, TM71; day run: 3 |
| The replaced keys, which the watchdog has to drop | not there | The server answered a request made after the replacement | none | W36d, TM79, TM78 in the model |
| The journal of the relay, its producers and its consumer | not there | A cancel; the authorization of the next instance; `xrelay_updates` is reset after the old instance closed; the old instance took the copies over; the failure of the last attempt | 100000 copies or 64 MiB, a logged failure, which keeps the old instance | R3, R9-R9d, W14, W29, W30, `relay-test`; day run: 0 copies, 0 producers |
| The relay markers and the requests of the clean point | 0.1 s without updates (`RESTART_HOT_QUIET_DELAY`), at most 3 rounds without network | Every marker reached `UpdatesManager`, nothing is held, no `getDifference` and no repair runs, or the relay was stopped | The drain timeout before the commit and the lifetime of the old instance after it, both logged | W1, W1c, W10, W13, R10, TM21, TM22, TM47; day run: 0 |
| The number of the running repairs | not there | The answer or the error of each request | none | W38, W39, TM82, TM34; day run: 0 |
| The seqs, which a `getDifference` passed | not there | The container with the seq comes | 1000 ranges, then the two oldest are joined, so that nothing is dropped wrongly | W33, `relay-test` (TM64, TM65); day run: at most 16 |
| The scope, in which containers with an old seq are processed | not there | The end of a `getDifference`, which started after the last session was continued and the relay was stopped; without one no seq is passed either | none | W6, W28, W32-W34, R11-R12c, TM56-TM60 |
| PTS of channels, QTS and the date of the next instance, kept at the cut state | not there | `xsuccessor_authorized` | none | W26b, W30, TM54, TM54b, TM67, TM68 |
| `#0` without new queries, and its release | not there | A cancel, or the close of the instance | none | W8, W11, W22, R8, R13, TM17, TM46 |
| The mark of a message, that the bot got it as an update (td-patch 0005) | the age of the message | TDLib unloads or deletes the message; the age is still limited by a half of `message_unload_delay`, because an unloaded message can't be told from an unknown one | none | S11-S18 of the wire test, W27, TM53 |
| The received `msg_id`s, which a continued session takes over | 10 seconds with the record | The end of the Session; 1000 identifiers, as in vanilla TDLib | none | C1, W2, TM1 |
| The remembered queries, polls and versions of the server (`HandoverDedup`) | 120 seconds | Nothing is forgotten during a handover; afterwards 120 seconds after its end | 65536 entries of a kind, a logged failure | `handover-test` |
| The old instance after the commit | the rounds without network above | The clean point, with no request sent since it was asked for, and the next instance is connected | 3600 seconds (`RETIRED_INSTANCE_MAX_LIFETIME`), a logged failure | `hot_handover_test.py`, `continuation_test.py lifetime` |
| The relay object of a bot (`UpdateRelays`) | not there | Never: one empty object for every bot, which had a handover, because a Session of a closed instance can publish late | none | `relay-test` |

Everything else, what the diff adds to an instance, are flags, counters and identifiers of fixed size. The end of the
first row was the only one, which no test checked over a renewal of the keys.

The first row has a remainder in a process, whose bot is closed and doesn't come back (`close`): the last instance hands
its sessions over as always, because TDLib can't know that no next one comes, and nothing ends the records before the
expiration of their keys, at most 24 hours. A record has about 34 KB, nearly all of them the 2100 last `msg_id`s in 33624
bytes, so a bot with 19 main sessions leaves about 0.65 MB for at most a day, far less than its instance had. `logOut`
leaves nothing. That is why `continuation-test --day-seeds=1,2,3,4` in one process reported "something is kept: the
instance keeps 3 handed over sessions" from the second seed on: they were the sessions of the bot of the previous seed.
Now the test allows the records of the former bots, until TDLib logs their expiration, and none after it: in the second
day all 3 expired.

## The whole server as in production

The defects, which the released versions of the hot handover had since v10.3.1, were found in production, not by their
tests. The tests above play orders of events, which somebody thought of, against fake servers, which failed every
request of the bot or answered it at once, and none of them asked, whether each request of a bot gets its right answer.
`test/restart/world.py` has no scenario. It runs the unchanged binary of a release as in production: two bots with 20
main sessions each, hot handovers one after another by request and by the memory limit, random clients of the Bot API
with 18 kinds of requests, updates by `getUpdates` and by a webhook, and a fake Telegram server, which misbehaves as the
real one does in the production logs. The fake server decides everything itself, so it knows, what really happened, and
the test compares every answer and every update with it.

| Part | What it is |
|---|---|
| `test/restart/world.py` | The clients, the restarts, the oracle and the report; the comment at its top has the whole oracle |
| `test/restart/world_telegram.py` | The fake Telegram server: chats, messages, PTS, QTS, seq, keys, what a query is answered and when; the comment at its top has the rules |
| `test/restart/tl_scheme.py` | A codec made from `telegram_api.tl`, so that no answer is written in bytes by hand |
| `test/restart/world_dc.cpp`, target `restart-test-world-dc` | The MTProto part on `handover/fake_dc.h`: connections, the key exchange, sessions, acknowledgements, salts |
| `test/restart/world_preload.cpp`, target `restart-test-world-preload` | Preloaded with `LD_PRELOAD`: TDLib trusts the key of the fake server, so the binary needs no test-only patch; a slow disk and busy threads; the fast clock |

**The rules of the fake server** are measured in production logs, or marked as unknown in the comment:

| Rule | Source |
|---|---|
| An update belongs to one living key, chosen at random, also to a replaced one, until `auth.dropTempAuthKeys` without it comes, and goes to one session of the key | [The renewal of the temporary keys](#the-renewal-of-the-temporary-keys), [Old updates](#old-updates-which-telegram-sends-again) |
| `getDifference` leaves out what is assigned to a session or to a request of the bot, whose query isn't answered; a repair returns it with its own PTS | [The answers to repairs](#the-answers-to-repairs) |
| 500 `POSTPONED_TIMEOUT`, while the work goes on, was lost or is done; 500 `RANDOM_ID_DUPLICATE`; a repeated query gets the existing message with `pts_count` 0 and the current PTS | [The answers to repeated sends](#the-answers-to-repeated-sends) |
| Updates without an acknowledgement come again on every new connection, also when they are older than all, which the session remembers | [Old updates](#old-updates-which-telegram-sends-again) |
| `FLOOD_WAIT`, refused and slow requests, lost queries and answers, closed connections, forgotten sessions, jumps of the seq by 101 | Production logs; the rates are higher than there |

**The oracle** decides by facts of the fake server: the process never dies and exits with the code 0; each request gets
one answer, and it has the message, the text, the file, the title or the name, which Telegram has; no message is sent
twice, and none without an answer to its request; TDLib never restores a send by the number of its message; every update
comes once with its text and names, in the order of its chat; no line of the level ERROR. Two bounds are times, as
safety nets, and the longest time of a run is printed: 10 seconds from the answer of Telegram to the answer of the
server, and 2 seconds of `getUpdates` after its timeout (300 and 30 seconds of the fast clock in the mode `day`). The
documented limits are counted apart (`documented limits` in the report): a send, which fails with 429 after pauses of
more than 8 seconds, although the message can exist, also if a part of them are pauses of the earlier sends to the chat;
updates in the window at the replacement of a key; callback queries behind a jump of the seq in normal work; old
updates, which Telegram never sent before; messages out of their order after a difference left them out, in a handover,
or at the start of a chat, whose PTS the next instance doesn't know; a message of a supergroup or channel, which the
user edited, before the second instance of a handover received it, and which comes again instead of its
`edited_message`; an edit, whose first answer was lost with its session, so that its repeated query is answered with
`MESSAGE_NOT_MODIFIED`; the second of two edits of a message in one second, and an album in another order (both below).
A run, in which one of its 22 faults never happened, fails.

**It finds the known defects** without a scenario for them. The same 4 seeds of 60 seconds of the mode `storm`, which
closes 3 connections a second (2026-12-28; production builds, v10.3.8 is a harness build). All four former versions give
continued sessions up after 3 closed connections ([above](#closed-connections-of-a-continued-session)), so they also
lose updates, which they wouldn't lose in a better network:

| Server | Seeds, which pass | What they found |
|---|---|---|
| v10.3.6 (a7af5ed) | 0 of 4 | A crash at `Check user_info->accepted_gift_types != nullptr`, 64 updates lost, 5 replaced keys kept by TDLib, 63 continued sessions given up, 18 sessions failed by an old update, `getUpdates` 16.2 seconds late, 32 dropped answers to repeated sends, 4 requests without an answer |
| v10.3.7 (918f910) | 0 of 4 | A crash at `Check chat_info != nullptr`, 65 updates lost, 97 sessions given up, 23 failed, `getUpdates` 10.1 seconds late, 37 dropped answers, 3 requests without an answer |
| v10.3.8 (25ad0c2) | 0 of 4 | A crash at the same place, 31 updates lost, 74 sessions given up, 17 failed, 27 dropped answers, 5 requests without an answer |
| The draft of the next release without the changes for the cut, the repeated sends and the closed connections (257ea11) | 0 of 4 | A crash at `Check chat_info != nullptr`, 31 updates lost, 67 sessions given up, 37 dropped answers, 5 requests without an answer |
| This version | 4 of 4 | |

Three seeds of 2 hours of the mode `day` fail with v10.3.6 as well: 85 replaced keys kept, updates lost up to 46 seconds
after the replacement of their key.

**The runs of this version** (2026-12-28, 4 cores):

| Mode | Handovers | Requests | What happened at Telegram | Result |
|---|---|---|---|---|
| `storm`, 28 seeds of 300 seconds with the final test | 1 317 | 284 228 | 225 823 pushed updates, 9 447 `POSTPONED_TIMEOUT`, 4 780 answers with `pts_count` 0, 14 181 queries of albums, 27 038 repairs, 131 074 updates left out of a `getDifference`, 53 134 lost connections, 1 629 old updates, 320 renewals of a key, 239 of them in a handover | No violation |
| `storm`, 28 other seeds of 300 seconds before the last two corrections of the test | 1 263 | 276 595 | 231 858 pushed updates, 9 187 `POSTPONED_TIMEOUT`, 4 670 answers with `pts_count` 0, 13 815 queries of albums, 26 595 repairs, 133 242 updates left out of a `getDifference`, 52 993 lost connections, 1 666 old updates, 326 renewals of a key, 227 of them in a handover | 26 seeds without a violation; the other 2 show two limits of TDLib, which the test didn't know (below) |
| `day`, 4 seeds of 24 hours | 107 | 81 815 | 177 499 pushed updates, 3 029 `POSTPONED_TIMEOUT`, 1 387 answers with `pts_count` 0, 5 240 queries of albums, 4 039 repairs, 4 081 lost connections, 686 old updates, 156 renewals of a key | No violation |

No continued session was given up in them. The runs before the rule for the closed connections of a continued session was
changed, with at most 2 closed connections of a session in a minute and about an eighth of the lost connections: 64
storms with 2 774 handovers and 669 949 requests, 4 days and 4 times 6 hours; only 3 of the storms had violations, which
were mistakes of the test (below).

A storm of 28 seeds takes 40 to 46 minutes on 4 cores, and 4 days take 43 minutes. `test/run_all.sh` runs 4 storms of 30
seconds and 2 seeds of 1 hour in 5 minutes.

**The violations, which were mistakes of the test.** Of the last storms: `sendPhoto` failed with 429 after 7 seconds of
pauses of its own (the limit of vanilla TDLib is 8), because the message before it in the chat had paused, too, and
TDLib adds the last pause of a query to every query of the same method, which waits behind it
(`SequenceDispatcher.cpp`); and the first two messages of a supergroup came in the wrong order, in which Telegram had
pushed them, because only the old instance of a handover knew the PTS of the chat, from the answer to a send
(RESTARTS.md, "Limits"). The test counts both as limits now, if the facts of the fake server show the cause; the
recorded situations and 18 variants of them were checked one by one, because neither came again in the last 28 storms.
Of the former runs: in 2 seeds an edited message of a supergroup came again instead of its `edited_message`, the
documented limit above, which the oracle didn't know; in one seed the webhook of the test refused every new connection
for 220 seconds, and the server dropped 89 callback queries, which it keeps for 150 seconds as the original server.
Before them, with f0e47da: an update pushed before TDLib had its first state (vanilla TDLib drops it), a copy of a
message, which the user edited between the request and the query, two sorts of lines and delays of a machine without
free time, and a connection of a client, which the server closed, because it was idle for 500 seconds.

**What the run found and what isn't corrected:**

- **The second of two edits in one second is answered with the former text.** Both edits of the message have the same
  `edit_date`. If the answer to the second one waits behind a gap in the PTS, and a `getDifference` goes over it without
  returning it, TDLib drops the update of the answer: vanilla TDLib drops every edit, whose PTS was passed, td-patch
  0005 only one, which isn't newer than the known one by its `edit_date`. The request gets the code 200 with the former
  text, while Telegram has the new one (once in a storm of 30 seconds; the test counts it apart).
- The next instance sometimes asks for a `getChannelDifference` from the PTS 1 with the limit 1, because the copied
  database has the running request of the old one (13 times in 1 589 handovers; Telegram documents
  `updates.channelDifferenceTooLong` for it). No update was lost by it here, because the old instance still delivers.
- `sendMediaGroup` returns the messages in the order, in which TDLib confirms them, not in the order of the album. It
  was seen after a dropped answer (v10.3.6 to 257ea11), and once in 28 storms with 3 closed connections a second: the
  answer to the query was lost with its connection, and a repair returned the second message of the album, before the
  repeated query was answered. The test counts it apart, if a difference or a repair returned a part of the album first.
- `Result from sendMessage ... was not discarded by PTS` of the level ERROR, if a repair returns the message, whose
  answer TDLib holds with the same PTS; the request is answered once.

**What it can't show.** The real Telegram server is closed, so a rule, which nobody measured, isn't tested; the comments
name the unknown ones. The run has no stop or crash of the server process, no log out, no lost network, no failed key
exchange, no business, payment and inline updates, and no files, which the bot downloads. A seed repeats the load, not
the order of the threads: a failure is explained with its logs (`log.txt` has the lines of the server and of both TDLib
instances, `trace-<bot>.txt` every query, answer and update of the fake server) and then written as a case of a test,
which plays exact orders.

## Before a release

The rules come from the incidents, which the tests of the releases didn't show. A release of a change of the hot
handover or of a td-patch needs all of them:

1. `test/run_all.sh <build dir> <harness build dir>` and `test/handover/guard_check.sh` pass, and the server is built
   without a warning.
2. [The order test](#the-order-test) is complete: a new method, handler, update or type of updates has a case or a
   stated reason. `run_all.sh` fails otherwise.
3. [The whole server as in production](#the-whole-server-as-in-production) passes 1000 handovers of the mode `storm` and
   4 days of the mode `day` without a violation, and [the day of a bot](#a-day-of-a-bot) the seeds 1-40:

   ```
   cmake --build <build dir> --target telegram-bot-api restart-test-world-dc restart-test-world-preload
   python3 test/restart/world.py <build dir> --seconds 300 --seeds 1-28 --parallel 4          # more than 1000 handovers
   python3 test/restart/world.py <build dir> --mode day --hours 24 --seeds 1-4 --parallel 4   # 4 days, every key is renewed
   ```

   Every violation is investigated to its cause. A violation, which is a mistake of the test, is corrected there, and
   the seeds, which had it, run again.
4. Every mutation of [test/mutations](#mutations) is found. A new fix adds its mutation there.
5. ThreadSanitizer reports only the data races of vanilla TDLib, which are named in this document.
6. After an incident in production first the rule of the Telegram server or the condition, which its logs show, gets
   into the run of the whole server, and the run of the released version must fail with the violation of the incident;
   only then the defect is corrected, and the same seeds must pass. A rule, which the logs don't prove, is marked as
   such.

What passes all this, can still fail in production for a reason, which no part of it has: a rule of the Telegram server,
which nobody measured, a load, which the clients of the run don't make, or a method, whose answer the run doesn't check
(["What it can't show"](#the-whole-server-as-in-production)).

The results of this version (2026-12-28). Only the last correction of the oracle of the day run
([A day of a bot](#a-day-of-a-bot)) came after `run_all.sh`; the seeds 1-40 have it:

| Check | Result |
|---|---|
| Release build | No warning in the server and in TDLib; 9 in `test/heap/heap_sampler_test.cpp`; none in the harness build |
| `test/run_all.sh` with the harness build | ALL TESTS PASSED in 73 minutes: the wire test 73 and 86 checks, `continuation-test` 122, 14 and 193, `continuation_test.py` 610 and 25, 4 seeds of the day run, the order test 133 110 runs in 164 handovers |
| `guard_check.sh` | 33 cases pass |
| The whole server | 28 storms with 1 317 handovers and 4 days, no violation; 28 storms with 1 263 handovers before the last two corrections of the test |
| The day of a bot | The seeds 1-40 pass |
| `mutations.py` | 31 of 31 are found |
| ThreadSanitizer: R14, W23b, W35, W40, W40b, C9, C14, C15 and C16, 7 scenarios of `continuation_test.py`, the 2003 orders of S19 in supergroups, 2 seeds of the day run | Pass; 6 reports, all of one known race of vanilla TDLib at the close of an instance ([A day of a bot](#a-day-of-a-bot)) |

## Mutations

`test/mutations/mutations.py` takes the fixes back one by one, as far as one place of one file does it, and shows, that
the tests notice it: it compiles only the changed file, links the program of the test with it and runs the test, which
must fail, while the same test passes without the change. The sources and the build directories aren't changed. The
mutations, which need more, are in the sections above.

```
python3 test/mutations/mutations.py <build dir> <harness build dir> --parallel 4   # prints ALL OK
```

All 31 ran together on the final sources in 61 minutes. The table has 24 of them, the 7 of the rule, by which a session
is given up, are in [their section](#closed-connections-of-a-continued-session).

The machine must have nothing else to do: a step of an instance, which a test holds, can be missed on a busy one.
Results of 2026-12-28; the numbers of S19 are the orders of 8384, which end late, never or with an error, or have a
wrong copy:

| Fixed in | What is taken back | Found by |
|---|---|---|
| after v10.3.8 | In the cut the old instance keeps every update, also those, which an answer needs (v10.3.1 to v10.3.8) | `order_test.py`: 428 failures, 125 of them crashes, 71 as in production at `Check chat_info != nullptr` |
| after v10.3.8 | It keeps no update, also none with QTS | `order_test.py`: 2064 runs with an update twice |
| after v10.3.8 | `process_pending_pts_updates` drops the answer to a repeated send | S19: 66 orders late |
| after v10.3.8 | `process_postponed_pts_updates` drops it | S19: 10 late |
| after v10.3.8 | `process_all_pending_pts_updates` applies it as a new update | S19: 1490 with a wrong copy |
| after v10.3.8 | The answer to a text is dropped during the first `getDifference` | S19: 15 never |
| after v10.3.8 | The answer is dropped, if it is the first update of a channel | S19: 50 late |
| after v10.3.8 | The channel difference drops a held answer, whose message it doesn't contain | S19: 769 late or failed |
| after v10.3.8 | A channel difference, which ends below the PTS of the held answer, drops it | S19: 56 late |
| after v10.3.8 | A second held copy of the message isn't told from the first one | S19: 138 with an error |
| after v10.3.8 | A message, which the bot received as a new one, doesn't end its send | S19: 12 failed |
| after v10.3.8 | The line `Confirm the send of` is missing | S19: 2845 |
| after v10.3.8 | An update older than all remembered ones fails the session (v10.3.8) | `continuation_test.py old_updates` |
| v10.3.8 | `getUpdates` is delayed, while the main session `#0` has queries (v10.3.6, v10.3.7) | `continuation_test.py slow_query` |
| v10.3.8 | The cut doesn't wait for the queries of the main session `#0` | `continuation_test.py slow_query cancel_wait` |
| v10.3.8 | The cut doesn't wait, until the relay of updates is clean | `continuation_test.py slow_query_gap` |
| v10.3.7 | The key of a continued session is kept after its renewal | `continuation-test` W35 |
| v10.3.7 | The answer to a repair, which comes after the gap was closed, is dropped (vanilla TDLib) | S18: 54 of 301 orders |
| v10.3.7 | The answer to a repair is applied under the requested PTS (vanilla TDLib) | S18: 81 of 301 orders |
| v10.3.7 | A bot with 2 main sessions leaves one to the next instance (v10.3.6) | `continuation_test.py two_sessions` |
| v10.3.7 | Every old update of a channel is dropped at a cold start (v10.3.6) | S17 |
| v10.3.5 | The next instance doesn't continue the main sessions (v10.3.4) | `continuation_test.py kinds` |
| v10.3.5 | A chain of updates, which repeats a PTS and misses another one, is applied (vanilla TDLib) | S13 |
| v10.3.3 | A message, which `getDifference` passed without returning it, is dropped (vanilla TDLib) | S11 |

## Graceful restarts

`test/restart/restart_test.py <build dir> [scenario]...` runs a real server for every scenario. Test bots are marked as
authorized in their databases by `restart-test-fake-auth`, and updates are added to the update queue by
`restart-test-fake-updates`. Every scenario checks that the server exits with the code 0 and logs no errors; 12
scenarios also check that the server counted exactly the requests of the first bot, which were answered to the test,
for example, 80460 requests during 10 restarts in `policy`.

| Scenario | Outcome |
|---|---|
| `webhook` | 3 restarts while 300 updates are delivered to a webhook with 10 connections, which calls an API method before answering, under a load of requests: every update is delivered exactly once, none of about 23000 requests fails and the slowest takes 0.52 seconds, the webhook parameters and the secret token are kept |
| `polling` | An active long polling request is answered immediately; polling continues after the restart |
| `polling_pending` | Updates, which weren't confirmed before the restart, and `getUpdates` requests delayed by the restart are served by the new instance: every update is received exactly once and in order |
| `drain_timeout` | A request, which can't finish, prevents the restart: the restart is cancelled after the timeout, nothing is delayed, the bot works; the failure is counted for the bot and by the server with the reason `drain_timeout` and logged with `(reason drain_timeout)` |
| `cancel_with_getupdates` | A `getUpdates` request delayed by a cancelled restart is answered by the old instance |
| `webhook_change` | `setWebhook` during a restart cancels it; no update is delivered twice; the failure is counted for the bot and by the server with the reason `webhook_changed` and logged with `(reason webhook_changed)`, and with the option the key step is counted as `skipped` |
| `close_during_restart` | `close` during a restart cancels it; delayed requests are answered; the failure is logged as `Failed to restart TDLib instance of bot <id>: closing (reason closing)` and kept by `tgbotapi_tdlib_failed_restarts_total{reason="closing"}`, while the bot is removed with its metrics; `logOut` during a restart cancels it too and is logged with `logging out (reason closing)`, and the bot, which isn't removed offline, because TDLib can't send `auth.logOut`, counts the failure with the reason `closing`; `logOut` after the `Client` paused requests, but before `ClientManager` continued the restart (the test hook `restart_continue_delay_seconds=2` widens this window), is logged as `Cancel graceful restart of TDLib instance: logging out` and then, when the restart is continued, `Failed to restart TDLib instance of bot <id>: Restart was cancelled (reason closing)`, so the reason saved by the cancel reaches `ClientManager`, and the failure is counted once with the reason `closing` |
| `network_failure` | A failure to disable network of the instance (test hook `fail_disable_network=1`) cancels the restart with `failed to disable network (reason network)`, counted for the bot and by the server with the reason `network`; nothing is restarted, and the 3 pending updates are served |
| `shutdown_during_restart` | The server is stopped during a restart: it exits in time, delayed requests are answered |
| `restart_all` | `?restart=all` restarts all bots one by one, one at a time; no failure is counted |
| `policy` | Restarts because of the memory limit and the uptime; the heap after 10 restarts is within 10% of the heap after 2 |
| `policy_limits` | The minimum uptime and the cooldown are respected |
| `malloc_trim` | Free memory is returned to the OS once after restarts |
| `options` | Invalid values of all new options are rejected; a token of the statistics port, which is shorter than 16 characters or contains spaces or non-ASCII characters, is rejected with its error message in the option and in the environment variable |
| `stat_access` | Without `--http-stat-token` all pages of the statistics port, including `?restart=` and `?v=`, are denied with 403, and the warning about it is logged at the default verbosity level; with it every request without the right token in `Authorization: Bearer` is denied with 401, including other schemes, malformed credentials and the token in another case; denied requests show no data and change nothing; the right token opens every page with the scheme in any case and with several spaces before the token; whitespace around the configured token is ignored; the option overrides the environment variable; a token of 16 characters is accepted |
| `metrics` | Requests by status code and reason, request durations except `getUpdates`, all types of input files, abandoned requests, rejected requests, webhook deliveries by result, filtering by bot, removal of a closed bot, a single series for several tokens of a bot; without restarts `tgbotapi_tdlib_retired_instances` is 0, `tgbotapi_tdlib_failed_restarts_total` has every reason with 0, and the failures of the bot, key steps and ages of old instances have no series |
| `metrics_disabled` | Without CPU and memory sampling their metrics aren't exported, and the bot memory limit is ignored with an error |
| `resources` | CPU time of bots and threads adds up to the CPU time of the process and continues after restarts; disk usage, disk I/O and TDLib object counts are exported |
| `memory` | Memory of each bot is estimated within 5σ of the exact heap, attributed to the right bot, and the bot memory limit restarts only the bot, which exceeds it, without memory leaks |

The offline tests can't cover what needs Telegram servers: receiving of new updates from TDLib, downloading and sending
of files, `getDifference` after reopening of an instance, and cancellation of a restart because updates arrived after
network was disabled. They don't cover two safety limits, which can't be reached in a test of reasonable size: 10000
delayed requests and a restart lasting longer than the drain timeout plus 120 seconds.

`restart_test.py <build dir> --server-arg=--tdlib-restart-hot-handover` runs the same scenarios with the option of hot
handovers, so every restart is a hot handover. The test bots have no `session_count`, so each server checks that every
started restart logged `Skip temporary key for the next TDLib instance of bot <id>: session_count is 0` and that no line
of a usual restart appeared (`Closed TDLib instance`, `Close TDLib instance for restart` and the former
`without hot handover`). The scenarios `drain_timeout`, `cancel_with_getupdates` and `close_during_restart` are skipped
unless they are named, because a hot handover doesn't wait for active requests (all 3 failed for this reason in the run
of 2026-12-12). In `policy` and `policy_limits` the test hook `successor_connect_timeout_seconds=0` routes requests to
the new instance right after the switch, so that the old instance is closed then, as when the new instance connects
in production: offline the new instance never connects, so every old instance would live for the 5-second timeout of
the routing, and the memory limit, which doesn't restart bots while an old instance is alive, would make too few
restarts in the time of the scenarios (both failed so without the hook in the run of 2026-12-12; with it both pass).
`hot_policy` below tests the policies with old instances alive.

## Hot handovers

`test/restart/hot_handover_test.py <build dir> [scenario]...` runs a real server with `--tdlib-restart-hot-handover`
for every scenario except `hot_cold_without_flag`. `restart-test-fake-auth <td.binlog> <bot id> 4` also writes the
option `session_count = 4` into the database, as if Telegram allowed the bot 4 main sessions, so that the old instance
runs the key step, and every instance uses 3 main sessions; `hot_one_session` uses bots with `session_count` 1 and none.
Without network access the old instance can't prepare the temporary key of the new one (td-patch 0004): every
scenario checks the handover without the key, after the timeout of the key step, which is shortened by a test hook
except in `hot_key_timeout`. The new instance never connects offline, so after the switch requests go to the old
instance until the timeout of 5 seconds, which a test hook shortens to 1 second in most scenarios; every server checks
that requests were routed to the new instance at most once per switch, by the timeout, that no old instance was
closed by itself before, and, with the option, that no restart was a usual one (no `Closed TDLib instance` line). The
values below are from the run of 2026-12-10, of the last five scenarios before `hot_handover_metrics` from the run of
2026-12-12, and of `hot_handover_metrics`, `hot_first_use_memory` and the checks of metrics from the runs of
2026-12-13.

| Scenario | Outcome |
|---|---|
| `hot_key_timeout` | With the production timeouts the key step lasts 10.00 seconds with the state `preparing`; 101 `getMe` requests during it take at most 0.005 seconds, and a long polling request with a timeout of 3 seconds is answered after 3.00 seconds, not earlier; then the handover moves the database to the slot 1, requests are routed to the new instance 5.00 seconds after the switch, and only then the old instance is closed; requests are counted exactly, no restart failed; after the switch `tgbotapi_tdlib_retired_instances` is 1 and the age of the old instance is below 4.9 seconds, after its close 0 and no age, and the key step is counted as `timeout` |
| `hot_key_cancel` | `close` during the key step cancels the restart with `(reason closing)` in the log, and the bot works again; `logOut` during it cancels the restart too, and the bot, which isn't removed offline, counts the failure with the reason `closing` and no key step; `setWebhook` during it doesn't cancel it, and the new instance delivers all updates to the new webhook once with its secret token; the server is stopped during the key step in 0.03 seconds; the cancel by `close` is counted by the server with the reason `closing`, while the closed bot is removed with its metrics milliseconds later, and the handover with `setWebhook` counts the key step as `timeout` and no failure |
| `hot_inflight` | A request, which can't finish without network, stays in the old instance, while 17367 requests in 4 threads get no error and take at most 0.12 seconds over the handover; the old instance is closed by its lifetime limit (shortened to 4 seconds), and the request fails with `500 request aborted`; a second restart requested meanwhile starts only after that and moves the database back to the slot 0 |
| `hot_routing` | After the switch a request, which can't finish without network, and `getMe` go to the old instance, while `setWebhook`, `getWebhookInfo`, `getUpdates` and `deleteWebhook` go to the new one: the statistics show the webhook of the new instance, and `getUpdates` gets `409` while it is set; requests are routed to the new instance 5.00 seconds after the switch by the timeout of 5 seconds, then the old instance, whose lifetime of 1 second has expired, is closed: the request it got fails with `500 request aborted`, while the same request sent after the routing stays active in the new instance; with all requests sent to the old instance, or none, the scenario fails |
| `hot_delayed_uploads` | The server runs without `--local`, so that the upload throttle delays all but the first 6 of a burst of multipart uploads of files of the same size above 100000 bytes, each by 0.2 seconds more than the previous one; 20 such `sendPhoto` uploads, sent to the old instance after the switch and 1.99 seconds before the routing (timeout 2 seconds), are all answered by it with `400 There is no photo in the request` in 0.00-2.79 seconds, the last after the routing, and the old instance is closed 0.83 seconds after the routing, after the last of them; without the count of delayed uploads in `can_close_for_restart`, it is closed 0.02 seconds after the routing, and the delayed uploads fail with `429 retry after 5` |
| `hot_polling_pending` | Updates, which weren't confirmed before 2 handovers, and `getUpdates` requests delayed by them are served by the new instances: every one of 50 updates is received exactly once and in order; after each handover the new instance logs `Change session_count from 1 to 3` after `Previous TDLib instance of bot ... was closed` |
| `hot_long_poll` | An active long polling request is answered after the 2-second key step, in 2.90 seconds, and the next one is served by the new instance |
| `hot_webhook` | 3 handovers while 300 updates are delivered to a webhook with 10 connections, which calls an API method before answering, under a load of requests: every update is delivered exactly once, none of 21621 requests fails and the slowest takes 0.13 seconds, the webhook parameters and the secret token are kept |
| `hot_cut_failures` | A file instead of the slot 1, a directory instead of the pointer and a cut deadline of 0.05 seconds cancel the handover with `failed to copy the database`, `failed to switch the database` and `the cut wasn't finished in time`; the old instance serves the pending updates; the database of the old instance, read after the server is stopped, keeps none of the options `xinvoke_without_updates`, `xkeep_temp_auth_keys` and `xprepare_successor_key`; after the obstacle is removed the next handover by a restarted server succeeds, and every update is received exactly once and in order; each failure is counted for the bot and by the server with the reason `cut` |
| `hot_kill` | The server is killed during the key step, right after the commit, while the old instance finishes a request, and after it was closed: a restarted server works from the slot of the pointer (the other slot is moved away, so a server, which opened it, couldn't authorize the bot), the remaining 7 of 10 pending updates are received once, the next handover works, and nothing is logged as an error or `Logging out` |
| `hot_without_flag_after_handover` | After a handover to the slot 1 the database of the new instance keeps neither `xinvoke_without_updates` nor `xsingle_main_session`; a server without the option works from the slot 1 (the slot 0 is moved away), delivers the pending updates, and a cold restart keeps the slot |
| `hot_bad_pointer` | A pointer file with the content `2` isn't taken for the slot 0: the request gets `429` and the error `Failed to read the database slot` is logged; after the file is fixed the bot works |
| `hot_restart_all` | `?restart=all` with an active request in each of 2 bots: the second bot is handed over while the old instance of the first one still finishes its request; each bot is restarted once |
| `hot_successor_failure` | A new instance, which fails to start (test hook), is created once more and restores the webhook without any request; the handover is counted as a restart once the instance created once more is authorized; if it fails twice, the failure is counted for the bot with the reason `successor_failed` and logged as `Failed to restart TDLib instance of bot <id>: the new TDLib instance failed to start (reason successor_failed)`, neither the bot nor the server counts a restart, the old instance answers requests until the timeout of the routing (3 seconds), then it is closed, and the bot works again on the next request, while the server keeps the failure with the reason `successor_failed` |
| `hot_close_during_drain` | `close` after the switch, while requests go to the old instance (routing timeout 30 seconds), closes the new instance and then at once the old one, which was finishing a request (lifetime limit 60 seconds): the request fails with `500 request aborted` right after the close, no routing line is logged, and the bot works again on the next request |
| `hot_metrics_stats_shutdown` | While the old instance finishes a request, every metrics page is valid, the bot is listed once with the uptime of the new instance and with the age of the old instance, `tgbotapi_tdlib_retired_instances` is 1, and the server stops in 0.03 seconds |
| `hot_malloc_trim` | `--malloc-trim` returns free memory once, 10 seconds after the old instance was closed by its lifetime limit of 12 seconds, so not 10 seconds after the switch |
| `hot_one_session` | Bots with `session_count` 1 and without it are handed over twice with the production timeout of the key step: each handover logs `Skip temporary key ... session_count is 1` (or `0`) 0.001-0.004 seconds after the start of the restart and neither `Prepared temporary key` nor `Failed to prepare temporary key`; all 20 pending updates are received exactly once and in order, no instance logs `Change session_count`, and the database keeps none of the options of the handover; both key steps are counted as `skipped` |
| `hot_unknown_session_count` | If `session_count` isn't received (test hook), the bot is handed over without the key step 5.00 seconds after the start of the restart, with `session_count is unknown`, and the key step is counted as `skipped` |
| `hot_option_failure` | If an option of the TDLib patches wasn't set at the start (test hook; TDLib answers `Option name is too long`), an automatic restart is cancelled in Preparing with `options of hot handovers weren't set at the start of the TDLib instance`, requests aren't paused, the pending updates are served, the next automatic restart isn't started in the next 8 seconds, and a requested restart is cancelled again; nothing is restarted as a usual restart; both failures are counted for the bot and by the server with the reason `hot_options` and logged with `(reason hot_options)`, and no key step is counted |
| `hot_cold_without_flag` | Without the option bots with `session_count` 4, 1 and none are restarted as usual: `Closed TDLib instance`, no line of a hot handover and no pointer file |
| `hot_policy` | With 2 bots without `session_count`, minimum uptime 0 and cooldown 0, and every old instance alive for 6 seconds (routing timeout), longer than the period of 5 seconds of the memory checks: `--tdlib-restart-memory-limit-mib=1` makes 3 handovers, each started after the old instance of the previous one was closed (old instances lived 6.03-6.04 seconds; without the condition `retired_instance_count_ == 0` in `ClientManager::check_restarts`, the second bot was restarted 1.1 seconds before the old instance of the first one was closed, and the scenario failed); `--tdlib-restart-bot-memory-limit-mib=1` under a load of both bots, each of which keeps about 1 MB of 100 messages to itself, which can't be sent offline, restarts a bot while the old instance of the other one is alive; without the messages the second bot uses 0.4-0.5 MiB and isn't restarted in 90 seconds, so the scenario fails (run of 2026-12-13), while before `ClientManager::warm_up_threads` it passed without them, because buffers of threads of 1 MiB were attributed to the bots |
| `hot_handover_metrics` | With 2 bots, the key step disabled by `successor_key_timeout_seconds=0` and the old instance kept by a request until its lifetime limit of 4 seconds: before the handover no old instance is alive; after the switch `tgbotapi_tdlib_retired_instances` is 1, the first bot has the age of its old instance, which grows from 0.02-0.03 to 1.02-1.04 seconds in a second (2 runs), also on the page filtered by bot, and the second bot has none; after the close 0 and no age; the key step is counted as `disabled` (and `Failed to prepare temporary key ...: disabled` is logged) for the first bot and not at all for the second one; with the test hook `successor_key_ready` the key step is counted as `prepared` and logs `Prepared temporary key` |
| `hot_first_use_memory` | In the audit mode with 2 bots 1 second after their start the exact part `tdlib` of the first bot is 836-851 KiB and of the second 436-459 KiB, and the part `client` of the first bot grows from 8 to 15 KiB at its first hot handover (6 runs); the memory is read 1.0 second after the start of the first bot, which is checked by its uptime from the same page, because the SSL context of the process adds about 0.8 MiB to the first bot 5 seconds after its start; a server, which was read 4.5 seconds or later after the start, is started again up to 3 times, and the scenario then fails with `the memory was read too late` (checked with a delay of 5 seconds); with a server built without the call of `warm_up_threads` the scenario fails: 2897-2908 and 450-459 KiB, and the part `client` grows from 8 to 1043-1044 KiB (3 runs), because the 1 MiB buffer of `td::StackAllocator` is created by the first use of threads of TDLib in the context of the first bot and by the database copy of the handover in the thread of webhook certificates |
| `hot_test_dc` | A bot of the test DC is handed over with `td_test.binlog`; its log lines have the label `<id>_test` |
| `hot_retired_close` | The old instance, idle after requests went to the new one, is closed by its gate after the routing, with its tag, without `lifetime`, and without any line of the former network-off close (`Disable network`, `Enable network`, `Failed to disable network`, `offline for`), with and without session continuation (`disable_session_continuation=1`); `hot_inflight` checks that an old instance with an active request is closed by its lifetime limit, never offline, and that the next one is closed by its gate |
| `hot_continuation_option` | The option `xcontinue_main_sessions` is saved in the database of an instance started with `--tdlib-restart-hot-handover`, and reset by a start with `--tdlib-restart-no-session-continuation`, with the hook `disable_session_continuation=1` or without `--tdlib-restart-hot-handover` |

The cuts of the hot handovers took 0.0035-0.0036 seconds in the runs of 2026-12-20 (`hot_routing`, `hot_inflight`; the
database of a test bot has about 12 KB): since step 3 of RC2 the steps of the cut follow each other by their answers, and
the quiet period of 0.1 seconds after network was disabled is gone.

`handover-test telegram-bot-api/Client.cpp` checks the parts of `telegram-bot-api/Handover.cpp`: every TDLib update in
the cases of `Client::on_update` (read from the source, so a new case fails the test until it is classified) has the
action of the design (section 6.2 of the design, with V17: new and edited messages of all chats are handled), a dropped
update has its TDLib name and other updates have none, and updates, which aren't handled, are passed; the counts of
dropped updates are written by type in the order of the names with their total; deduplication skips an update delivered
by the other instance once, remembers nothing before the old instance is retired or after the overlap except the entries
of the old instance, which expire in a day; messages of private chats and basic groups are skipped once in both orders
of the instances, an edit and the same message identifier in a supergroup are other updates, and after the old instance
is closed its message is skipped once by the new instance, while the messages of the new instance aren't remembered, and
a message, which only the old instance delivered, keeps the deduplication active until it expires; keys differ by chat,
edit date, content type and voter counts, so the documented limits hold: a message, which one instance received before
an edit and the other one after it, is delivered twice as a new message and its edit is skipped, and of two edits in the
same second the second one is delivered twice, if one instance handles both first, or skipped, if the other instance
handles it first; the number of skipped updates is counted per handover; `getUpdates`,
`setWebhook`, `deleteWebhook`, `getWebhookInfo`, `close` and `logOut` go to the new instance at once, and other methods,
for example `getMe` and `sendMessage`, don't; test hooks are parsed; the copy writes the database and then the pointer,
an expired deadline leaves the pointer unchanged, a directory instead of the pointer and a file instead of the slot fail
with their messages, an error of the file system has the code 0 and keeps its errno description in the message, and a
database, which is written during the copy, is detected with its own code. The errors of restarts
(`create_restart_error` in `telegram-bot-api/BotMetrics.h`) carry every reason in a range of codes from 2^20, which
`get_restart_fail_reason` reads back, while an error with any other code, for example an errno code such as `EIO`, the
code of a changed database or `Lost promise`, is classified as `other`; with the reasons coded as 0-8 or the errno code
kept by the copy, the test fails.

Test hooks are read only from the environment variable `TELEGRAM_BOT_API_TEST_HOOKS`, a comma-separated list; without
it the server works as in production:

| Hook | Effect | Production value |
|---|---|---|
| `successor_key_timeout_seconds=<s>` | Timeout of the key step; 0 skips the step | 10 |
| `cut_timeout_seconds=<s>` | Deadline of the cut | 2 |
| `retired_lifetime_seconds=<s>` | Lifetime of the old instance after the switch | 3600 |
| `successor_connect_timeout_seconds=<s>` | Maximum time after the switch, during which requests go to the old instance until the new one is connected; 0 sends all requests to the new instance at once | 5 |
| `fail_successor_init=<n>` | The first n new instances of handovers close themselves at start, as if they failed to start | 0 |
| `fail_successor_at_query=<n>` | The first n new instances of handovers don't authorize their `Client` and close themselves, when their TDLib gives them a callback query, as if they failed before their authorization after they received it (report RC2, 4.8 rows 6 and 7) | 0 |
| `fail_hot_option=1` | Every instance sets one more option of hot handovers, whose name TDLib refuses as too long, at its start | 0 |
| `lose_session_count=1` | The answer for `session_count` at the start of a restart is ignored, as if it didn't come in 5 seconds; with session continuation the restart is cancelled then | 0 |
| `successor_key_ready=1` | The answer to the request of the key step is taken for a prepared key, as if TDLib prepared it at once, which needs network | 0 |
| `restart_continue_delay_seconds=<s>` | `ClientManager` continues a restart, which the `Client` paused, after the delay, during which requests still go to the `Client`; logs `Continue the restart of bot <id> in <s> seconds because of a test hook` | 0 |
| `fail_disable_network=1` | The answer of TDLib to the request, which disables network in a restart, is taken for an error | 0 |
| `disable_session_continuation=1` | The option `xcontinue_main_sessions` of td-patch 0008 isn't set at the start of an instance, as with `--tdlib-restart-no-session-continuation` | 0 |
| `fail_relay_updates=1` | The request `xrelay_updates` of the preparation of a hot handover has a name, which TDLib refuses as too long, so the relay of updates fails to start, and the handover is cancelled (`failed to relay updates: ...`) | 0 |
| `ignore_relay_clean=1` | The answer of TDLib to `xrelay_updates` in the preparation is ignored, as if the clean point never came, so the wait ends by its deadline (`the relay of updates didn't reach its clean point in time`) | 0 |
| `ignore_database_saved=1` | The answer of TDLib to the save of the database in the cut is ignored, so the cut ends by its deadline (`the cut wasn't finished in time`) | 0 |

### The delivery during the wait for the main session `#0`

v10.3.6 brought a pause of the delivery, and no test covered it: the pause of a hot handover, which had lasted for
milliseconds, waited since then until the main session `#0` of the old instance had no query in flight and the relay of
updates was clean, but `getUpdates` was still delayed, the long poll answered and the webhook paused at its start. In
production (v10.3.7, 2026-12-24, one bot with long polling) `getUpdates` was delayed in 5 handovers for 9.99, 1.35, 0.45,
5.07 and 0.26 seconds; the cuts took 0.03-0.06 seconds. No update was lost, but [RESTARTS.md](RESTARTS.md#hot-handover)
promises less than a second. All tests of v10.3.6 and v10.3.7 checked only, that every update is received once, and the
fake DC answered the held query of `#0` at once after its exclusion, so none asked for updates during the wait.

Now the wait is a part of Preparing (`Client::prepare_first_session_handover`), in which nothing is delayed, and Pausing
begins, when both facts are known. What protects from losses is the same code in the same order: `#0` is excluded and the
relay started by the same two requests, the cut comes only after both facts, however long they take, `HandoverDedup`
remembers from its start in Preparing, and `#0`, which gets no new queries, stays idle, and later pushes are copied. The
old instance added updates to the update queue during the whole wait before too; new is only that they are read from the
queue and confirmed there meanwhile. The queue is shared by the instances and by all requests of the bot, each of which
is handled in one step of the thread, so it doesn't matter, whether an offset is confirmed by the old instance or by the
new one.

`test/restart/continuation_test.py` (harness build) checks it by facts, never by elapsed time: the fake DC holds the
answer to a query in `#0`, and every check is made, while it is unanswered. Besides that every update of the run must be
received once, `update_id` of all of them must be consecutive.

| Scenario | What it checks |
|---|---|
| `slow_query` | Three handovers in a row, each with a held query in every main session: a long poll of before the restart returns the next update instead of an empty answer; updates of every kind, pushed to all sessions, also to the busy `#0`, are returned and confirmed; the statistics page says `preparing` and no delayed request; the log has the idle `#0` and the clean relay before the start of the pause and the pause before the cut. At the end of the wait and in the pause (widened by `restart_continue_delay_seconds`): (1) an update returned by the old instance and not confirmed, a request with the old offset over a connection, which is closed before the answer, and the same request again: the new instance returns the update with the same `update_id`, and later ones; (2) an offset confirmed by the old instance right before the pause and one by the new instance with the request, which was delayed, becomes a long poll there and returns the next update; (3) nobody polls until the end of the switch |
| `slow_query_two_sessions` | The same with `session_count` 2 |
| `slow_query_second_attempt` | The same, when the first new instance fails to start: the delayed requests fail with it (`500`), as before, and the next request gets the unconfirmed update from the second attempt |
| `slow_query_gap` | `#0` is idle, but the old instance holds a post after a gap in the PTS of a channel, so the relay isn't clean: updates are delivered until the clean point |
| `slow_query_allowed_updates` | `getUpdates` changes the list of allowed updates during the wait: the new instance has the new list, also for the copies of the relay |
| `slow_query_webhook` | The same delivery by a webhook in two handovers; `deleteWebhook`, `getUpdates` and `setWebhook` during the wait don't cancel the restart; the pause waits for the answer of the webhook to the update being sent |
| `webhook_changes` | 8 restarts, each with a change of the webhook during the wait and one within 30 milliseconds around its end: the restart is finished or cancelled (`webhook_changed`), and nothing is lost |
| `cancel_wait` | `#0` stays busy until the deadline: the restart is cancelled, before anything is paused; the long poll outlives it; `#0` gets queries again, the relay is stopped; the next handover works |
| `close_in_wait` | `close` and a stop of the server during the wait: the bot, which is created again, delivers the queued updates, also in a handover after it |
| `random_polls` | Handovers with a held query under random pushes and a poller with random limits, timeouts, repeated offsets, connections broken before and after the answer and concurrent requests; `CONTINUATION_TEST_SEED` is the seed |

Results of 2026-12-24 (offline): all 467 checks of the 19 scenarios of `continuation_test.py` pass, with
ThreadSanitizer the scenarios above, `kinds` and `two_sessions` without a report, and `random_polls` with 100 seeds of 3
handovers and with 5 seeds under ThreadSanitizer. In the last 60 seeds (180 handovers) `getUpdates` was delayed for 0.013
seconds in the median and 0.033 at most (`Delayed getUpdates of bot`); in production the cut takes longer, because the
database is bigger and its writes reach a disk. v10.3.7 fails `slow_query`, `slow_query_gap`,
`slow_query_allowed_updates`, `slow_query_webhook`, `webhook_changes`, `cancel_wait` and `close_in_wait`. Two of the
first 60 seeds of `random_polls` lost the first posts of a channel: they were pushed in two sessions in the wrong order
before any restart, and an update of a channel older than the first one, which TDLib got, is taken for one of a cold
start (the rule S of td-patch 0005), so the test pushes the first posts alone now.

| Mutation of the server | Killed by |
|---|---|
| v10.3.7 (the wait in the pause) | `slow_query`: the long poll is answered empty at once, and `getUpdates` returns the updates only after the cancel at the deadline |
| `getUpdates` delayed from the start of the wait | `slow_query`: the same without the empty answer |
| `getUpdates` delayed only from the cut | `slow_query`: no request is delayed in the pause; the request of the pause becomes a long poll of the old instance, which an update of the new one doesn't wake, so it returns the update only at its timeout |
| `#0` not waited for | `slow_query`, `cancel_wait`: the long poll cut short; the cut is cancelled, because TDLib refuses to release a busy `#0` |
| The relay not waited for | `slow_query_gap`, `kinds`: the cut before the clean point |
| The long poll answered at the start of the wait | `slow_query`, `cancel_wait` |
| The webhook paused at the start of the wait | `slow_query_webhook` |
| The deadline of the wait goes on without the facts | `cancel_wait` |
| The facts of the previous restart of the instance count | `webhook_changes`: a restart after a cancelled one doesn't wait |
| A restart refused after the wait (fault injection: the first 2 calls of `Client::restart` fail) | not a mutation: `webhook_changes` passes with 2 outcomes `not_restartable`; without the reset of the options in this branch it fails, because `#0` never gets queries again |

### Mutations of the release

Each mutation of the server below was built and checked by the tests of its part (offline runs of 2026-12-18; the
main build for all but those, which `continuation_test.py` kills, which need the build of the harness). The mutations of
the network-off close of the old instance (no network-off step, no quiet wait, no limit of rounds, the last round with
the network on, no fallback after a failed network-off, a late answer) were removed with that code in step 3 of RC2;
the mutations of its gate are in the row of step 3 above:

| Mutation | Killed by |
|---|---|
| No guard: a message, which an instance queued, is queued again | `repeated_message_test.py`: message 31 delivered twice, no `already_queued` line |
| The queued bit set before the update is added to the update queue | `repeated_message_test.py`: the repeat of message 36, which `allowed_updates` excluded, ends as `already_queued` instead of `not queued`, and the message is never delivered |
| The entry of the first receipt used without its identifier | `handover-test`: identifiers outside of the received ones and overwritten entries are taken for queued |
| The guard before the deduplication of a hot handover | `handover-test`: the model of the orders counts other skips of the deduplication (`QueueSimulation::guard_first`); the checks of the sources |
| No eviction from the ring of queries | `handover-test`: the oldest query after 4097 queries |
| A poll skipped by another than its last state | `handover-test`: the vote after its retraction |
| Callback queries dropped while closing not counted; no line at the close | `repeated_message_test.py`: no `Dropped ... while closing` line |
| `xcontinue_main_sessions` never set; set despite `--tdlib-restart-no-session-continuation` | `hot_handover_test.py hot_continuation_option`: the option in the database |
| No ring of queries | `continuation_test.py`: Q0 and Q1 delivered twice, no repeated queries counted |
| The ring keyed by the instance | `continuation_test.py`: Q0 and Q1 delivered twice |
| `xcontinue_main_sessions` never set (harness) | `continuation_test.py`: Q2 and M2 lost |
| The deduplication remembers a copy, which the guard skips (2026-12-18) | `handover-test`: the checks of the sources; the model of the order A `message`, B edited copy, A `edited_message` loses the edit (`QueueSimulation::remember_queued`) |
| The deduplication remembers a repeated poll state | `handover-test`: the checks of the sources; the model of a retracted vote across instances loses it |
| The keys of the old instance without the expiry of 60 seconds after its close | `handover-test`: an identical stopped draft, custom event and poll state 61 seconds after the close are skipped |
| An expired key, which wasn't collected yet, still used | `handover-test`: the same |
| No expiry of queries and poll states after 120 seconds | `handover-test`: a query of 1 second still queued after 121.5 seconds |
| No forgetting of old queries every second | `handover-test`: the check of the source of `ClientManager::run_periodic_tasks` |
| The key of a chosen inline result, a stopped draft or a custom event built before `need_deduplicate_update` | `handover-test`: the check of the source of `is_duplicate_query` |
| No eviction of the oldest query | `handover-test`: the oldest query after 4097 queries |
| A poll skipped by another than its last state | `handover-test`: the state of the last update of the poll |
| The state of a poll forgotten with its first, not its last update | `handover-test`: the poll with an update of 301 seconds forgotten at 420.5 seconds |
| `xcontinue_main_sessions` never set; set despite `--tdlib-restart-no-session-continuation` (again with `is_session_continuation_enabled`) | `hot_handover_test.py hot_continuation_option`: the option in the database |

Two mutations aren't observable offline and are checked only by review: the extension of the quiet wait by TDLib
updates, which arrive after the network was disabled, and the refresh of the time of the last TDLib update of the old
instance while it is offline; offline no update arrives after the network is disabled, and the timer of 0.1 seconds
still holds the instance (the stage-17 plan of the release expected this).

`test/handover/guard_check.sh <unpatched TDLib directory> <work directory>` configures fresh copies of the repository:
CMake applies all td-patches and configures the same tree again; without the patch 0003, 0004, 0005 or 0008, or without
one of their files, the configuration fails with "TDLib sources don't contain td-patches/..."; patches applied manually
pass with `-DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF`, unless the patch 0005 is the one of v10.3.3 (commit 8d8eea1),
v10.3.4 (commit b5ac5d7), v10.3.5 (commit 5df0847), v10.3.6 (commit a7af5ed), v10.3.8 (commit 25ad0c2) or step 3 of RC2 (commit 20f7627), or the patch 0003 of v10.3.5, or
the patch 0008 of v10.3.5, of steps 1-4 of RC2, of its review fixes or of round 2 of its final verification (commits
392f2b7, 11e6d5b, 20f7627, bc7d42d, 6ca5df5, 73f9f8a), or the patch 0008 of v10.3.6 (commit a7af5ed) or of the draft, which gives a continued session up after 3 closed connections (commit 69d3e00), which fails like a missing one: the CMake guards check strings,
which only the current versions have (the line about a send confirmed by a repeated answer of 0005, the relay line at the close of
0008, the last attempt of the next instance in `UpdateRelay.h`).

## Missing messages

`handover-test telegram-bot-api/Client.cpp` checks `MessageGapDetector` of `telegram-bot-api/Handover.cpp`
([METRICS.md](METRICS.md#missing-messages)):

* the first message sets the starting number, an identifier, which isn't positive, doesn't; messages in order, older
  numbers and duplicates open no range;
* numbers in another order and interleaved messages of two instances, with duplicates, are counted as nothing within
  the timeout; a range is counted once, at 60 seconds and not at 59.9, with its numbers, phase, cause and the time it
  was noticed; a late message is counted as recovered once, splits the range or removes it; a declared range is
  forgotten after 3600 seconds, after which a message is neither missing nor recovered;
* phases: a range in a restart is `restart`, a range across the cut or across a cancelled or a usual restart, or in
  the 60 seconds after them, is `restart`, a range of the overlap or of the 60 seconds after the close of the old
  instance is `overlap`, others are `normal`; the kept phase ends at the first check 60 seconds after the return to
  normal and not at 59.9, isn't extended by another return to normal, and ends at once with the next restart; the
  switch time is set at the transition to the overlap only;
* drops of the old instance: a dropped number, which the new instance receives in time, isn't counted, otherwise it is
  `retired_drop` with the phase, in which it was dropped, `restart` at the commit and `overlap` after the switch;
  contiguous drops within 1 second and the same phase are one range; a drop inside an unseen range splits it and keeps
  its time; drops of a whole unseen range in order become one range of drops; a drop after a declared range of drops
  starts a new range, also within 1 second; a repeated drop, a drop of a received or a declared number changes
  nothing;
* limits: with more than 1024 open ranges the lowest are counted at once and reported by the next check, also after
  splits by received messages and by drops of the old instance; declared ranges are evicted without counting them
  again; a range of 999999 numbers is one range, and numbers up to 2^31-1 don't overflow;
* repeats: a number from the starting one to the highest one, which isn't in an open or a declared range, is counted
  in the current phase, also from the other sources, a kept phase included; a number below the starting one, a late
  message of an open range and a recovered message aren't, but their next receipt is; a number of a range forgotten
  after 3600 seconds is (the documented false positive); messages of two instances in the overlap are;
* the label values, `Counts::add`, the count of checked messages by source, also of old, repeated and dropped ones, and
  the description of a range for the log line;
* the metrics written by `MessageGapDetector::write_counts` into a `MetricsWriter`, with a different value in every
  series: the series of a bot only above 0, the server totals with every label and 0; the log lines: at most 10 ranges,
  then the sum of the others with the next at most 100 of them as `<first>-<last>` or `<message_id>` and the number of
  the others, then the ranges counted before the timeout;
* first receipts: a repeat tells the source, the instance and the time of the first receipt, the highest number and
  the current phase, also `restart` and `overlap`; a repeat doesn't overwrite the first receipt; the first receipts of
  1024 numbers are kept, the next number takes the entry of the number 1024 below it, after which that number has no
  first receipt; a late message of an open range writes its first receipt, unless it is 1024 or more below the highest
  number, and then it doesn't overwrite the entry of the newer number; a message dropped by the old instance keeps the
  receipt of the drop, also when the other instance receives it; numbers below the starting one are neither repeated
  nor known; the table takes 16384 bytes from the first message and doesn't grow after 5000 messages;
* recovered messages: the phase and the cause of the declared range, also `retired_drop`, its declaration time and the
  current phase; the recovered message becomes the first receipt; the counts of outcomes;
* the limit of lines: 10 lines, the 11th to 13th in the same 60 seconds suppressed, the next line after 60 seconds
  reports 3 suppressed lines once, a period starts at the first line after the previous period;
* the lines of a repeat with and without the first receipt, of the old instance, of an outgoing message, with the
  number of suppressed lines, of a recovered message of both causes, and the line of every outcome;
* the sources: `Client::on_update` calls `track_message_id` after the branches, which keep updates for later, and
  before the gate of the old instance drops an update, and passes its mark of a repeat to `add_new_message`;
  `track_message_id` takes `updateNewMessage` and `updateMessageSendSucceeded` with their sources, skips messages being
  sent, messages without a server number and chats other than private chats and basic groups;
  `process_new_message_queue` gives a marked message the outcome `unknown`, when the instance is closing, or
  `skipped` with the reason, `deduplicated`, or `queued` or `not_queued` by the identifier, which `add_message_update`
  and `add_update_impl` return; `need_skip_update_message` names the reason `outgoing` only where it skips an outgoing
  message, whose content isn't let through, and `older than a day` only where it skips by the date;
  `start_up` sets the tag `<bot id>.<instance number>` once, before the TDLib instance is created; `ClientManager` sets
  the phase after every change of `restart_state_` to `None` or `Preparing` and when the old instance is closed, keeps
  the counts of a removed bot, checks the ranges every second, and exports the server totals with zeros; `BotMetrics`
  writes the series of a bot under their names and logs the lines of `get_log_lines`.

`test/restart/repeated_message_test.py <build dir>` runs a real server, whose TDLib instance of the bot connects to the
fake DC of `handover/fake_dc.h` (`restart-test-fake-dc`, `test/restart/fake_dc.cpp`), which writes the database of the
bot with its fake keys and itself as the SOCKS5 proxy, answers `updates.getState`, `updates.getDifference`,
`help.getConfig` and `messages.sendMessage`, and pushes updates. It takes about 70 seconds. The fake DC pushes the
update with PTS 103 of message 31 twice and the update with PTS 102 never, so that TDLib applies both copies and logs
the chain with the tag `1087968824.1`; getUpdates returns message 31 twice, and the server logs the repeat with its
first receipt and `queued as update <update_id>` of the second copy, and counts `outcome="queued"` for the bot and the
server. 11 more copies of message 31 with the next PTS are delivered and counted, but the limit of 10 lines of a bot in
60 seconds, whose period started with the first repeat, logs the repeats and the outcomes of only the first 9 of them.
Message 32 is pushed 60 seconds after message 33: it is logged as missing, then as recovered with the phase
`normal` and the cause `unseen` and with `; 2 earlier lines about repeated or recovered messages were suppressed`, and
counted as both. The bot sends message 34 (`updateShortSentMessage`), and the fake
DC pushes `updateNewMessage` of the outgoing message 34: TDLib gives it again, the server logs the repeat with the
source `new_outgoing`, the first receipt `send_succeeded` and the outcome `skipped: outgoing`. After a requested restart
each instance logs `Logged in as` with its tag, `1087968824.1` and `1087968824.2`, and message 31 pushed again is
logged by instance 2 in the phase `restart` with the first receipt of instance 1, at least 60 seconds ago, and queued.
With `allowed_updates` `["callback_query"]` message 31 pushed again gets the outcome `not queued: filtered by
allowed_updates or failed`, counted as `not_queued`, and with the default `allowed_updates` the next message is
delivered. Every line of the bot has one of the two tags, no error is logged, and the server exits with 0: 35 checks
pass. An earlier version of the fake DC failed one run, because TDLib logged an error about the date of message 34,
which changed by a second between the answer to `messages.sendMessage` and the pushed update; the fake DC now pushes an
outgoing message with the date of its answer, and a message pushed again with the date of its first push.

Each of these mutations fails `handover-test` and `repeated_message_test.py`: the mark of a repeat not passed to
`add_new_message`, repeats logged only in the overlap instead of outside of it, the tag without the number of the
instance, `queued` and `not_queued` swapped, the declaration time of a recovered message replaced by the current time,
the reason `outgoing` not named by `need_skip_update_message`, 11 lines allowed in 60 seconds instead of 10, a
suppressed repeat logged with its outcome, an outcome counted only if its line is logged, and the number of suppressed
lines not reported; and each of these fails `handover-test`: a first receipt overwritten by a later receipt of the number, no window
of 1024 numbers for late messages, and the count of suppressed lines not reset (offline mutation runs of scratch copies
of the sources, which were restored afterwards).

Each of these mutations of the detector fails the test: no precedence of phases, no recovered count, merging drops
without the time limit, across phases, into a declared range or into a range of another cause, an emptied range left
after a merge, no limit of ranges after a new number, a split by a received message or a split by a drop, a dropped
next number taken as received, a split drop with a new time or the phase of the unseen range, a drop splitting a range
of drops or a declared range, strict comparisons with the timeout and the expiry, no expiry of declared ranges, no
starting number, an identifier, which isn't positive, taken as the starting number, the time of a declared range not
reset; no kept phase, a kept phase extended, never ended, ended a second early, not checked or not ended by the next
restart; no count of checked messages or no sum of it; recovered written as missing, the phase and the cause swapped
in the labels, a series of a bot written with 0; one more logged range, no line of the ranges counted before the
timeout. And of the sources: no call in `on_update`, no `updateMessageSendSucceeded`, any change of
`track_message_id`, for example a return at its start or a chat condition, which skips every chat (its text is
compared exactly: a change must pass a live run and `repeated_message_test.py` and be copied into the test), no phase
at the start, the cancel or the end of a restart or at the close of the old instance, no counts of removed bots, no
zeros of the server totals, the names of the series of a bot swapped, the log lines not logged with WARNING. And of the
additions of the release, in which the old instance handles messages: repeats counted without the starting number, in
the phase since the last message in order or not below the lowest range; the hidden ranges not limited or a single
message listed as a pair; the source names swapped; checked messages counted without the source; `Counts::add`
without repeats; repeats of a bot written with 0, checked messages of a bot written only with zeros;
`updateNewMessage` dropped again; the counts of dropped updates not sorted or without the total; the entries of the
new instance kept after the old one is closed; the deduplication of messages limited to supergroups again, and the log
line of the close without the counts by type (15 of 15 mutations of `Handover.cpp` and 2 of `Client.cpp`). These are
mutations of scratch copies of the sources or of the worktree, which was restored afterwards.

The micro-benchmark of `handover-test` measures `MessageGapDetector::on_message` in the Release build on a 4-core
virtual machine (Intel Xeon, `handover-test` output): 2.0 ns per message in order, 31.5 ns with `td::Time::now()`, which
the hook reads for each message, 5.3 ns for pairs in reverse order, each of which opens and closes a range, 2.0 ns for
each message received by both instances, 9.2 ns for a duplicate with 1024 open ranges, and 54 ns per message, when 1024
ranges are closed from the lowest, which is the worst case; during `test/run_all.sh` the same cases took up to 1.8 times
longer (3.6 ns in order, 83 ns in the worst case). The sources and the count of repeats changed these costs by at most
the spread of the runs: in 3 runs, which alternated with the version before them on another 4-core virtual machine, in
order 3.1-3.7 ns against 2.9-3.5 ns, the worst case 68-83 ns against 65-69 ns, a duplicate with 1024 open ranges
11.6-17.2 ns against 10.6-12.0 ns. The first receipts and the result of `on_message` for the log lines of repeated and
recovered messages add about 2 ns per message: in 3 runs, which alternated with the version before them on a 4-core
virtual machine, in order 4.5-4.8 ns against 2.3-2.7 ns, with `td::Time::now()` 34.6-37.6 ns against 32.2-35.4 ns, a
duplicate with 1024 open ranges 10.6-11.8 ns against 9.6-10.6 ns, the worst case 53-75 ns against 64-65 ns. The hook in
`Client::on_update` also reads the type of the update and looks up the chat in a hash table; a message, which isn't
repeated or recovered, costs it one more comparison, and the handling of a new message one more comparison of the mark
of a repeat in its queue entry. The detector of a bot takes 304 bytes, 16 KiB of first receipts from the first
message, and 32 bytes per open or recently declared range, at most 1024 of them, which is 32 KiB; its array grows by
doubling and isn't shrunk, so after more than 1024 ranges it keeps 64 KiB until the bot is removed (`sizeof` with GCC
on x86-64).

`restart_test.py` (`metrics`, `restart_all`) and `hot_handover_test.py` (`hot_handover_metrics`, before and after the
old instance is closed) check that `tgbotapi_checked_messages_total` is exported with every `source` and
`tgbotapi_repeated_messages_total` with every `phase`, both with 0, that `tgbotapi_missing_messages_total` and
`tgbotapi_recovered_messages_total` are exported with every `phase` and `cause` and the value 0, and that bots have no
series of them; every scenario of both files checks that the server logged no line, whose text after the tab of the log
prefix starts with `Bot <id> is missing `; the matcher is checked on lines in the format of the server, so that it can't
miss them.

`handover/server_test.py` reads the server totals of live runs and requires that no message was missing and that
`tgbotapi_checked_messages_total` grew at least by the private messages of the run: the messages of the owner, which
the bot under test received, and the prompts, which it sent, between the first and the last metrics (5 seconds after
the first ones). After the last handover a run lasts at least 62 seconds (an option of the test), so that the losses
of the last handover are counted before the last metrics. Its `selftest` checks a clean run, missing messages, a server
without the metrics, a detector, which received nothing (hot and cold), and one, which received less, the report of the
checked messages by `source` and of `tgbotapi_repeated_messages_total` by `phase`, a server, which exports the checked
messages without `source`, and the line of the closed old instance with the counts of dropped updates by type; its dry
runs check against the mock, which counts the private messages by `source`, that the criteria pass and that the last
metrics came after the wait.

## Overflow of generations of td::Container

`td::Container` gives an object the identifier `(slot << 32) | generation`. The 32-bit generation grows by 256 on every
release of the slot, so after 16777215 releases it overflows, and the slot is never reused, so that old identifiers
don't refer to new objects. Without `td-patches/0002-container-retired-slots.patch` such a slot is counted by `size()`
and `empty()` and listed by `ids()` and `for_each` forever. The TDLib requests of a bot are kept in
`Client::handlers_`, and a restart waits for `handlers_.empty()`, so after an overflow every restart of the instance is
cancelled after `--tdlib-restart-drain-timeout-seconds` seconds, and the requests of the bot wait during each attempt.
The most recently freed slot is reused first, so a bot, whose requests seldom overlap, reuses one slot for a large part
of them; a simulation with assumed durations of requests, which isn't in the repository, gives roughly 1-30 days of
uptime of an instance with 100-3000 TDLib requests per second. In `WebhookActor::connections_` such a slot is counted as
an open connection, so a webhook opens one connection less than needed, and none when one is needed, for example, with
`max_connections=1` or when no update was delivered for 10 seconds.

`container-test` creates and erases 16777225 objects one at a time while another object exists, for two types of
objects, and checks that identifiers are non-zero and never repeat, that `size()`, `empty()`, `ids()` and `for_each`
see only the existing objects, that identifiers of the retired slot, including 0, find nothing and their `erase`
doesn't make the slot reusable, and that new objects take a new slot. It also checks that an object remains reachable
during 16777225 calls of `reset_id`, and that a moved-from container is empty. It takes 1 second in a Release build
and fails with the original `Container.h`.

The effects were reproduced with servers, in which a slot overflows after 255 releases: the 8 sources of the server,
which include `Container.h` (`Client`, `ClientManager`, `ClientManagerMetrics`, `WebhookActor`, `HttpConnection`,
`HttpStatConnection`, `BotMetrics` and `telegram-bot-api.cpp`), were compiled with the commands from
`compile_commands.json` and a copy of `Container.h` with `GENERATION_STEP = 1u << 24` first on the include path, and
linked with the TDLib libraries of a build without the patch for the original `Container.h` and of a build with the
patch for the patched one. Two more servers have the real `GENERATION_STEP`, but test-only code at the beginning of
`Client::start_up` reuses a slot of `handlers_` 16777215 times before the instance is started:

```
if (const char *reuses = std::getenv("TELEGRAM_BOT_API_TEST_REQUEST_SLOT_REUSES")) {
  for (td::uint64 i = td::to_integer<td::uint64>(td::Slice(reuses)); i > 0; i--) {
    handlers_.erase(handlers_.create(td::unique_ptr<TdQueryCallback>()));
  }
}
```

These changes aren't in the repository. The experiments are run with
`test/verify/container_overflow.py <build dir> <server> restart 300` (the servers with the real step: `restart 10
TELEGRAM_BOT_API_TEST_REQUEST_SLOT_REUSES=16777215`) and `test/verify/container_overflow.py <build dir> <server> webhook
300`. CMake refuses TDLib sources without the patch, so `container-test` is compiled with the original `Container.h`
by hand.

A test bot was started as in `restart_test.py` with `--tdlib-restart-drain-timeout-seconds=3
--tdlib-restart-cooldown-seconds=1`; a restart was requested, then sequential `getFile` requests with an invalid
`file_id` were sent, each of which is one TDLib request answered at once, and a restart was requested again:

| `Container.h` | Slot overflow | Restart after the start | Restart after the requests |
|---|---|---|---|
| Original | After 255 releases; 300 requests | Done | Cancelled after 3.4 seconds: "active requests weren't finished in time" |
| Patched | After 255 releases; 300 requests | Done | Done in 1.0 seconds |
| Patched | After 255 releases; 3000 requests | Done | Done in 1.2 seconds |
| Original | After 16777215 releases, the real step; 10 requests | Cancelled | Cancelled |
| Patched | The same | Done | Done |

A webhook with `max_connections=1`, which closes the connection after every answer, so that every update is sent
through a new connection, received 300 pending updates of a test bot:

| `Container.h` | Slot overflow | Delivered updates | `tgbotapi_webhook_connections` after `deleteWebhook` |
|---|---|---|---|
| Original | After 255 releases | 255 of 300; then no new connections are opened, and `getWebhookInfo` reports no error | -1 |
| Patched | After 255 releases | 300 of 300 in 14.5 seconds, without duplicates | 0 |

The first build of an existing build directory after the patch recompiles 207 sources of `tdcore` and 8 sources of the
server without warnings (TDLib bc9c263, GCC 13, Release), and all tests of `test/run_all.sh` pass with it.

## Memory accounting

### Why the estimate is right

**Sampling.** Each thread counts allocated bytes. Sampling is a Poisson process with the rate `1/T` on the axis of
allocated bytes, where `T` is `--memory-sampling-interval-kib`: the number of bytes until the next sample is exponentially
distributed. The axis of a thread starts at the beginning of its first allocation, or, if the sampling is enabled while
the thread waits for the recheck of disabled sampling, at the beginning of the allocation, which rechecks it, after at
most 1 MiB (see `HeapSampler.h`). An allocation of `n` bytes takes `n + 16` bytes of the axis and is sampled if a sample
point falls into it. Numbers of points of a Poisson process in disjoint segments are independent, so allocations are
sampled **independently** with the probability

    p = 1 - exp(-(n + 16) / T)

The 16 extra bytes approximate the header of a chunk, so even empty allocations can be sampled, and the weight of a
small allocation, defined below, is close to `T`. With `n + 1` instead, an empty allocation in a 32-byte chunk would
have the weight `32 T`; such rare heavy samples make the estimate skewed, and the interval of ±2 reported σ contained
the real value only in about 90% of model heaps of tiny allocations instead of 95%.

**Estimate.** Let a bot have live allocations `i` with sizes `c_i` of their chunks in the real allocator, which are the
units of the exact counter. A sampled allocation has the weight `w_i = c_i / p_i`. The estimate is the sum of the
weights of live sampled allocations:

    X̂ = Σ I_i c_i / p_i, where I_i = 1 if the allocation is sampled

This is the Horvitz-Thompson estimator: `E[X̂] = Σ p_i c_i / p_i = Σ c_i = X`, so the estimate is **unbiased** for any
sizes. A freed allocation subtracts exactly the weight, which was added (sampled allocations are placed in a reserved
address range, so `free` recognizes them by the address). Which allocations are freed doesn't depend on the sampling,
so at any moment the estimate is the Horvitz-Thompson estimate of the set of live allocations, without accumulation of
errors.

**Error.** The terms are independent, so

    Var X̂ = Σ c_i² (1 - p_i) / p_i

The server doesn't know allocations, which weren't sampled, but estimates the variance without bias from the sampled
ones:

    V̂ = Σ I_i w_i (w_i - c_i),   E[V̂] = Σ p_i (c_i / p_i) (c_i / p_i - c_i) = Var X̂

`sqrt(V̂)` is exported as `tgbotapi_bot_memory_error_bytes`. For allocations much smaller than `T` the term is about
`T c² / (n + 16) ≈ T c`, and allocations much bigger than `T` are almost always sampled and add almost no error, so
`σ ≈ sqrt(T X)`:
with `T = 64 KiB` the relative error σ / X is 5.7% for 20 MB, 2.6% for 100 MB, 1.1% for 500 MB and 0.6% for 2 GB.

**Distribution.** `X̂` is a sum of many independent bounded terms, so by the central limit theorem it is almost
normal if σ is much bigger than `T`: the real value is within 1σ, 2σ and 3σ of the estimate in 68.3%, 95.4% and 99.7%
of cases. Without assumptions about the distribution Chebyshev's inequality guarantees at least 89% within 3σ. With
few sampled allocations (`tgbotapi_bot_memory_samples` below about 100) `V̂` itself is rough, and errors are more often
underestimates.

**What isn't statistical.** The owner of an allocation is determined exactly: an allocation belongs to the bot, in
whose actor context it was made, until it is freed. The audit mode, in which every allocation is marked with its owner,
checks this rule. The total heap size `tgbotapi_heap_bytes` is exact.

### Model heaps: `heap-sampler-test`

```
cmake --build <build dir> --target heap-sampler-test
<build dir>/heap-sampler-test [test]...
LD_PRELOAD=<path to libjemalloc.so.2> <build dir>/heap-sampler-test [test]...
TELEGRAM_BOT_API_MEMORY_AUDIT=1 <build dir>/heap-sampler-test [test]...
```

| Test | Checks |
|---|---|
| `stress` | 8 threads call all allocation functions with sampling every 4 KiB; contents of every block are checked by a pattern, `calloc` by zeros, alignment and `malloc_usable_size` by their contracts; the exact counter equals the allocator statistics after all threads finish |
| `exact` | The exact counter equals `mallinfo2` of glibc or `stats.allocated` of jemalloc with a million live blocks |
| `attribution` | Blocks stay with their owner when freed by another thread in another context; `realloc` moves a block to the current owner; parts; the last registration of a context wins; memory of destroyed owners becomes unattributed |
| `edge` | Empty and huge blocks, failed allocations, lazily committed big blocks, disabled sampling, reuse of owner slots, `fork` during sampling |
| `api` | Results and `errno` of every function on errors, all forms of `operator new` and `delete`, zeroing on every reuse path, all `realloc` transitions, the size of the cache of freed runs |
| `limits` | 65535 owners, a full table of contexts, 200000 context changes, 4200 threads |
| `drift` | After 20 million operations and freeing of everything the estimate is exactly 0 and the exact counter has no drift |
| `bias` | 200 independent heaps, made by `malloc` in one thread and one context and freed entirely after each measurement, for each of 5 configurations (4 distributions of sizes, the mixed one also with the interval of 256 KiB): mean z = (estimate - exact) / σ within ±3/√200, standard deviation of z between 0.8 and 1.2, mean `V̂` within 10% of the theoretical variance, coverage of 1σ, 2σ, 3σ at least 58%, 90%, 98%; the estimate is exactly 0 after each heap is freed; exact owner memory in the audit mode. The sampler is seeded with a fixed seed, so every run checks the same samples; see [reliability of `bias`](#reliability-of-bias) |
| `first` | The first allocation of a new thread is sampled like any other: 90 first blocks of 1 MiB with sampling every 4 KiB are all sampled with their chunk as the weight; in 3900 threads the first and the second block of `T - 16` bytes are each sampled with the frequency `1 - 1/e`, and the second independently of the first (all within 5σ). After a thread with disabled sampling waits while another thread enables it, a small block isn't sampled before the recheck, and the block of 1 MiB, which rechecks the interval, is sampled with its chunk as the weight (`p = 1`, so the probability itself isn't checked for the recheck). With the main thread the test itself creates fewer than 4096 threads, so it doesn't use up the thread counters, which aren't reused, when it runs without `limits` |
| `accuracy` | Owners of 20 MB to 2 GB in 6 configurations (4 distributions of sizes, the mixed one also with the interval of 256 KiB and with `realloc` growth) under continuous allocation and freeing in 4 threads and frees in contexts of other owners: mean z over 30 snapshots within ±4/√(number of owners), which holds however correlated snapshots of an owner are, and exactly 0 after everything is freed. z of a heap of a few big blocks has heavy tails, because a missed block with a high probability of sampling gives z below -10, so the spread of z isn't checked here; `bias` checks it only for heaps made by `malloc` in one thread and one context, not for frees of live blocks, `realloc` and heaps made only of large blocks |
| `overhead` | Cost of a pair of `malloc` and `free` with and without sampling |

Results of `bias` with glibc; they are the same in every run of the same build, and other versions of glibc or of the
math library can give other numbers, which must pass the checks too:

```
tiny sizes 0-63                    interval   64 KiB, 200 heaps of 20 MB: mean error +0.375%, z mean +0.064 (must be within +-0.21), z stddev 1.01
                                   reported sigma: variance / theoretical 1.005, exact value within 1/2/3 sigma: 62.0%/99.0%/100.0%
mixed sizes                        interval   64 KiB, 200 heaps of 50 MB: mean error +0.319%, z mean +0.089 (must be within +-0.21), z stddev 1.00
                                   reported sigma: variance / theoretical 1.003, exact value within 1/2/3 sigma: 65.5%/97.0%/100.0%
mixed sizes                        interval  256 KiB, 200 heaps of 50 MB: mean error -0.128%, z mean -0.018 (must be within +-0.21), z stddev 1.00
                                   reported sigma: variance / theoretical 0.999, exact value within 1/2/3 sigma: 72.5%/94.5%/99.5%
heavy-tailed sizes (Pareto 1.1)    interval   64 KiB, 200 heaps of 50 MB: mean error -0.283%, z mean -0.088 (must be within +-0.21), z stddev 0.99
                                   reported sigma: variance / theoretical 0.997, exact value within 1/2/3 sigma: 67.0%/97.0%/99.5%
sizes 0-200 KiB around interval    interval   64 KiB, 200 heaps of 200 MB: mean error -0.151%, z mean -0.145 (must be within +-0.21), z stddev 0.91
                                   reported sigma: variance / theoretical 0.997, exact value within 1/2/3 sigma: 72.5%/95.5%/100.0%
```

All tests pass with glibc and jemalloc, in the normal and audit modes. The audit mode samples the same allocations and
gives the same results; jemalloc samples the same allocations too, but its chunks are different, and so are the
estimates and z. Over these 10 combinations of a configuration and an allocator mean z is between -0.15 and +0.11, the
standard deviation of z is between 0.91 and 1.03, the mean reported variance is 0.996-1.005 of the theoretical one, and
the exact value is within 1σ, 2σ, 3σ of the estimate in 62-73.5%, 94.5-99% and 98.5-100% of heaps.

### Reliability of `bias`

Every check of `bias` has a bound of about 3 standard deviations of its statistic. Without any bias a configuration
fails the check of mean z with the probability 0.27%, one of the checks of coverage with 0.15% and the check of the
standard deviation of z with 0.006% (normal and binomial tails for 200 heaps). If every run checked new samples, 2.1% of
runs of `bias` and 8.1% of runs of `test/run_all.sh`, which runs `bias` in 4 modes with jemalloc (4.1% in 2 modes
without it), would fail. Such a failure was seen before the seed was fixed: `test/run_all.sh` with a binary built from
master reported mean z of -0.313 for the mixed sizes with the interval of 256 KiB.

To find out whether the heaps aren't independent, which would make the bound too tight, or the estimate is sometimes
biased, `bias` was run 500 times with new samples in each run, as before the seed was fixed: 200 runs with glibc and 100
runs in each other mode.

| Configuration | Mean z, mean over runs | Standard deviation of mean z over runs × √200 | Standard deviation of z in a run, mean | Runs with mean z beyond ±3/√200 |
|---|---|---|---|---|
| tiny sizes 0-63, 64 KiB | -0.0018 | 1.011 | 0.994 | 0 |
| mixed sizes, 64 KiB | +0.0042 | 1.024 | 0.993 | 3 |
| mixed sizes, 256 KiB | -0.0025 | 0.998 | 0.996 | 2 |
| heavy-tailed sizes (Pareto 1.1), 64 KiB | +0.0019 | 0.995 | 0.998 | 1 |
| sizes 0-200 KiB around interval, 64 KiB | -0.0012 | 0.961 | 0.996 | 2 |

- 13 of 500 runs failed (2.6%; 10.5 ± 3.2 are expected without a bias): 8 of 2500 checks of mean z (0.32%, 0.27%
  expected) and 5 checks of coverage (about 4 expected). The measured coverage of 1σ, 2σ, 3σ is 67.8-68.3%, 95.3-95.5%
  and 99.66-99.73%, as for the normal distribution.
- The estimate isn't biased: in each configuration the mean of 500 values of mean z is within ±0.0042 of 0, and its
  standard error is 0.0032.
- The heaps are independent: the standard deviation of mean z is the standard deviation of z divided by √200 (0.96-1.02
  of it), while correlated heaps would make it bigger. A heap is a segment of the sampling process of the thread, which
  is disjoint with the segments of other heaps; the distance to the next sample at the end of a heap is distributed as a
  new one, and frees don't change it. `bias` checks that the estimate is exactly 0 after each heap is freed, so nothing
  of a heap remains in the next one. The tests, which run before `bias` in `test/run_all.sh`, don't change this: in 40
  more runs after them, 10 in each mode, no check failed, the estimate was exactly 0 after each of 40000 heaps, and the
  standard deviation of mean z was 0.996 of 1/√200.

The largest |mean z| of the 2500 checks was 0.264, 3.7 standard deviations of mean z. The failed value -0.313 is 4.4
standard deviations from 0, which has the probability of about 10^-5 per check and 2·10^-4 per run of `test/run_all.sh`.
Neither a dependence nor a bias, which could make it more likely, is visible, so it was a false failure, although an
unusually far one.

Therefore `bias` seeds the sampler of the main thread with `HeapSampler::set_random_seed`: the 5 configurations get the
seeds 1-5 (`HEAP_SAMPLER_TEST_SEED`, 1 by default, which was chosen before its results were known). Every run checks the
same samples and prints the same results, which are listed above for glibc, so the test doesn't fail randomly, and the
checks keep their bounds: a run with the fixed seed is one draw of the samples like a run with new samples. A change of
the sampler, which changes its random numbers, checks other samples, and then the test can fail without a bias with the
probability of 2.1%. To tell a bias from chance, run `bias` with new samples many times; 500 runs take about 2.5 hours,
about 18 seconds each:

```
for i in $(seq 500); do HEAP_SAMPLER_TEST_SEED=random <build dir>/heap-sampler-test bias; done > bias.log
awk '/ z mean .* z stddev / { k = $0; sub(/: mean error.*/, "", k); m = $0; sub(/.* z mean /, "", m);
  d = $0; sub(/.* z stddev /, "", d); n[k]++; s[k] += m; q[k] += m * m; w[k] += d } /^FAILED/ { f++ }
  END { for (k in n) printf "%s: %d runs, mean z %+.4f, its standard deviation * sqrt(200) %.3f, z stddev %.3f\n",
    k, n[k], s[k] / n[k], sqrt((q[k] - s[k] * s[k] / n[k]) / (n[k] - 1) * 200), w[k] / n[k]; printf "%d failed checks\n", f }' bias.log
```

A run with new samples prints its seed; `HEAP_SAMPLER_TEST_SEED=<seed>` repeats it.

### Real servers: `verify_memory_accuracy.py offline`

```
python3 test/verify/verify_memory_accuracy.py offline <build dir> --runs=100 --intervals-kib=64,16 --csv=accuracy.csv
```

Each run is a new server process in the audit mode with two test bots. Each bot gets a random number (10-20000) of
`sendMessage` requests with random sizes, which stay in memory of its TDLib instance and client without network; in
half of the runs the TDLib instance of the first bot is restarted before. Then the estimates are compared with the
exact values. Runs are independent, so all observations are independent, and the checks are strict: the coverage of
1σ, 2σ, 3σ must be at least the normal one minus 3 standard deviations of the binomial distribution minus 1%, mean z
must be within ±3/√n, the standard deviation of z must be at most 1 + 3/√(2n) + 0.05, and the estimate of the whole
heap must be within 4σ in every run.

Results of 100 runs for each interval (bots with at least 30 expected samples):

| Interval | Observations | Within 1σ | Within 2σ | Within 3σ | Mean z | Standard deviation of z | Total error |
|---|---|---|---|---|---|---|---|
| 64 KiB | 167 | 64.7% | 95.2% | 98.8% | -0.03 (allowed ±0.23) | 1.06 (allowed 1.21) | +0.31% of 712 MB |
| 16 KiB | 193 | 66.3% | 93.8% | 99.5% | -0.06 (allowed ±0.22) | 1.07 (allowed 1.20) | +0.08% of 737 MB |
| Normal distribution | | 68.3% | 95.4% | 99.7% | 0 | 1 | |

The estimate of the whole heap was within 2.7σ and 3.6σ in all runs. Test bots use only 1-10 MB of memory, so their
relative errors are big (median 7.6% with 64 KiB and 3.8% with 16 KiB), exactly as large as the server reports for such
amounts; the error decreases as `1/sqrt(X)`. 3 of 360 observations are beyond 3σ, while about 1 is expected; they have
11, 69 and 256 samples, and 2 of them are underestimates. Of the 131 observations with at least 100 samples one is
beyond 3σ (-3.09σ). For the bot memory limit an underestimate is the safe side: it can only postpone a restart.

### A running server: `verify_memory_accuracy.py watch`

1. Run a server with `TELEGRAM_BOT_API_MEMORY_AUDIT=1`. The mode costs 16 bytes per live allocation and a little CPU,
   so it is intended for a canary server. The estimates are the same as without the mode.
2. Run the check, for example, for an hour:

   ```
   TELEGRAM_HTTP_STAT_TOKEN=<token> python3 test/verify/verify_memory_accuracy.py watch http://<stat address>:<stat port>/metrics --duration-seconds=3600 --period-seconds=60
   ```

The tool computes z for every bot with enough samples in every scrape and prints `ALL CHECKS PASSED` or the failed
checks. Estimates of different bots are independent; consecutive scrapes of a bot are not, so the tolerances use the
smallest number of bots in a scrape.

## No added latency

**The fast path** of almost every allocation decrements the byte counter of the thread, reads the chunk size from the
header of the real allocator and adds it to the exact counter of the thread: no locks, system calls or allocations.

**The slow path**, once per `T` bytes on average, places the sampled block in the reserved range and updates free
lists, the context table and owner counters under a mutex: O(1) work without allocations and system calls, except
`mmap` for blocks of 32 MiB and more, as glibc does. Freed sampled runs up to 1 MiB are cached (up to 8 MiB); other runs
are returned to the OS with `madvise` outside of the mutex. `calloc` zeroes memory outside of the mutex too. The
duration of slow operations including waiting for the mutex is exported in
`tgbotapi_memory_sampler_operation_seconds`.

**A/B test: `latency_ab.py`.** A server with memory accounting and a baseline server built with
`-DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF` run at the same time and get the same load: 2000 requests per second over 64
connections (`getMe` and `getWebhookInfo` answered by Bot API, `getChatMember` and `getFile` answered by TDLib, and
requests with 100000-byte bodies) and probes sent by a fixed schedule: `getMe` every 2 ms and `getChatMember` every 5 ms.
A probe latency is measured from its scheduled time, so a stall of a server delays all probes scheduled during the
stall and can't be hidden. A pause of the whole machine delays both servers at the same time, so the paired
comparison of rounds cancels it out; a probe stalled while probes of the other server weren't is an own stall of the
server.

```
python3 test/verify/latency_ab.py --build=<build dir> --config=baseline=<baseline build dir>/telegram-bot-api \
    --config=accounting=<build dir>/telegram-bot-api --rounds=40 --duration-seconds=10 --json=latency.json
python3 test/verify/latency_ab.py --analyze=latency.json   # report saved results again
```

Every statistic is compared over paired rounds: the Hodges-Lehmann estimate of the difference and the 95% confidence
interval of the Wilcoxon signed-rank test, which a single disturbed round can't spoil. `PASS` means that an increase
bigger than the allowed one is rejected at the significance level of 2.5%.

Results of 40 rounds of 10 seconds on a virtual machine with 4 cores, where the load generator shares the cores with
both servers:

| Statistic | Baseline | Accounting | Difference, 95% CI | Allowed | |
|---|---|---|---|---|---|
| Failed requests | 0 of 1080120 | 0 of 1080120 | | 0 | PASS |
| `getMe` probes, p50 | 0.808 ms | 0.812 ms | +0.005 [-0.000, +0.010] ms | +0.2 ms | PASS |
| `getMe` probes, p99 | 2.671 ms | 2.684 ms | +0.041 [-0.213, +0.281] ms | +0.5 ms | PASS |
| `getMe` probes, p99.9 | 12.93 ms | 14.30 ms | -0.20 [-1.38, +1.07] ms | +3.23 ms | PASS |
| `getChatMember` probes, p50 | 1.918 ms | 1.921 ms | -0.003 [-0.016, +0.012] ms | +0.2 ms | PASS |
| `getChatMember` probes, p99 | 4.561 ms | 4.554 ms | -0.081 [-0.409, +0.160] ms | +0.68 ms | PASS |
| `getChatMember` probes, p99.9 | 20.28 ms | 18.51 ms | -1.19 [-3.23, +0.56] ms | +5.07 ms | PASS |
| `getMe` probes delayed by more than 10 ms by the server itself | 0.000% | 0.000% | +0.000 [-0.020, +0.000]% | +0.1% | PASS |
| `getChatMember` probes delayed by more than 10 ms by the server itself | 0.050% | 0.000% | +0.000 [-0.025, +0.025]% | +0.1% | PASS |
| CPU time per request | 106.3 µs | 107.2 µs | +0.93 [+0.56, +1.30] µs | +5.3 µs | PASS |
| Peak RSS | 41.8 MB | 43.1 MB | | | |

The columns of the servers are medians over the rounds. During the measurements the server with accounting made
356271 operations with sampled allocations: 29 of them took longer than 0.1 ms and 2 longer than 1 ms, and the
longest wait for the lock was 0.87 ms. Timers of the threads were delayed by more than 10 ms 285 times in the baseline
and 269 times with accounting, and by more than 100 ms 3 and 6 times; such delays happen at the same time in both
servers and are caused by the virtual machine.

On a running server the same is visible all the time: `tgbotapi_memory_sampler_operation_seconds`,
`tgbotapi_memory_sampler_max_lock_wait_seconds`, `tgbotapi_scheduler_lag_seconds` and
`tgbotapi_bot_request_duration_seconds`.

## Docker image

```
docker build -t telegram-bot-api .
python3 test/test_docker.py <build dir> --image telegram-bot-api
```

The test checks that `docker/entrypoint.sh` converts every `TELEGRAM_<NAME>` variable by the rules of the README
(values with spaces and `=`, options without a value, omitted options, arguments of the container after the options)
and doesn't put the API hash and the access token of the statistics port into the command line; that the real server started by the entrypoint uses the options
from the environment, exits with the code 0 on `SIGTERM` and rejects an invalid option; and with `--image` that a
container of the image answers an API request of a test bot from the mounted volume, exports memory metrics, which
need dynamically linked glibc, runs as the user `telegram-bot-api` and exits with the code 0 on `docker stop`.
`test/run_all.sh` runs the test without `--image`, because building of the image takes a long time.

## Metrics

Every scenario of `restart_test.py` validates every metrics page it reads: each family has one `HELP` and one `TYPE`,
counter names end with `_total`, there are no duplicate series and no bot tokens, counters aren't negative, histogram
buckets are cumulative and end with `+Inf` equal to `_count`. The scenarios `metrics`, `metrics_disabled`, `resources`
and `memory` check the values listed above. `test/test_docs.py` checks that [METRICS.md](METRICS.md) documents exactly
the metrics declared by the server.

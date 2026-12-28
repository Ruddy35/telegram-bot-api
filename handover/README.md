# Live harness of hot handovers

For a complete step-by-step procedure (in Russian) see `RUNBOOK.ru.md`; `run_tests.sh` runs every step below in
order with safety checks and packs the results without secrets (`handover/run_tests.sh help`). The acceptance test of
the server itself is `server_test.py`, see "Server-level acceptance test".

The harness runs the stage 0 and stage 1 experiments of the hot handover design on a real test bot. It doesn't use
the Bot API server: the instances of the bot under test are TDLib clients inside the harness, built with TDLib and
the td-patches of the repository exactly as the server is built, among them the patches of hot handovers:
`td-patches/0003-hot-handover-sessions.patch` (the hot handover, and a running instance changes its number of main
sessions without breaking requests in flight, `xreserved_main_session_count`; see `docs/hot-handover/evidence/elastic/`)
and `td-patches/0004-successor-temp-key.patch` (the old instance prepares the temporary key of its successor's main
session). td-patch 0003 contains the former drafts 0003 and 0004 of this directory, td-patch 0004 is the successor
key, and draft 0005 of `docs/hot-handover/evidence/elastic` (fresh temporary keys while kept) was not adopted. Only
the harness image gets three test-only patches of this directory: `0006-test-only-fake-session-count.patch`
(`xtest_session_count`, see "Reserve-1 tests"), `0007-test-only-trust-test-rsa-key.patch` (the offline tests run
the key exchange against a fake DC, see "Offline checks") and `0090-test-only-hold-hooks.patch` (hold points of the
release of the main session `#0`, which `continuation-test` sets with the option
`xtest_hold_first_main_session_release`, and of the path of the pushes and the relay markers from the Sessions through
Td to UpdatesManager, set with `xtest_hold_updates`; report RC2, 6.6, H4 and H2; and the hold points H1, H3 and H5-H8,
which the all-orders driver of `continuation-test` arms and releases, see "the wire level" below). A second bot posts numbered posts through
`api.telegram.org`, and every received update, request, cut step and TDLib warning is written to an events file,
which is analysed at the end.

| Mode | Experiment | What it answers |
|---|---|---|
| `stage0` | one ordinary instance | the server's `tmp_sessions` for the bot (`session_count`), PFS, whether the bot receives the poster's channel posts (gate G0) |
| `overlap` | E1: instance A on the bot's database and instance B on a copy run together, one main session each | whether two instances of one bot run without `AUTH_KEY_*` errors; how pushes are distributed between them; latency of one main session |
| `subscribe` | E4: overlap; then A wraps its queries in `invokeWithoutUpdates` and reconnects; then A is offline for a while | whether the subscription to updates is per connection or per session; whether pushes queued for an offline session are delivered to its unsubscribed reconnection (E4c) |
| `handover` | E2/E3: repeated hot handovers, each cut as in the design; with `--sessions=reserve1` each starts with the successor key | loss, duplicates, order, pauses of updates and requests, in-flight requests completing in the retired instance; the time of the successor key and the pause with and without it |
| `resize` | one instance shrinks its main sessions at runtime and grows back, with requests in flight (`--sessions=reserve1`) | whether a running instance changes its number of main sessions without failing, duplicating or delaying requests in flight (td-patch 0003) |
| `selftest` | offline | the analysis on synthetic events, the database copy and the pointer |
| `dryrun` | offline | six handovers (three with one main session each, three reserve-1 handovers, two of them with the successor key) and a resize of real TDLib instances on fake databases behind local fake DCs |
| `analyze <file>` | offline | the analysis of an events file again |

## Safety

* Use only test bots. **Never run the harness with the production bot**: its stage 0 is read from the logs of the
  running server (below).
* Before `overlap`, `subscribe`, `handover` and `resize` the harness checks the first instance: it must run the main
  sessions of its policy (1 with `--sessions=cap1`, `max(Neff - 1, 1)` with `reserve1`, where Neff is the server's
  `session_count` or `--fake-session-count`; counted from TDLib's log, so a missing patch is detected) with temporary
  keys, and the server must allow at least 2 main sessions for the bot (`session_count >= 2`). Otherwise it aborts
  before the second instance starts, because two instances at once would make the server invalidate the bot's key
  (`AUTH_KEY_DUPLICATED`). A `[session_count:N]` warning of TDLib is expected when the policy opens N > 1 sessions.
* The harness aborts and closes all instances at the first `AUTH_KEY_DUPLICATED`, `SESSION_REVOKED`, loss of
  authorization, `Invalidate main key`, `Drop main key` or `Destroy auth key` line, or when a request fails with an
  `AUTH_KEY_*` error. The evidence stays in the events file and the TDLib log.
* The worst case for the test bot is a lost authorization of its harness database: run `stage0` again, which logs in
  with the token. The test bot must not be used by anything else during the tests.

## Preparation

1. Bots and chats:
   * T, the bot under test, and P, the poster bot (two test bots of @BotFather).
   * C, a channel; T and P are its administrators with the right to post messages.
   * U, your account: open the private chat with T and press Start, so that T can send you messages and buttons.
2. T must not receive updates anywhere else while the harness runs: stop the test server or container that uses T.
   If T was never used with a local Bot API server, log it out of the cloud Bot API once:
   `curl -s "https://api.telegram.org/bot<T token>/logOut"` (the cloud can't be used for T for 10 minutes then).
   P stays on the cloud Bot API; nothing else may call `getUpdates` for P during the tests (the harness reads P's
   updates to see T's channel posts).
3. Identifiers: C's identifier is the `-100...` number, `chat.id` of a `channel_post` in P's `getUpdates` after you
   post something in C. U's identifier is `from.id` of a message from you to P.
4. An environment file `harness.env` with mode 600 (tokens are read only from the environment):

   ```
   HARNESS_API_ID=<api_id, the same as TELEGRAM_API_ID of the server>
   HARNESS_API_HASH=<api_hash, the same as TELEGRAM_API_HASH of the server>
   HARNESS_BOT_TOKEN=<token of T>
   HARNESS_POSTER_TOKEN=<token of P>
   HARNESS_CHAT_ID=<-100... identifier of C>
   HARNESS_USER_ID=<identifier of U>
   # optional: a slow URL for sendVideo by URL, see "In-flight requests"; a host name on port 80
   HARNESS_INFLIGHT_URL=http://<public IPv4 address>.nip.io/video.mp4
   ```

5. Build the image from a checkout of the fork that contains this directory:

   ```
   git clone --recursive -b <branch with handover/> <fork> telegram-bot-api && cd telegram-bot-api
   docker build -f handover/Dockerfile -t handover-harness:latest .
   ```

   The image name has an explicit tag, as `HH_IMAGE` of `run_tests.sh` (default `handover-harness:latest`): Docker
   Desktop doesn't find the untagged name `handover-harness` in `docker image inspect` (live run of 2026-12-10).
   The build copies the test-only `handover/0006-test-only-fake-session-count.patch`,
   `handover/0007-test-only-trust-test-rsa-key.patch` and `handover/0090-test-only-hold-hooks.patch` to `td-patches/`
   inside the image only, applies the patches of the repository and these in the order of the names through the CMake
   of the repository and builds
   TDLib (about the same time as the server image). The server build of the checkout is not changed. Compilation of
   TDLib needs up to 3 GB of memory per job (`--build-arg BUILD_JOBS=2` by default): don't build on a host whose memory
   is needed by a production server.

   For a build outside Docker, copy the three test-only patches to `td-patches/` of a scratch checkout and run
   `cmake -S handover -B build` once: `0006` changes lines of td-patch 0003 (and `0090` of 0003 and 0008), so after it
   the reverse check of CMake no
   longer detects 0003 as applied, and a second configuration would try to apply 0003 again and fail. To configure the
   same tree again, pass `-DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF`.

6. A data directory, which keeps T's harness database between runs:

   ```
   mkdir -p /srv/handover-data
   alias hh='docker run --rm -it --user "$(id -u):$(id -g)" --env-file harness.env -v /srv/handover-data:/data handover-harness:latest'
   ```

## Offline checks (no tokens, no network)

```
docker run --rm handover-harness:latest selftest
docker run --rm --user "$(id -u):$(id -g)" -v /tmp/hh-dry:/data handover-harness:latest dryrun
docker run --rm --entrypoint wire-test handover-harness:latest /data/wire /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl
docker run --rm --entrypoint successor-key-test handover-harness:latest /data/sk /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl
docker run --rm --entrypoint continuation-test handover-harness:latest /data/cont /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl
```

`handover/run_tests.sh offline` runs all five. Expected: the wire test of td-patches 0003 and 0005 (real TDLib against a
fake DC; S11-S19 check td-patch 0005, which decides a skipped message or edit by its identity, doesn't apply a chain of
PTS updates, which repeats some PTS and misses others, processes the answer to the repair of a single PTS under the PTS
of its update (S18: every kind of update in every order of the answer and its other copies), ends a send with the answer
to its repeated query (S19: 8408 orders of the answer and of the surrounding updates in private chats, supergroups and
channels, for single messages, albums, forwards and edits, at a cold start and in both instances of a hot handover;
`WIRE_TEST_SEND_THREADS` is the number of the instances, which run them, 50 by default, and `WIRE_TEST_SEND_FAMILY` a part
of the names of the orders to run; a known defect of TDLib is reported there and isn't a failure), and logs the
outcome of every skipped update and the updates lost at the close of an instance without their content, and without
which only their 70 checks of the patch fail) ends with `baseline: 73 passed, 0 failed; patch: 86 passed, 0 failed` and
`ALL OK (patched TDLib)`; the successor-key test of td-patch 0004 (real TDLib against a fake DC
that runs the server side of the MTProto key exchange with a test RSA key, generated at every run, which TDLib trusts
only with the test-only patch 0007 and the environment variable `XTEST_RSA_PUBLIC_KEY`; for the keys it creates the fake
DC accepts only the server salt of the key exchange and answers another salt with `bad_server_salt`, as a server does)
ends with `baseline: 25 passed, 0 failed; patch: 38 passed, 0 failed` and `ALL OK (patched TDLib)`; the continuation
test of td-patch 0008 (and of the main session `#0` of td-patches 0003 and 0008) ends with `baseline: 122 passed, 0
failed; today: 14 passed, 0 failed; continuation: 181 passed, 0 failed` and `ALL OK` (below); `selftest: ALL OK (0 failed)`;
the dry run prints `dryrun: PASS ...` lines, `dryrun: 0 failed checks` and `RESULT: PASS`, with lines like

```
handover 1: T1 -> T2, cut 0.106 s (network off 0.000, quiet 0.101, retirement 0.000, barrier 0.002, copy 0.001, 14608 bytes)
dryrun: PASS  a failed pointer write cancels the handover; A stays active
dryrun: PASS  T1: every query after the cut is wrapped (1/1)
dryrun: PASS  while T5 drains with 3 main sessions, T6 runs 1 (A + B = 4 <= Neff 4)
dryrun: PASS  T6 grew to Neff - 1 = 3 main sessions after its predecessor closed: 3
dryrun: PASS  when the requests completed, the instance runs 1 main session
dryrun: PASS  the bot kept working during the key step: 2 of 2 probes answered, slowest 0.045514 s
dryrun: PASS  T8 prepared the successor key in 0.069984 s; xsuccessor_key_ready = true came after the setOption answer
dryrun: PASS  T9 logged "Loaded successor tmp_auth_key 15705729288466153799"
dryrun: PASS  T9 made no key exchange: no key created after the cut
dryrun: PASS  a preparation whose bind isn't answered is cancelled after 1.004385 s
dryrun: PASS  T11 loaded no key and created and bound its own (fallback)
```

In 3 dry runs on 2026-12-09 (GCC 13.3, Release, 4 cores, the merge of the server branch at 29e2b8f with this
directory) the successor connected 0.049-0.050 s after the cut with the prepared key and 0.119-0.151 s with its own
key, and A prepared the key in 0.084-0.116 s (the `successor key <k>:` lines of the dry run's summary); these are
local CPU times, not the network times of a live run. Its main sessions are named `#0`-`#2` (the fake count 4 of
0006), so the successor's own key in the fallback comes from session `#0` and is counted.

The dry run sets `XTEST_RSA_PUBLIC_KEY` itself, with a key it generates; the live modes refuse to run while the
variable is set, so that a live run uses only Telegram's keys.

### Continuation test (`continuation_test.cpp`)

The test of td-patch 0008, which continues the main sessions of a closed instance in the next instance of the bot in
the process: what Telegram holds for a main session of the retired instance is reachable only in that session
(https://core.telegram.org/mtproto/description, "Session"). Its fake DC runs the MTProto session layer
of a server (`FakeDc::set_session_layer` of `fake_dc.h`; without it the fake DC of the other tests is unchanged): per
pair (key, session_id) a server `seq_no` and an outbox of content-related messages until `msgs_ack`, a queue for
messages to a session without a connection, the re-send of the outbox with the original `msg_id`s on the next
connection of the session, `new_session_created` for an unknown or forgotten session, `bad_msg_notification` 16, 32,
34 and 35 for a client's bad `msg_id` or `seq_no`, `msgs_state_info` for `msgs_state_req` (only a query, which the fake DC
read, is "received"; one, whose connection closed before, is "not received", also when a later query came first on the
next connection, so that TDLib sends it again, as with a server; until 2026-12-27 it was "received" then, and TDLib
waited for its answer forever), and a record of
two live connections of one session (the `AUTH_KEY_DUPLICATED` case, a failure of any test). `getDifference` is answered from a log of new messages, whose omit
mode passes the PTS of a message without returning it, as Telegram's answers sometimes do.

Every scenario runs its own fake bot with its own permanent key, and the instances set `xcontinue_main_sessions`
before `setTdlibParameters`, as the server does. `[baseline]` checks hold with and without the option, `[today]` checks
without it, `[continue]` checks with it.

* C0 checks the session layer with a raw MTProto client without TDLib, with a positive control of the record of two
  live connections.
* C1, a hot handover with the option. Before it the model is checked against real TDLib: a callback query and a
  message queued for an offline session reach A once, when it reconnects the same session. A prepares the key of B in
  its session S_s, which it hands over; B's main session continues S_s (C4): the callback query Q4, which the fake DC
  queued for S_s before B started, is re-sent and dropped by TDLib, because a bot ignores the updates received during
  its first `getDifference` after its start, but Q4b, pushed later, reaches B. A receives a callback query Q0 and a
  message M0 and goes offline before it acknowledges them (C3); Q2, a callback query Q2s in a container with `seq` 1,
  M2 (omitted by `getDifference`) and M3 are queued for S_2, Q7 and M7 for S_0. A closes and hands over S_1 and S_2,
  but not S_0, because B's main session #0 runs; B's `auth.dropTempAuthKeys` keeps K_1 and K_2 before B uses them and
  drops K_0 (C6). B grows and continues S_1 with the key K_1, which it takes instead of another key K_1x of its copy
  of the database and with which it sends `initConnection` again (C8), and S_2: no `new_session_created`, no
  `bad_msg_notification`, B's first `msg_id` above A's last one, which ran 20 s ahead of the clock of the server, and
  its `seq_no` at least A's (C2). Q2, M2 and M3 reach B once, Q0 again (the repeat, which the server must remove), M0
  once, M7 through the `getDifference` after the first continued session; Q2s and Q7 are lost (documented limits).
  The level-1 lines of A's and B's main sessions at their close carry their counters.
* C7, the same without the option: today's behaviour: B opens new `session_id`s, which get `new_session_created`;
  Q2, M2 and Q4b are lost, and B's `auth.dropTempAuthKeys` doesn't keep K_1 and K_2.
* C5, the server forgot S_1 before B grows: "created anew", and `getDifference` returns the message queued for it;
  C9, a strict server answers every message of S_2 with `bad_msg_notification` 32: "Give up" after 3 refused
  messages, then a new `session_id`, which works.
* C9b, a strict server answers the continued S_2 at once with `bad_msg_notification` 17: the session fails, and its
  replacement opens a new `session_id`, because the table gives a session to one Session only: the records of S_1 and
  S_2 are erased, when B continues them.
* C13, the fake DC answers queries of A, which it held, after A's close with 300 KiB each, queued for S_1 and S_2: B
  continues them, acknowledges the answers and keeps the sessions, without `Too many dropped packets` and "Give up".
* C14-C17 (`closed_connections.h`), what makes a continued session be given up: 10 closed connections of healthy
  sessions with updates and answers between them and 3 more in the old instance during the next handover (C14), 5
  connections of every session at once, on which nothing is received (C15), a strict server, which refuses every message
  of a session at once or after its first answer, alone or with pongs and updates between the refusals (C16), and every
  sequence of the events of a session up to the length 4, `--closed-length=<n>` for another one (C17). Only C16 and the
  refusals of C17 give a session up.
* W23 (report RC2, P6 and 4.12 p. 3): A releases S_0 at the cut and closes; the test moves the clock of the table by
  11 s (`test_shift_handed_over_clock` of `0090`; an event, not a wait, since the review of round 3, F1), past the
  former limit of 10 s of the table, while another bot hands over sessions and syncs its keys, the code which
  dropped old sessions before; B continues S_0 without a new key, and its `auth.dropTempAuthKeys` keeps K_0, K_1 and
  K_2; B closes before it grows, as a failed new instance, and B', the second attempt, continues S_0 from B and, when it
  grows, S_1 and S_2 from A (W23b). Level 2: an update, which can't be parsed, is counted in the line about its
  session, which TDLib closes then.
* R0 (report RC2, step 2): A's main session `#0` at the cut. W11: with a query in flight on each of S_0-S_2 (the fake DC
  holds the answers), `xfirst_main_session` sends no new query to S_0, and `xfirst_main_session_idle` comes only after
  the query on S_0 is answered. W22: with the hold point of `0090-test-only-hold-hooks.patch` the release isn't
  answered before S_0 is published; then it is answered after `Hand over session_id S_0 ..., released by the running
  instance`, and B's `#0` continues S_0 with A's key: no `Generate new session_id`, no new key, and what the fake DC
  queued for S_0 after the release reaches B once, M43 too, whose PTS A's `getDifference` passed (W2), while the repeat
  of Q41, which A received, is dropped (P1). W25: a resize of A and a change of `use_pfs` (test-only `xtest_session_count`
  1) in the overlap never open `#0` of A again, and B's S_0 is intact.
* R8 (W8): a cancel during the release (held by the hold point) opens no new `#0`, until S_0 is published; then A's new
  `#0` continues S_0; a cancel after the release: A's new `#0` continues S_0 and receives what was queued for it.
* R3 (report RC2, step 3): the relay of pushes of td-patch 0008. W1: A holds M62 in a gap, and the fake DC holds the
  `getDifference`, which would fill it: `xrelay_updates` isn't answered (a `getOption` barrier), until the gap is filled
  and A delivered M61 and M62, the clean point; the relay markers come through the `SessionMultiProxy` objects of the
  main DC. M60, handled before the relay, is never copied. W14: M63, pushed before the cut, and M65, pushed after the
  commit, while B doesn't exist yet, are kept in the journal; B, started with the same `xupdate_relay_id`, takes them at
  its start (`take 2 copies`) and delivers each once; M66, pushed to A after the subscription, reaches B at once. K2: Q67,
  pushed to B's continued S_0, reaches B once, and the journal counts B's own copy too. B stops the relay after the close
  of A and grows.
* R9 (report RC2, 4.8 rows 5 and 6): B continues S_0, receives M71 and Q72 there and is closed before it is
  authorized; A is closed before the second attempt B' starts: B kept its update state at the cut state (B' logs the
  same PTS), the journal is kept after the close of A, and B' takes B's own copies and delivers M71 and Q72 once; at
  `xsuccessor_authorized` B' saves its state and stops its journal.
* R9b (4.8 row 7): B and B' fail after each received a callback query on S_0; A takes over their 2 copies
  (`xrelay_updates=false`) and delivers both queries once; a second request takes nothing.
* R9c and R9d (4.8 row 6, review finding E2): A is closed first, then B fails before its authorization, after it
  received a message and a callback query on S_0. R9c: B wasn't told `xsuccessor_last_attempt`, as when it fails before
  the server handled the close of A, so the journal is kept at its failure, and B', which gets the option at its start
  like a second attempt of the server, takes B's copies, delivers both once and erases the journal at its failure. R9d:
  B gets the option after the close of A, as from the server's `on_predecessor_closed`, and erases the journal at its
  failure.
* R10 (hold point H2, I4 (a), 4.12 p. 2): M80, which A parsed before the relay, is held between Td and UpdatesManager,
  and the relay markers behind it, so `xrelay_updates` isn't answered until it is passed on and handled; a check of the
  clean point isn't answered, while a `getDifference` after `updatesTooLong` runs (the strict clean point).
* R11 (I6, P8): B continues S_0 and stops the relay; then a PTS gap makes a `getDifference`, which gives the limit seq 1.
  Q94 in a container with the seq 1, which a `getDifference` passed, is processed, and so is Q92 in sequence; Q93 and
  Q95, whose containers have a seq received before, are dropped. Then B is in normal work: Q97, whose seq 4 the next
  `getDifference` passed, is above the limit and is dropped as by vanilla TDLib.
* R12 (I6, P8, B1 of the final verification, F4 of the review of round 3): A closes, and B grows from one main session to
  three at once: S_1 and S_2 are continued, and every `getDifference` of B is forced by one of the continuations, none is
  repeated (the order of the continuations and the `getDifference` forced by S_1 varies and is printed); Q1200, routed in
  a container with the next seq to S_1 and to S_2, reaches the bot once. R12b, the order of B1 by facts: B grows to two
  main sessions (the test-only `xtest_session_count`), the fake DC holds the `getDifference` forced by S_1, B grows to
  three and continues S_2, and only then the `getDifference` is answered: it can't give the limit, and B runs no other
  one, so only the identity of the container, its seq, drops the second copy of the query (TM56). R12c: S_2 is continued
  after the `getDifference` forced by S_1 ended and forces one of its own.
* R13 (N1 of the final verification): A excludes and releases S_0; `updatesTooLong` on S_1 starts a `getDifference` of
  A, which the fake DC holds; the cancel: A's new `#0` takes back S_0, while it runs. After the answer A runs no extra
  `getDifference`, and Q1300, sent in a container with the next seq to A's own S_1, reaches the bot once; Q1301 with the
  seq after it is the fact, that A handled S_1 so far. Then A's next `getDifference` is held, Q1302 is sent to S_1
  meanwhile, and the answer has its seq: the query reaches the bot once too, although S_1 continues nothing (TM57).
* R14 (td-patch 0008, 2026-12-27): updates, which are too old for the session: A received a message, a callback query and
  a chosen inline result in S_1, their acknowledgements were lost, and 2100 newer updates came. The server sends the
  three again on the next connection: they are acknowledged at once, skipped and logged with the type, the time and the
  PTS, but without the content and the user; on the connection after it they don't come again. The same three, one, which
  was never delivered, and new updates in one container, in one of gzipped messages and in a gzipped one: every new one is
  delivered once. 600 old updates at once: one `msgs_ack`, at most 20 lines, all of them in the line about the close. A
  packet, whose own `msg_id` is old, still fails the session, and a repeated one is ignored; an old update still fails a
  session of an instance without `xcontinue_main_sessions` (also of a user) and a session for files.
* C10, B grows while A is alive and offline: A hands over nothing, and A reconnects its sessions; C10b, A closes with
  its network on, and B grows as soon as A handed over S_1. In every scenario no session has two live connections at
  once.
* C11, the session preparing the key of B fails after the bind (`bad_msg_notification` 17): it isn't handed over, and
  B opens a new `session_id` on the key.
* C12, two bots in one process with the same names of sessions are closed and started again: each continues its own
  sessions only.

The wire level of report RC2, 6.6 (`handover/all_orders.h`, run by `continuation-test` with the other scenarios, or
alone with `--only=orders` or `--only=W1,W12,...`): the scenarios W1-W40 (and W1b, W1c, W3b, W11b, W18b, W23b, W26b, W31b, W32b, W32c, W35b, W35c, W36b, W36c, W36d, W37b, W37c, W38b, W38c, W40b), each
played in every order of its held events. The hold points of `0090-test-only-hold-hooks.patch` keep an event of TDLib, as if it were
still in flight, until the test releases it: H1a and H1b, a push in a Session before and after its publication in the
relay; H2, the path from Td to UpdatesManager (an option); H3s and H3r, the send of a relay marker by the proxy of the
main sessions and its arrival in Td; H4, the release of `#0` (an option); H5, the subscription of the next instance;
H6 and H8, the creation of a main Session (`#0`, `#1..#18`), which continues the session handed over with its name; H8w,
the registration of a key with `TempAuthKeyWatchdog`; H7td and H7s, `td_api::close` in Td and the close of a main
Session, which keeps its connection meanwhile. The fake DC holds H9 itself: the answers of `getDifference`, the
acknowledgements of the client (`FakeDc::hold_acks`) and the re-send of an outbox on a new connection
(`FakeDc::hold_resends`). A scenario is a list of steps (a held event or an action of the test: a push, a start, a
close, an option) with the steps before it in every order; the driver plays every order, which they allow, by running
the scenario again with every prefix of choices (a stateless search on the real code, each run with its own bot and
fake DC). Before a choice it waits until every held event, whose causes ran, was reached (`Test hold #<id> at ...` or
the fake DC holds it), and after a step for its fact (`Test hold #<id> resumed`, the result of a `getDifference` was
handled, a line or an answer of the instance); a timeout only fails the run. The oracle of every order: every update
reaches the bot exactly once by its identity (no instance delivers it twice, at least one does), counted after every
instance closed; an update without an identity at most as the documented residue (W19: three deliveries, RESTARTS.md).
The hooks hold only events, whose order the code doesn't fix, so no explored order is impossible in production (P14):
a push before its Session parses it, a marker on its way, the creation of a Session, a registration with the watchdog,
a close request; the next instance is authorized (`xsuccessor_authorized`) after its subscription, as the server does,
and in W26b at every point of its steps (the server authorizes it, when its Client is ready, which can come before or
after any of them). The orders explored (2026-12-22): W1 8, W1b 8, W1c 3, W2 12, W3 4, W3b 3, W4 10, W5 4, W6 2, W7 15,
W8 3, W9 7, W10 12, W11 3, W11b 2, W12 12, W13 10, W14 10, W15 40, W16 5, W17 8, W18 12, W18b 18, W19 6, W20 3, W21 12,
W22 12, W23 8, W23b 6, W24 15, W25 6, W26 3, W26b 5, W27 2, W28 2, W29 1, W30 2, W31 3, W31b 3, W32 2, W32b 6, W32c 3, W33 6, W34 6; on
2026-12-23 W35 6, W35b 6, W35c 6, W36 12, W36b 5, W36c 6, W36d 6, W37 1, W37b 1, W37c 1, W38 24, W38b 24,
W38c 6, W39 3; on 2026-12-27 W40 42, W40b 42: 514 runs (the whole `continuation-test` with them in about 12 minutes; an order, in which a closing Session acknowledges a push only after `ACK_DELAY`, waits for it). The pushes, which only the relay brings to
the next instance, are omitted by the `getDifference` of the fake DC, so the relay is needed for them. Every scenario has a
mutation of TDLib, which it kills (VERIFICATION.md, "The wire level of hot handovers: a killing mutation per scenario",
lists which scenario kills which and in how many orders): TM1, TM4-TM8, TM10-TM24, TM34, TM40-TM49, TM50,
TM51, TM52c, TM53, TM54, TM54b, TM55, TM56-TM60, TM66-TM77, TM79, TM80-TM83, TM85 and TM93-TM95. Under ThreadSanitizer every scenario passes; its reports (4 to 8 in a run of all scenarios) are two data races
of vanilla TDLib at the close of an instance, which neither td-patches nor hooks touch, and which are harmless by
the code (round 3 of the final verification; `handover-test` checks these facts of the sources, so that an update of
TDLib, which changes one of them, fails it, and the source mutations SM1-SM6 are killed):
(a) `Td::clear` resets the `TempAuthKeyWatchdog` of `Global`, while a Session of the same instance, whose start was
queued on a thread of the network before `NetQueryDispatcher::stop` (a `SessionProxy::start_up` or a query, which
opens a session), reads it in its constructor to register its key. It is reachable in production with and without
the td-patches (any close of an instance shortly after a session was opened, for example a failed next instance), but
the identifier of an actor is two aligned words, of which the reader gets each old or new; a message to an actor,
which doesn't live anymore or is being closed, is dropped by the generation of its slot (`ActorId::get_actor_info`),
whose memory `ObjectPool` frees only in its destructor at the end of the process, and the watchdog sends no
`auth.dropTempAuthKeys` after the close flag, which `Td::close_impl` sets before `Td::clear`: the registration of a
key of a closing instance is lost or reaches a watchdog, which does nothing anymore; no use after free, no crash.
(b) `Td::close_impl` writes `close_flag_` (1 to 4), while `Td::send_update` reads it on the thread of a Session
for the server time update (`OptionManager::on_update_server_time_difference`, which vanilla TDLib calls from any
thread): the update is dropped only for 5, which `Td::on_closed` sets only after every reference to Td was released,
and every Session keeps one through `AuthDataShared` (the guard of `NetQueryDispatcher`), so every value, which the
Session can read, gives the same result, and the Td and its `OptionManager` live while the Session calls them; the
server's `TdCallback::check_context` on the same path writes its `last_context_` from both threads, which at worst
registers a context for the CPU metrics twice, which `Client::on_tdlib_context` ignores. W12 found that the clean point wasn't checked again, when a repair of
td-patch 0005 (a `getDifference` of one PTS) filled the gap and the held updates were applied
(`process_all_pending_pts_updates`): in 3 of 12 orders `xrelay_updates` was never answered; td-patch 0008 now checks it
there. Since the clean point waits for a running repair, and its end checks it (2026-12-23), the line matters only for a
gap, which the answer to an own query fills, so W39 kills `TM34-no_check_after_repair`, which restores the code before,
instead of W12. W23b makes the window of
TM18 controllable: the registrations of the continued keys K_1 and K_2 are held (H8w), and
after each release the watchdog syncs; while a registration is held, the table of the live Sessions keeps the key
in the except list of `auth.dropTempAuthKeys` (`TM18-live_keys_not_kept`; until v10.3.6 the record of the continued
session kept it, `TM18-entry_dropped_at_continue`).

W35-W37 (2026-12-23) show the defect of v10.3.6 and its fix: the keys, which go out of use. The fake DC follows the
rules of the real server (`Server::real_key_rules`): a bound temporary key lives with its session, whether a client reads
it or not, until an `auth.dropTempAuthKeys` without the key arrives; an update can be assigned to the session of any
living key; `getDifference` passes an update assigned to the session of a living key without returning it, and never
returns an update up to the PTS, from which an earlier `getDifference` of any instance started; the repair of one PTS
returns the first update after it with its own PTS, also one assigned to the session of a living key, as in the
production log (929 answers with an incoming message and the requested PTS in the 13 windows after a renewal, 5 with a
later PTS). So an update assigned to the old session is before a gap of one PTS, which a repair fills, and two more are
before a gap of two, which only `getDifference` can fill. The renewal of a key,
which TDLib makes once in 23-24 hours, is an event of the test (`test_renew_tmp_auth_key` of `0090`), and the key
exchange with the fake DC is real. W35: B, a normal instance after a handover, renews the key of its continued `S_1`; the
request `auth.dropTempAuthKeys` on its way, the answer of the `getDifference`, which the new session forces, and a
message with a callback query for the old session, followed by a message on `S_2`, come in every order; the lines of the
log are those of the production bot in their order. W35b: the same with a session, which continues nothing, as in TDLib
without td-patch 0008; W35c: with the continued `#0`. W36: the key of `S_1` of A is renewed at any point between the start of
the relay and A's close, W36b: that of `S_0` before its release, W36c: that of the continued `S_0` of B before or after A's
close and B's growth, W36d: the same, and the first request after the bind of the new key fails. W37: B may open one main
session less than A had, so `S_2` is never continued; W37b: A cancels the preparation of a key for a next instance
(td-patch 0004); W37c: as W37, but `xkeep_temp_auth_keys` of B is reset only after the watchdog postponed the request,
which followed the last registration of a key, and the poll of the option is off (`xtest_no_key_poll` of `0090`), so only
the reset itself can cause the request. An update assigned to the old session before the first request after the end of the use of its key is lost in every
TDLib, if it is a callback query or a `getDifference` passed it; the runs print these cases ("the window of vanilla
TDLib"), and W35b shows the same ones without a continued session.

W38, W38b, W38c and W39 (2026-12-23) are about the repair of a gap of one PTS (`updates.getDifference` with `pts_limit` 1).
The fake DC answers it as the Telegram server does: with the first update after the requested PTS, which it didn't hand
over yet, and with the PTS of this update in the state; `Server::new_message_for_repair` makes a message, which only the
answer to the next repair has. A and B hold M382 after a gap of one PTS and repair it. W38: the only copy of the message
of the missing PTS, whose identifier is greater than 382; W38b: the only copy of a message after 382, while a
`getDifference` returns the missing one; the answers to the repairs and to the `getDifference`s of both instances come in
every order, and the test closes A as soon as it reaches the clean point, which therefore waits for its repair. W38c: the
answers to the repairs come first, and the message is pushed too. W39: the answer to a query of A itself
(`messages.sendMessage`) fills a gap of two PTS, which TDLib doesn't repair, while the gate waits for the clean point.

W40 and W40b (2026-12-27) are about old updates, which the server sends again: a message, a callback query and a chosen
inline result, which A received in S_1 (W40) or in its `#0` (W40b) before 2100 newer updates. The re-send of the outbox
comes in every phase of a whole handover (before the relay, in its overlap, on the connection opened at the cut, on the
one of B, after the close of A), and new updates of the same key come before or after it, in all 42 orders. The new ones
go to the session, which the server chooses (`FakeDc::push_update`): of the sessions of a key the one, whose last query
outside of `invokeWithoutUpdates` came last, whether a client reads it or not. This rule of the production logs is new
in the fake DC. A push of the older scenarios names its session; a run with a probe in `push_to_session` shows, that it
is the one, which the rule chooses, or the only one of its key, in all of them but C7, which pushes one update to the
session of the closed A, and W31b, which pushes to a new session of B before its first query; both are the subject of
their scenario. So the rule changes none of the older scenarios and none of their mutations. It changed the day run and the fake DC of `test/restart/`, which chose the session with the last client message or the
newest connection, that is, the one, which a retired instance opens instead of a failed one: that hid the defect of
v10.3.8.

Round 3 of the final verification added three checks. W26b: the next instance B isn't authorized at once, so it
requests every `getDifference` from the QTS of the cut state; the bot-stopped update QTS 52 comes to its `S_0` in a QTS
gap, its held `getDifference` brings QTS 51 and 52, and M263 after a PTS gap of two (a gap of one would be repaired by
td-patch 0005 without a `getDifference`) makes the next `getDifference`, which brings 51 and 52 again; the server
authorizes B in every order of these steps. B delivers each update once, because it skips the updates with QTS, which
it applied (`Skip 2 updates with QTS up to 52, which the instance applied before, from getDifference #4 with QTS 50`
in the 2 orders, in which the authorization comes after the request of the next `getDifference`, also while it is
held); `TM40-applied_difference_qts_updates_not_skipped` restores the code before: B delivers both twice in these 2
of 5 orders. W29: the journal of the relay of A keeps at most 1 byte (the test-only option
`xtest_relay_journal_bytes` of `0090`), so it is empty at the release of `#0` and doesn't keep the copy of M290, which A
receives after the cut before B exists: the check of A before its close (`xrelay_updates` again) fails with the error
409 before B starts and after B subscribed, and is answered at the clean point after B was authorized; M290 is
delivered once (`TM41-retired_closed_with_broken_journal` and `TM42-broken_journal_ends_at_subscription` are killed).
W30 (review of round 3, L1): A knows the channel with C3000; after the cut C3001 is never pushed, and C3002 comes
to B's `S_0` in a channel gap, so that B gets both by its `getChannelDifference`, and B fails, unauthorized; the second
attempt B' opens the same database, as the server creates it, takes B's copy of C3002 from the journal and gets C3001
by its own `getChannelDifference`, because B kept PTS of the channel and the date at the cut state (td-patch 0008);
B' requests its first `getDifference` with the date of the cut state. `TM54-successor_saves_channel_pts` (B saves PTS
of the channel, the code before: C3001 is lost) and `TM54b-successor_saves_date` are killed in 2 of 2 orders. The
fake DC holds the `getChannelDifference` of B', and the server authorizes B' before or after its answer. What B' kept
until then is saved by the authorization, which a cold start C on the database of B' shows after every instance was
closed: it delivers neither C3001 nor C3002 again (`TM67-kept_channel_pts_not_saved`: C gets both again, when the
answer came before the authorization, 1 of 2; after it B' saves PTS at once), and its first `getDifference` has the
date, which B' received (`TM68-kept_date_not_saved`, 2 of 2).
W33 and W34 cover two lines of I6 (td-patch 0008), which no scenario needed before (the final verification of
2026-12-22). W33: in the overlap Q1333, a callback query in the container with seq 3, comes to B's `S_0` before the
container with seq 2, so B holds it in a gap of seq and requests `getDifference`, whose answer has seq 3 and returns no
callback query: B processes the held container, whose seq the answer passed, and the first copy of Q1332, the container
with seq 2, which A's `S_1` and B's `S_0` parse before or after the answer (6 orders). `TM66-pending_container_dropped`
(the branch of I6 in `process_pending_seq_updates` is removed, as in vanilla TDLib) loses Q1333 in 6 of 6. W34: the
record of `S_0` expired before B was created, so B's `#0` continues nothing and creates a new key and a new session;
Q1340 is sent only to it in a container with seq 2, which its Session parses before or after the answer of B's first
`getDifference`, which passed this seq, and before or after A is closed and the relay stops (6 orders).
`TM69-successor_start_no_scope` (`start_successor_update_relay` doesn't open the scope of I6) loses Q1340 in 6 of 6.
W20 asserts the removal of the pending update of the channel after `CHANNEL_PRIVATE` by the warning of td-patch 0008
(`Drop postponed update <id> with PTS 13 of server message 2002 in chat <chat>, which the bot can't access`), which the
log has at the default verbosity; vanilla TDLib removes it too, but logs it only at verbosity 3
(`TM43-inaccessible_channel_update_applied_again` lets vanilla TDLib handle it again: killed in 3 of 3 orders).

Round 3 of the final verification gave every scenario a mutation of the mechanism, which it covers, and made the
events, which report 6.6 lists, held events. The server closes an instance with `td_api::close`, which Td holds (H7td),
so that the close is an event in the order of W3, W3b, W4, W10 and W26; the acknowledgement of a push by the old
instance is an event (H9, W3b, W4: a Session acknowledges a push with its next packet or after `ACK_DELAY`, 30 seconds
of `td/mtproto/SessionConnection.h`, so these steps have a safety net of 60 seconds, and S_1 of A is held open by H7s
until its acknowledgement arrived, because a closing Session may never send it). New and changed scenarios: W1c, a push
on its way from the Session to UpdatesManager (H2), while the relay starts and its marker is sent (H3s): the clean
point comes only after the push (TM22, 2 of 3 orders); W3b, a push, which A's S_1 parses after Td of A handled the
close, acknowledged before the session closes, so only the copy covers it (`TM44-relay_skips_closing`: no copy after the
close flag); W4, the acknowledgement of a push held in a gap and the omitted message (TM20, 10 of 10); W5, the PTS of
M50 is taken before B starts, so that B's forced `getDifference` starts after it, and the re-sends are held (TM8, the
former rule "PTS up to the start of getDifference", 4 of 4); W8, the release of `#0` held (H4) and the cancel before or
after it (`TM17-hold_ignored`: A's new `#0` was created before the held release went on; `TM46-released_not_taken_back`);
W10, the gate asks A for the clean point again while its gap is open and closes it by its lifetime (H7td): the answer
comes only after the gap was filled (TM21, `TM47-clean_ignores_gap`); W11 sends 6 new queries after the exclusion, so
that a mutation, which sends to `#0` again, sends one of them there (TM11, 3 of 3); W11b, queries, which `#0` didn't send
yet, because A is offline, at the exclusion (TM19, 1 of 2); W15 pushes callback queries, which `getDifference` never
returns (`TM48-one_relay_for_all_bots`, 40 of 40); W16 (`TM49-refused_session_kept`: bad_msg 17 doesn't fail the
continued session); W17 waits, until no `getDifference` of B runs, before B grows (`TM50-created_anew_no_get_difference`,
6 of 8: neither the updatesTooLong of new_session_created nor the one forced after the continuation of a session of a
closed instance; TM50a, without only the first, survives, because the second covers it); W19 authorizes B in every
order of the two pushes (`TM51-own_copies_returned`: B gets its own copies back, 3 of 6); W23 moves the clock of the
table of handed over sessions past the former limit of 10 seconds (`test_shift_handed_over_clock` of `0090`) before
another bot syncs its keys (TM15, 5 of 8); W26 (`TM52c-difference_from_next_qts`, 3 of 3: in W26 vanilla TDLib drops the
postponed copy of QTS 52 at the empty answer of a `getDifference`, which the fake DC computed before QTS 51 and 52
existed, and fills the QTS gap by its next `getDifference`, so `TM52-applied_qts_update_again` and
`TM52b-qts_update_applied_twice` can't be reached there); W27 (`TM53-no_cold_start_rule`, 1 of 2). The mutations are
written by `mkmut.py` of the verification (`TMxx` patches against the harness td with `0090`) and run by `tdmut.sh`, as
before. W13 and W10 at the level of the server are not played in every order: the hold points are armed by the C++ test
in its own process, and the end-to-end test drives a server process, whose TDLib it can't hold; the guard removes the
second delivery whichever instance delivers first (`handover-test`, `test_dedup`: "in the other order"), and
`continuation_test.py lifetime` closes A by its lifetime (the option `retired_lifetime_seconds`, a hook) while its
`getDifference` is held, the order, in which only the copy covers the message; the other order (the gap filled before
the lifetime) is the normal close of `kinds`.

**The day run** (`handover/day_run.h`, 2026-12-23): `continuation-test <work dir> <telegram_api.tl> <mtproto_api.tl>
--day-seeds=<seed>[,<seed>...] [--day-hours=26]` runs a bot for more than a day of the clock of TDLib, so that every main
session renews its temporary key, with random updates, messages of the bot, lost connections, forgotten sessions and six
hot handovers, before and during which the server sends old updates again (`--day-old-share=<0-1>` sets their part
instead of the seed). The other scenarios of `continuation-test` aren't run then, because the day run moves the clock of the
process (`td::Time::jump_in_future`, and the system clock by the `clock_gettime` of the program). A seed takes about 75
seconds, mostly waiting, and 120 MB, so a dozen of them can run at the same time on 4 cores. The seed decides everything,
which the test does, but not the interleaving of the threads of TDLib and of the fake DC. Every violation is printed with
its time; `<work dir>/day-<seed>.trace` has every event of the run (the updates with the key, to which the server assigned
them, what TDLib delivered, the keys, the requests, the phases of the handovers) with the time of the lines of
`<work dir>/tdlib.log`. The losses, which vanilla TDLib has too, are in the trace as `RESIDUE` and in the summary of the
seed. `test/run_all.sh` runs the seeds 1-4 at the same time. The rules of the server, the oracle, the results and the
deviations, which were found, are in [VERIFICATION.md](../VERIFICATION.md#a-day-of-a-bot). `xtest_log_sizes` of `0090` logs
the sizes of what the td-patches keep (`Test sizes: ...`).

Every check of the run must pass (`ALL OK`). `CONTINUATION_TEST_VERBOSITY=<n>` raises the verbosity of `tdlib.log` in
the work directory for debugging.

The same handover with the real server: `test/restart/continuation_test.py` runs `telegram-bot-api` with
`--tdlib-restart-hot-handover` against `restart-test-fake-dc --handover`, the fake DC of `fake_dc.h` with the session
layer, which serves both instances of the bot and creates the key of the new instance with the test RSA key, so both
need TDLib with `0007` and are built in the build directory of the harness (`bot-api/` in it), where `CMakeLists.txt`
of `handover/` includes the server. `getUpdates` must return every pushed update exactly once by its identity
(report RC2, 6.7): messages of the private chat, supergroups and channels, edits of messages, which the new instance
never saw, callback queries, chosen inline results and poll states, pushed at every boundary of the phases, which the
fake DC holds by facts (a held `getDifference`, a push to a session without a connection, a held request, also in the
main session `#0`, for which the old instance waits, while updates are delivered); queries,
which the old instance queued, but didn't acknowledge, are dropped by the continued sessions by their `msg_id`; a
message pushed twice to the old instance and once to the new one is delivered once. More scenarios: the lifetime close
of an old instance with a held message, the cancel of the wait and of the cut, a refused relay, two failures of the
new instance, the rule S of a cold start, `getUpdates`, a webhook, its changes, `close` and a shutdown during the wait
for `#0`, random requests of a poller (`CONTINUATION_TEST_SEED`), the answers of TDLib to 13 kinds of requests between
the cut and the commit or a cancel (`cut_answers`, `cut_answers_cancel`: the preloaded library `restart-test-hold-read`
holds the thread, which read them), and sent messages in every phase, whose queries Telegram answers with an error,
although it created the messages (`sends`) (`python3 test/restart/continuation_test.py <dir> <scenario>`). With
`--without-continuation` (the test hook `disable_session_continuation`) only the first scenario runs: the old instance
is closed with its network on, as before the release, and nothing is pushed to its sessions after its close:

```
cmake --build <harness build dir> --target telegram-bot-api restart-test-fake-dc restart-test-hold-read
python3 test/restart/continuation_test.py <harness build dir>/bot-api
python3 test/restart/continuation_test.py <harness build dir>/bot-api --without-continuation
```

`test/run_all.sh <build dir> <harness build dir>` builds these targets and `wire-test`, `continuation-test` and
`successor-key-test` in the harness build, runs these three and both commands with `--fail-if-skipped`, so a build
without `0007` fails instead of being skipped. `test/mutations/mutations.py <build dir> <harness build dir>` uses both
builds to take the fixes back one by one ([VERIFICATION.md](../VERIFICATION.md#mutations)); the whole server under
random load, `test/restart/world.py`, needs only the usual build. The image of `handover/Dockerfile`
doesn't contain the server, so `handover/run_tests.sh offline` doesn't run it; with the build directory of the server
(without `0007`) the test reports that it was skipped.

## Stage 0

Production bot, from the logs of the running server (zero risk; the server must run with verbosity 2 or more):

```
docker logs <server container> 2>&1 | grep -E 'session_count|for (main )?DC|tmp_auth_key' | tail -20
```

`[session_count:N]` with `N >= 2` means the server allows N parallel main sessions; `Generate new session_id ... for temp
auth key ... for main DC2` and `Loaded tmp_auth_key` mean that PFS is on, which TDLib enables for bots only if
`session_count > 1`.

Bot under test:

```
hh stage0 --observe=60
```

On the first run the harness logs in as T (a new authorization of T, stored in `/srv/handover-data/bot-0`).
Expected output (values are examples):

```
stage 0: session_count=4 (use_pfs=false), main session starts=4, with temporary keys=4, warnings=1
...
posts sent by the poster: 12, received: 12
criteria:
  PASS  no AUTH_KEY_*, logout or session error
  PASS  G0: the server allows at least 2 main sessions (session_count = 4)
  PASS  the bot under test receives the poster's channel posts
RESULT: PASS
```

**Gate G0**: `session_count >= 2` for T and for the production bot. It gates the modes of this harness: for a bot with
`session_count` 0 or 1 the harness refuses them unless `--ignore-session-limit=1` (`HH_IGNORE_SESSION_LIMIT=1` of
`run_tests.sh`) makes G0 a warning. The server with `--tdlib-restart-hot-handover` hands such a bot over anyway, with
2 main sessions on its permanent key during the overlap, one more than Telegram allows (the owner's decision of
2026-12-12, deviation V16 of `docs/hot-handover/README.md`; RESTARTS.md, "When it applies"; step
`server-hot-1-session`), so for the production bot G0 tells whether its handovers take that risk.

## Stage 1

### E1: two instances at once

```
hh overlap --duration=600
```

then, if it passes, a soak of 24 hours in which both instances also upload a 5 MB document every 10 minutes, so that
the file sessions of both instances run at the same time too (the documentation exempts only file sessions on media
DCs, while TDLib also uploads to the main DC): `hh overlap --duration=86400 --upload-every=600`.

Expected:

```
guard: session_count=4, main sessions=1 (with temporary keys 1), session_count warnings=0
phase overlap: posts 120, lost 0; first received by: A=61 B=59; pushed to: A=61 B=59; second receipt after ...
requests of A: 300, latency p50 0.05 s, p99 0.2 s
criteria:
  PASS  no AUTH_KEY_*, logout or session error during the overlap
  PASS  both instances stayed authorized
  PASS  every post was received by at least one instance (lost: 0)
  PASS  no request failed (0)
```

Pass: all criteria. The distribution of first receipts shows how the server routes pushes between the two sessions
(the documentation says "each update will be delivered via only one of the currently active sessions, chosen
randomly"); each instance gets the other's updates later through its own gap filling.

### E4 and E4c: subscription of connections

```
hh subscribe --phase=60 --offline=8
```

Follow the `NOW:` lines: press the buttons `b1`, `b2`, `b3` that T sends you, as asked (b3 while A is offline).
Expected in the summary:

* phase `both-subscribed`: posts are pushed to both A and B;
* phase `a-wrapped`: either `E4: after invokeWithoutUpdates and a reconnection A receives no pushes: the subscription is
  per connection` (the design's cut order) or `E4: A still receives N of M posts by push: the subscription is per
  session` (correct, but slower: the latency fallback of the design); the buttons pressed in this phase should be
  received by B only;
* phase `a-offline` (E4c): which instance received the posts sent while A was offline and when; if A receives them
  right after its reconnection, pushes queued for a session are delivered to its unsubscribed reconnection (the gate
  of the design handles them); if button b3 is received by nobody, an unsequenced update was lost and the
  make-before-break order of the design is needed.

**Gate G1**: E1 passes (and the soak), E4 decides the cut order and confirms the latency.

### E2/E3: hot handovers

```
hh handover --count=10 --interval=60 --drain-timeout=300 --inflight=url    # or --inflight=upload
```

Every 5th handover (`--manual-every`) T sends you a button `b<k>` 8 s before the cut; when the harness prints
`NOW: send m<k> to the bot, press b<k>, then block and unblock the bot`, send the text `m<k>` to T, press the button,
then block T and unblock it in the chat menu (this makes two `my_chat_member` updates, which have a QTS, like
`chat_member`, reactions and poll answers). Each handover is cut as in the design (all steps within `--cut-timeout`,
2 s): A goes offline; waits 0.1 s after the network-off answer and after its last update; sets `xkeep_temp_auth_keys`
and `xinvoke_without_updates` (TDLib saves the delayed PTS and QTS at once and stops saving them; updates A delivers
after this answer are after the cut); makes its binlog consistent (`setDatabaseEncryptionKey("")`); the binlog is
copied to the other slot (the copy is redone once if the file changed during it); the pointer `bot-db` is written,
which is the commit: any failure before it cancels the handover and clears the two options in A, nothing after it
does. Then A goes online, B starts on the copy with one main session, and the bot's requests made during the cut are
held and then sent to B. Around each cut the harness sends a request every 50 ms (`getMe`, and `getCommands` 4 times
per second, which needs the main session of the instance; bots may not call the `testNetwork` of earlier versions:
`400 BOT_METHOD_INVALID`). Every instance first loads the owner's chat and the channel with `getChat`, as the server
does for chats it doesn't know, and its requests to them wait for that. A finishes its in-flight requests (the
in-flight video or document started 2 s before the cut) and is closed; then B lets its watchdog drop A's temporary
key. `--successor-delay=S` starts B S seconds after the commit:
the updates of the QTS sequence, which A's gate drops, must still arrive through B's catch-up (run it once with
`--successor-delay=2`; the pause criteria don't apply then). The harness models the delivery of the server: A's gate
drops only the updates of the QTS sequence (chat member updates and the like), and messages of all chats, which both
instances handle after the cut, are delivered once by a dedup set (RESTARTS.md, Hot handover, Drain).

Expected per handover:

```
handover 3: T3 -> T4, cut 0.13 s (network off 0.001, quiet 0.101, retirement 0.001, barrier 0.01, copy 0.01, 2000000 bytes); T4 authorized after 0.005 s, connected after 0.4 s; T3 closed 42 s after the cut
in-flight v3 (url) in T3: sent after 45 s, after the cut, channel copies seen by the poster: 1
```

and the criteria:

| Criterion | Pass |
|---|---|
| every post exactly once | no lost and no duplicated post, after the gate of the retired instance and the dedup set of messages; posts are compared by message identifier, and only the poster's posts of this run count (a post of an earlier run with the same `#n` is ignored and counted in the summary) |
| posts in order | no inversions of message identifiers |
| every manual message and button exactly once | each `m<k>`, `b<k>` and chat member update once |
| every prompted manual action was received | every prompted `m<k>` and `b<k>` was received by some instance; if you didn't make one, rerun `analyze <events> --unconfirmed-ok=1` |
| every handover has at least 3 posts and 10 requests around it | otherwise the pause criteria prove nothing |
| every instance set its x-options | all `setOption` of the x-options succeeded |
| every in-flight request completed once | each `v<k>` sent by the retired instance, and exactly one copy in the channel |
| no request failed | 0 failed requests and `getChat` calls; `USER_IS_BLOCKED` while you keep the bot blocked after a prompt (from the `NOW:` line until 5 s after your last block or unblock) is counted apart and isn't a failure |
| update pause <= 1.0 s | the slowest post around a handover minus the baseline median, each measured from the poster's `sendMessage` answer: in `docs/hot-handover/evidence/live-2026-12-07` (`events-handover-*.jsonl`, `p_send` against the first `upd`) T received each post 0.00-0.11 s before that answer (once 0.29 s after), even when the answer took 2-7 s, so the cloud Bot API creates the post just before it answers; no posts around handovers fail it; not checked in a control run (`--sessions=reserve1 --successor-key=off`) |
| request pause <= 1.0 s | the slowest request made around a handover minus the baseline median (no requests fail it); not checked in a control run (`--sessions=reserve1 --successor-key=off`, see "Successor key"); a cap1 run, whose key is off by default, is checked |
| all handovers switched | as many as `--count`, none cancelled |
| no AUTH_KEY_*, logout, session or catch-up error | 0 such TDLib lines; catch-up errors are a getDifference after `differenceTooLong` or `updatePtsChanged`, and `PTS changes from`/`PTS decreases from`, which skip updates |
| retired instances closed before the drain timeout | none closed at the timeout |

`RESULT: PASS` means all of them. Send back the summary, the events file and the TDLib log of each run.

### In-flight requests

`--inflight=upload` sends a new random 20 MB document (`--upload-mb`) through the old instance before each cut.
`--inflight=url` sends a video by `HARNESS_INFLIGHT_URL`; the harness appends `?k=<k>&r=<random>` so that Telegram
downloads it every time. To make the download take 20-60 s, serve a video slowly from a host reachable from the
Internet. The URL must use a host name on port 80: Telegram didn't download a URL with an IP address and gave up
after about 15 s, while `http://<ip>.nip.io/...` (a public DNS name that resolves to the IP address in it) on port 80
worked (`docs/hot-handover/evidence/live-2026-12-07`). So serve on port 80, or forward port 80 of the public host to
the port of the server:

```
sudo python3 handover/slow_http.py /path/to/video.mp4 80 100000   # 100 kB/s
# HARNESS_INFLIGHT_URL=http://203.0.113.10.nip.io/video.mp4 for the public address 203.0.113.10
```

`handover/run_tests.sh check` warns about a URL with an IP address or another port.

## Reserve-1 tests (td-patch 0003)

With `--sessions=reserve1` every instance runs `max(Neff - 1, 1)` main sessions instead of one
(`xreserved_main_session_count = 1`), and a successor starts with one (`xsingle_main_session`). When its predecessor
has closed, the successor clears `xsingle_main_session` and grows to `Neff - 1` sessions, keeping its session and its
requests in flight, and then clears `xkeep_temp_auth_keys`. So A and B together never run more than Neff main sessions,
and between handovers the bot has Neff - 1 of them. The default `--sessions=cap1` is the behavior of the design (one
main session per instance).

The test bots have `session_count = 0` (the server allows one main session), so `Neff - 1` would be 1.
`--fake-session-count=N` sets `xtest_session_count = N` (test-only patch 0006) on every instance: TDLib acts as if
the server allowed N main sessions (main session count, Perfect Forward Secrecy, file session counts and the
numbering of main sessions, so that their temporary keys are saved as in production). The bot then
opens up to N main sessions on a server that allows fewer, which is a stronger test of the limit than
`--ignore-session-limit=1` alone: the documented result is `AUTH_KEY_DUPLICATED`, which invalidates the key and
aborts the run. The harness refuses `--fake-session-count` without `--ignore-session-limit=1` and when N doesn't
exceed the server's value, and every live mode refuses to run with `TDLIB_TEST_SESSION_COUNT` in its environment
(that variable is for the server-test image; `run_tests.sh check` refuses it in the environment file). Test bots
only.

The runner passes `--sessions=reserve1 --fake-session-count=${HH_FAKE_SESSION_COUNT:-4} --ignore-session-limit=1`:

```
handover/run_tests.sh overlap-reserve     # E1 with A at N-1 and B at 1 for 10 min; then A closes and B grows to N-1
handover/run_tests.sh handover-reserve    # E2 as handover-upload, with N-1 sessions per instance and the successor key
handover/run_tests.sh handover-reserve-control  # 5 handovers as handover-reserve with --successor-key=off
handover/run_tests.sh resize              # one instance: N-1 -> 1 -> N-1, twice, with requests in flight
```

In `overlap-reserve` the harness closes A itself before B grows; that closing isn't a lost authorization.

Expected, in addition to the criteria of the base modes (N = 4):

```
guard: session_count=0 (fake 4), policy reserve1, expected main sessions 3, main sessions=3 (with temporary keys 3), session_count warnings=1
main sessions T1 -> T2: max A+B 4 (bound 4, reserve1, Neff 4); T2 started with 1; T2 grew to Neff-1 = 3 0.004 s after T1 closed
  PASS  A+B never ran more main sessions than the policy allows (max 4, 0 of 10 overlaps over the bound)
  PASS  every successor started with 1 main session (0 of 10 didn't)
  PASS  every reserve1 successor grew to Neff-1 after its predecessor closed (10 of 10)
```

and for `resize`:

```
resize 1: shrink of T1 from 3 to 1 main sessions (xreserved_main_session_count = 3): 1 after 31.2 s; sessions started 0 (expected 0)
resize 2: grow of T1 from 1 to 3 main sessions (xreserved_main_session_count = 1): 3 after 0.01 s; sessions started 2 (expected 2)
  PASS  the number of main sessions after each step equals the policy (0 of 4 didn't)
  PASS  a shrink starts no session and a grow starts only the added ones (0 steps didn't)
  PASS  every in-flight request completed once (4, 0 bad)
  PASS  no request failed (0)
  PASS  no AUTH_KEY_*, logout, session or catch-up error (0)
```

Main sessions are named `#<i>` and save their temporary keys whenever the server allows more than one of them
(`session_count`, here the fake count of 0006), also while an instance runs fewer (td-patch 0003). A successor's
only main session `#0` doesn't load the key saved under its name, which its predecessor still uses, and saves the
prepared key of td-patch 0004 under that name instead (or the key it creates itself, if the preparation failed), so
the next start of the bot loads a key that the server knows. A saved key that the server no longer knows (for
example after a run of an older harness, or a database restored from an earlier run) still makes TDLib log
`Invalidate tmp_key` and create a new key, as after any restart; before the guard has passed (no second instance runs
yet) this line is only a note (`replaced a saved temporary key that the server no longer knows`); later it fails the
run as before.

A shrink takes as long as the longest request in flight in a closing session: the in-flight request (a sendVideo by
URL with `HARNESS_INFLIGHT_URL`, else an upload, whose main-session part comes at its end) lands in a random session,
so the time to settle shows whether a busy session was drained. The main sessions are counted from TDLib's log lines
`Generate new session_id ... for main DC<d>` and `Close idle session <i>` (td-patch 0003); the summary shows them over
time for every instance. The session `#successor` of the key step (below) isn't counted among them.

### Successor key (td-patch 0004)

With Perfect Forward Secrecy, which the server requires for parallel sessions, the only main session of a successor
created and bound its own temporary key after the cut: about 1.6 s for the key, so requests paused for 2.2-2.8 s per
handover in the live runs of 2026-12-07, against 0.5-0.8 s without PFS (`docs/hot-handover/evidence/live-2026-12-07`,
"Pause of requests"). td-patch 0004 lets the old instance prepare that key before the cut, as the server does
before it pauses the bot:

1. Every instance sets `xprepare_successor_key` and `xsuccessor_key_ready` to empty at its start, with the other
   x-options, because they persist in the database and the copy carries the predecessor's values.
2. Before the cut sequence of a reserve1 handover (`--successor-key=on`, the default with `--sessions=reserve1`) A
   sets `xprepare_successor_key = true`. TDLib of A opens a separate session `#successor` of the main DC, which gets no
   queries, creates a temporary key, binds it and closes; A keeps serving the bot on its Neff - 1 sessions meanwhile,
   so A with the preparing session runs Neff main sessions at most. TDLib saves the key in the binlog and sets
   `xsuccessor_key_ready = true` (it sets it to false, before the setOption answer, at every change of
   `xprepare_successor_key`, so only a true that arrives after that answer counts).
3. The harness waits for that true for up to `--successor-key-timeout` seconds (10), then cuts. On a timeout or a
   setOption error it resets `xprepare_successor_key` (TDLib erases the key, and A's watchdog drops it) and cuts anyway:
   B creates its own key, as before (the fallback). A cut that is cancelled after a ready key resets it too.
4. The copy of the database carries the key and its server salts; B, which starts with `xsingle_main_session`, loads
   them for its only main session `#0` (`Loaded successor tmp_auth_key <id>: OK, server salts: <n>` in the TDLib
   log), erases them from the binlog, saves the key under the name of `#0` for later starts and connects without a key
   exchange, without a bind and without a `bad_server_salt` round trip. Its sessions don't load the keys saved under
   their own names while `xsingle_main_session` is set, because A uses them.

The probes run from 1 s before the key step until 2 s after the cut, so the key step is measured too. The summary
shows for every handover the key time, the key that A saved and B loaded, the keys that B's only main session created
itself, B's connection after the cut and the slowest request around the cut:

```
successor key 3: T3 prepared it in 1.712 s (setOption answered after 0.001 s), saved key 1234567890123456789; T4 loaded it, created 0 key(s) of its own; T4 connected 0.412 s after the cut; slowest request around the cut 0.623 s (0.351 s above the baseline median)
successor key: on; 10 of 10 key steps prepared the key, time p50 1.7 s, max 2.1 s; 0 key(s) created by successors; successors connected after the cut p50 0.41 s, max 0.62 s; slowest request around a cut p50 0.3 s, max 0.45 s above the baseline median
  PASS  every handover prepared the successor key before its cut (10 of 10; time p50 1.7 s, max 2.1 s)
  PASS  every successor loaded the key of its predecessor and created none of its own (10 of 10)
  PASS  the bot kept working during the key steps (420 requests, slowest 0.4 s, 0.13 s above the baseline median)
  PASS  request pause <= 1.0 s (0.45 s above the baseline median)
```

(values are examples). The pass criterion of the key is the request pause of at most 1.0 s above the baseline
median, which the base criteria check. `handover-reserve-control` runs the same handovers with `--successor-key=off`:
every successor creates its own key, and the summary reports the pauses for comparison instead of checking them
(`control run (--successor-key=off): update pause ... and request pause ...`); expected about 2.2-2.8 s.

Live checks that only a real server can answer: the server accepts a key bound by a session that closed and then
used by a new session of another process; it doesn't count the closed preparing session (an `AUTH_KEY_*` line still
aborts the run); it accepts the saved salt of the key in B's new session, as TDLib assumes when it gives the salts of
a key to every new session with the key (TDLib bc9c263: `Session.cpp:253-259`, `SessionProxy.cpp:247`), so that B
connects about one round trip earlier than with td-patch 0004 before the salts were saved (`handover-reserve` of
2026-12-10: B connected 0.64-1.13 s after the cut, p50 0.76 s, at a round trip of about 0.21-0.24 s).

## Server-level acceptance test

The harness tests the TDLib patches without the server. `server_test.py` tests the server itself: the patched Bot API
server of the branch under test runs with `--tdlib-restart-hot-handover` (`server-cold` without it) in a container, and the test uses the bot
under test T only through the server's HTTP API, triggers graceful restarts through the statistics port and checks
every hot handover by the server's log, its metrics and what T receives and answers (Stage 3 plan, section 11). It
needs Python 3 with its standard library only and runs on the host, next to Docker.

### The test image

A test bot has no `tmp_sessions` (`session_count` 0 in stage 0), so the server hands it over without temporary keys and
skips the key step (RESTARTS.md, "When it applies"; `server-hot-1-session` tests that). To test the key step and the
temporary keys, `server-test.Dockerfile` builds the image of
the repository's `Dockerfile` with `0006-test-only-fake-session-count.patch` of this directory copied into
`td-patches/` inside the image (the repository's `Dockerfile` and `td-patches/` aren't changed). With the environment
variable `TDLIB_TEST_SESSION_COUNT=n` TDLib then treats the server's `tmp_sessions` as `max(tmp_sessions, n)`: the
option `session_count` itself is n, so the server's key step, TDLib's main sessions and PFS all see n, and the warning
`TDLIB_TEST_SESSION_COUNT=<n>: acting as if the server allowed <n> main sessions` is logged once. Without the variable
the image behaves as the production one. **The image is for tests only: never deploy it.** The bot then opens more
main sessions than its server allows, so use test bots only; their keys may be invalidated (an `AUTH_KEY_` line aborts
the run). Build it from a checkout of the branch under test, which has the server's hot handover (`td-patches/0003`
and `0004` and `--tdlib-restart-hot-handover`); the build stops without them.

```
handover/run_tests.sh server-build [jobs]   # the image telegram-bot-api:hh-test, 15-60 min (HH_SERVER_IMAGE)
```

`server-build` refuses a checkout with uncommitted changes or untracked files (`git status`; the TDLib patches that
CMake applied to the submodule `td` don't count) and labels the image with the commit (`source_commit`), which every
summary prints in its first line (`image telegram-bot-api:hh-test built from commit <sha>`).

### Runs

The setup is that of the harness ("Preparation"): the same environment file, T, P, the channel C and your account U.
Nothing else may use T or call `getUpdates` of P while a run lasts; the runner's lock prevents two runs at once.

```
handover/run_tests.sh server-offline    # selftest and dry runs against a local mock: no tokens, no network, 5 min
handover/run_tests.sh server-handover   # A1: 50 hot handovers with the successor key, about 60 min
handover/run_tests.sh server-hot-1-session  # A8: 20 hot handovers of T with 1 main session, no key step, 25 min
handover/run_tests.sh server-control    # A2: 5 handovers without the successor key (the server's test hook)
handover/run_tests.sh server-cold       # A5: 3 restarts of the server without the option: usual restarts
handover/run_tests.sh collect           # adds the server-* run directories to the archive
```

A direct run takes the same safety checks as the runner: it requires `HARNESS_PRODUCTION_BOT_IDS` (`none` if there
are none) and refuses to start while a container of a server test (`hh-server-*`), of the test image or of the
harness image (`HH_IMAGE`) is running. `--server-env` refuses the secrets and the variables that change what is
tested or logged (`TELEGRAM_VERBOSITY`, `TELEGRAM_LOG`, `TELEGRAM_TDLIB_RESTART_HOT_HANDOVER`, `TELEGRAM_LOCAL`, the
directories and ports of the image and `TDLIB_TEST_SESSION_COUNT`). Run it directly, for example
`python3 handover/server_test.py run --env-file ~/handover-harness.env --out ~/handover-data --name server-handover
--expect=hot --count=50`; `python3 handover/server_test.py run --help` lists the options, and `HH_SERVER_TEST_ARGS`
passes more of them through the runner (for example `--http-port=28081 --stat-port=28082` if 18081 or 18082 is in
use). `server-all` runs the five steps in order and stops at the first failure. Every run, `server-cold` too, starts
with the pre-run check of private updates, whose `NOW:` line needs the manual actions (or hh-user), and ends with the
logOut of T ("Pre-run check and logOut" below); `--no-pre-check` skips the check when nobody acts on the `NOW:` lines,
and `--pre-check-timeout-seconds` (90) sets its wait.

| Step | Run of plan 11.7 | Server environment | Expected |
|---|---|---|---|
| `server-handover` | A1 polling soak (50 handovers; 200 for Stage 4 with `HH_SERVER_TEST_ARGS=--count=200`); plan 11.3 asks for the manual actions at every cut: `HH_SERVER_TEST_ARGS=--manual-every=1` (the default prompts at every 5th) | `TDLIB_TEST_SESSION_COUNT=4` (`HH_FAKE_SESSION_COUNT`) | every criterion below; a hot run of fewer than 50 handovers says so in the summary |
| `server-hot-1-session` | A8 (not in the plan): a bot with 1 main session (20), with the owner's acceptance of 2 main sessions during every handover (RESTARTS.md, "When it applies") | no `TDLIB_TEST_SESSION_COUNT` (`--fake-session-count=0`) | L8 `session_count is 0` (or `1`) at once after L0 and no L1 or L2, no `Change session_count` line after L4, no `TDLIB_TEST_SESSION_COUNT` warning, and every other criterion of `server-handover`, also the request and update pauses of at most 1.0 s; an `AUTH_KEY_` line aborts the run |
| `server-control` | A2 control without the key step (5) | also `TELEGRAM_BOT_API_TEST_HOOKS=successor_key_timeout_seconds=0` | L2 `disabled` at every handover and the routing line after every switch; the pauses are reported, not checked (2-2.8 s before the server sent requests to the old instance until the new one is connected) |
| `server-cold` | A5 usual restarts (3), without an in-flight request (`--inflight=none`): a usual restart waits for active requests, up to the drain timeout of 30 s (`Client.cpp:8816-8821`, `ClientParameters.h:130` of the server branch), so it would only move the cut | without `TELEGRAM_TDLIB_RESTART_HOT_HANDOVER` (with the option every restart is a hot handover) and without `TDLIB_TEST_SESSION_COUNT` | the cold line `Closed TDLib instance of bot <id> for restart in` at every restart, no L7, no L1-L8 and no routing line |

The control run uses the server's only switch for the key step, the test hook `successor_key_timeout_seconds=0` of
`TELEGRAM_BOT_API_TEST_HOOKS` (`telegram-bot-api/Handover.cpp:27-39`, VERIFICATION.md): the server skips the key step
and logs L2 with the reason `disabled` (`telegram-bot-api/Client.cpp:8725-8727` of the server branch at 29e2b8f). `docker/entrypoint.sh` doesn't turn
`TELEGRAM_BOT_API_*` or `TDLIB_*` variables into options, so both reach the server and TDLib as environment variables.
Runs A3 (webhook), A4 (kill -9), A6 (the production image without the flag) and A7 (many bots) of the plan aren't
automated yet.

### What a run does

1. It writes the server's variables into a temporary file of mode 600, starts the container with
   `docker run -d --env-file <file>` and deletes the file: `TELEGRAM_API_ID` and `TELEGRAM_API_HASH` from
   `HARNESS_API_ID` and `HARNESS_API_HASH`, `TELEGRAM_HTTP_STAT_TOKEN` generated for the run,
   `TELEGRAM_TDLIB_RESTART_HOT_HANDOVER=true`, `TELEGRAM_TDLIB_RESTART_COOLDOWN_SECONDS=10`, `TELEGRAM_VERBOSITY=2`
   (WARNING lines; the verbosity 3 and higher logs requests with secrets) and the variables of the step. The ports are
   published on 127.0.0.1 only (18081 for the Bot API, 18082 for the statistics port), and the data of the bot is in
   a new volume `hh-<run>-data`, which is removed at the end (`--keep-volume` keeps it): TDLib of a bot
   doesn't reload the config at a start while it is valid (up to 1 h, `TD:td/telegram/ConfigManager.cpp:870-878,
   1159-1165`), so only a new database gets `session_count` from `TDLIB_TEST_SESSION_COUNT`, or the server's value
   without it. T logs in again at every run, a new authorization of T, and logs out at its end (step 6). The token of
   T is only in the paths of the requests to the local server, never on a command line.
2. It follows `docker logs -f`, redacts every line (the tokens of T and P, `api_hash`, the statistics token and anything
   that looks like a bot token; the TDLib log prefix of the server's `Client` lines contains the token: the actor is
   named `Client/<token>`, `telegram-bot-api/ClientManager.cpp:199`, and its name is logged as `[!...]`,
   `TD:tdutils/td/utils/logging.cpp:120-123`) before it is written to `server.log`, and aborts the run at the first line
   with `AUTH_KEY_` or `Logging out` (exit code 3; also for such a line logged after the last restart or during the
   final snapshot of the metrics; the lines from the end-of-run logOut on, which logs `Logging out`, go to
   `server-logout.log` instead, where only lines that the logOut doesn't cause fail a criterion). TDLib writes every line of the levels ERROR, WARNING and INFO
   to stderr between color codes (`\x1b[1;33m` ... `\x1b[0m` for WARNING, `TD:tdutils/td/utils/logging.cpp:207-227`),
   so all lines of `docker logs` have them: `server.log` keeps them (`less -R` shows the colors), and the parser strips
   `\x1b\[[0-9;]*m` before it reads a line. A line about the bot without the TDLib prefix and its time fails the run.
3. It waits for `getMe` and, with the fake count, for the `TDLIB_TEST_SESSION_COUNT` warning. Then it synchronizes the
   start: the first `getUpdates` of T (`offset=-1`, which confirms the updates of earlier runs) and of P must have
   returned, and P posts `sync <i> <run tag>` to C every 2 s until T receives one (`--sync-timeout-seconds`, 120 s,
   else a setup error). After a new login TDLib gets the update state of the bot only when its main session is
   connected, with PFS after its temporary key is bound, and never delivers what was posted before: in both
   `server-control` runs of 2026-12-10 post #1, answered 1.66 s after `getMe`, while the main sessions of T bound their
   temporary keys 1.57-1.84 s after it, never arrived, and the first `getUpdates` had skipped nothing (the acceptance
   results of 2026-12-10, `events.jsonl` and `server.log`, not in the repository). Sync posts are neither posts of the
   run nor foreign; a post of the run that the first `getUpdates` skipped anyway is counted as foreign, not as lost.
   Then the pre-run check of private updates (k=0, not a handover): T sends U the button message `handover 0: when
   the harness says NOW, send m0, press b0, then block and unblock the bot`, and 8 s later (`--prompt-lead-seconds`,
   plus 0.3 s) the console prints `NOW: send m0 to the bot, press b0, then block and unblock the bot`: the texts and
   the button of a handover's prompt (step 4), so the same manual or automated (hh-user) actions work. T must receive
   `m0`, `b0` and the chat member updates of the block and the unblock within 90 s after that line
   (`--pre-check-timeout-seconds`), else the run stops with a setup error (exit code 2) before the first restart
   request ("Pre-run check and logOut" below); `--no-pre-check` skips it. Then it
   collects a baseline of 60 s (`--settle-seconds`): T long-polls `getUpdates`, probes once a second (`getMe`, `getChat`
   of C and of U) and sends a message to C every 10 s; a thread of its own sends `sendChatAction` to U (to C without U)
   one at a time, at most once a second from start to start, also around restarts, and after a `429` waits for its
   `retry after`; P posts `#<n> <run tag>` to C every 5 s through `api.telegram.org` and observes T's posts in C with
   its own `getUpdates`. The baseline median of the request latency comes from this mix: per 4 s 2 `getMe` and 2
   `getChat`, which the server answers itself, and 4 chat actions and 0.4 messages over the network, so it lies among
   the network requests (`server-handover` of 2026-12-10: medians 0.003 s for `getMe`, 0.004 s for `getChat`, 0.238 s
   for chat actions, 0.276 s for messages; baseline median 0.213 s); fewer chat actions would move it to the requests
   that the server answers itself and raise every request pause by about 0.2 s, so their rate stays.
4. For each restart k: at every 5th one T sends U the button message `handover k: when the harness says NOW, send mk,
   press bk, then block and unblock the bot` 8 s before; the in-flight request starts 3 s before (`sendVideo` by
   `HARNESS_INFLIGHT_URL` with a unique query, else `sendDocument` of a generated 45 MiB file: the server runs without
   `--local`, which allows uploads of up to 50 MB, https://core.telegram.org/bots/api#senddocument "Bots can currently
   send files of any type of up to 50 MB in size"); the probes `getMe` and `getChat` run every 50 ms from 3 s before
   the request until 3 s after the switch and 2 s after the routing line (the chat actions stay at one per second); P
   posts 0.5 s before the request and 0, 0.5 and 1.5 s after the server's decision line (L1, L2, L8, or the start of
   the pause of a usual restart). The request is
   `GET /?restart=<T id>` on the statistics port with `Authorization: Bearer`; 0.3 s later the console prints
   `NOW: send mk to the bot, press bk, then block and unblock the bot`, the harness's text, so the same manual or
   automated (hh-user) actions work. After the switch (L4) the server sends the bot's requests to the old instance until
   the new one is connected; right after the routing line (or the cold line; after 10 s without a routing line) T sends
   a message and a 256 KB document to C: the first requests of the new instance. The next restart is requested only
   after L5 (and L6) of the previous one, the old instance being closed, and at least 60 s (`--interval-seconds`) after
   it.
5. It polls `/metrics` (every 5 s, every 0.5 s around restarts) and the state on the statistics page (every 0.25 s
   around restarts); pages of the statistics port contain the tokens of bots, so only the parsed values are kept.
6. After a tail of 30 s it sends no new request of T and waits until the active ones have returned (up to
   `--poll-timeout-seconds` + 15 s), takes the final snapshot of the metrics, logs T out of the local server with
   `logOut` (below), stops the container (`docker stop -t 60`), removes it, analyses the run, checks every file of the
   run directory for the secrets and prints the summary.

### Pre-run check and logOut

Both were added after the two `server-control` runs on a VPS on 2026-12-11 (server at ed9bbbf) failed "every prompted
manual action was received (missing: m5, b5, block/unblock 5)" while T received every channel post. Two causes were
suspected then: authorizations of T piled up by the earlier runs, each of which had logged in with a new volume and
never logged out, or a bug of the control path, in which the new instance creates its own temporary key. **Neither
was the cause: the actions were made after the runs had ended.**

Times below are those of the VPS (UTC+2), which the run directories and `status.tsv` use; the owner's agent logged
Moscow time (UTC+3).

* **The actions were late.** The owner's agent read the output of the step through ssh, and its watcher started
  reading it only when the `ssh -f` call that started the step returned, at the end of the step. In both runs the test
  printed the `NOW:` line of k=5, the server stopped 38.0-38.2 s after that line, the watcher got the line 41.0-41.1 s
  after it, together with `RESULT: FAIL`, and `m5` was sent 41.4-41.5 s after it. Measured: `events.jsonl` (the event
  `prompt` with k=5) and `server.log` (`Stopping engine`) of `server-control-20261211-030358` and `-031606`, and the
  watcher's logs `console/hh-watch/server-control-remote-20261211-040355.log` and `-041604.log` (Moscow time), in
  `docs/hot-handover/evidence/live-2026-12-11-vps/`; the agent's clock was 0.1-0.4 s behind the VPS's (from the times
  of the actions it made in time).
* **The control path works.** With the watcher fixed (it starts reading before it starts the step), three
  `server-control` runs of the same server image passed on 2026-12-11 between 23:37 and 23:59: with the pre-run check,
  without it, and with the routing of requests to the old instance off (`successor_connect_timeout_seconds=0`); T
  received every private action of every prompt (`server-control-20261211-233748`, `-234612` and `-235253` in
  `docs/hot-handover/evidence/live-2026-12-12-vps/`). The two attempts before them, with the watcher
  not yet fixed, failed the pre-run check in the same way: `m0`, `b0`, the block and the unblock were missing, because
  the watcher got the `NOW:` line together with the setup error, about 95 s after it, after the server had stopped.
* **Piled-up authorizations explain no result.** The 50-restart `server-handover` run on the same VPS, made before the
  two control runs and after the four server-test runs of T on 2026-12-10 on another machine, which logged in with new
  volumes and never logged out, received every action of the 35 prompts that the agent acted on (handovers 16-50, 140
  updates; its watcher was attached to the running step from handover 16 on). The token of T was revoked before the
  passing control runs, so those runs alone don't test piled-up authorizations. Untested: whether a second
  authorization that is online at the same time (T logged in on the cloud Bot API or on another server) takes updates
  of T; the Bot API promises nothing then: "You must log out the bot before running it locally; otherwise, there is
  no guarantee that the bot will receive updates" (https://core.telegram.org/bots/api#logout).

Both stay: the pre-run check finds a missing or late actor, or a T that doesn't receive private updates, before the
first restart, and the logOut leaves no authorization of T behind.

* The pre-run check (step 3 above) runs the prompt of a handover with k=0 before the first restart. Its summary
  line is `start: pre-run check of private updates (k=0, not a handover): m0 +<s> s after NOW, b0 ..., block ...,
  unblock ...` (`MISSING` for an action that didn't arrive; `skipped (--no-pre-check)`). Its actions count in "every
  manual message, button and chat member update exactly once", not in "every prompted manual action was received",
  which covers the prompts of the handovers. The setup error says what was missing and what to do (below).
* The end-of-run logOut (step 6 above) ends the authorization of the run: `end: logOut of the bot under test through
  the local server: OK in <s> s` in the summary. A failed logOut is reported, never a failure of the run. It is
  skipped, and the summary says why, when T never logged in, after an abort for safety (the authorization is probably
  lost already), with `--keep-volume` (the kept database keeps the authorization valid: when the volume is no longer
  needed, call `logOut` through a server on it or revoke the token) and when a request of T is still active after the
  wait: a request after `logOut` would log T in again, since the server keeps the logged-out client of a bot authorized
  more than 30 min before for 1 s only (`telegram-bot-api/Client.cpp`, `Client::finish_closing`) and then creates a
  new one for the next request. TDLib and the server log `Logging out` at the logOut
  (`TD:td/telegram/AuthManager.cpp:948`, `telegram-bot-api/Client.cpp:10249`), so the server's lines from the logOut
  on, until `docker stop`, are in `server-logout.log` of the run directory. They don't abort the run; the lines
  that the logOut itself causes (`Logging out`, `Destroy auth key`, `AUTH_KEY_` errors of the closing sessions) are
  expected, and any other forbidden or unexpected line fails the criterion "no unexpected line during the end-of-run
  logOut and stop".
* When the pre-run check fails, or private updates (`m<k>`, `b<k>`, chat member updates) are missing while the channel
  posts arrive, check first that the actions were made in time: a late action looks exactly like a lost update, and
  neither the test nor the server can tell them apart. In time means within `--pre-check-timeout-seconds` (90 s) of
  the `NOW:` line for the pre-run check and before the end of the step for a handover, and in practice within 1-2 s:
  the `NOW:` lines are meant to be acted on at once. Compare the times of the actions in the actor's own log with the
  time of the `NOW:` line, the field `t` of the event `prompt` in `events.jsonl` (the console shows only seconds since
  the start). A plain sign of a late actor: it got the `NOW:` line together with `SETUP ERROR` or `RESULT:`. An agent
  that reads the output through ssh must start reading before it starts the step. Only if the actions were made in
  time, look for another program that uses T (another server, the cloud Bot API) and stop it; if you find none, revoke
  the token of T in @BotFather (`/revoke`), which should end every authorization of T, also one you didn't find (an
  estimate: Telegram doesn't document it), set the new one with
  `printf '%s\n' "$TOKEN" | handover/run_tests.sh set-secret HARNESS_BOT_TOKEN` (the value isn't shown) and run the
  step again.

### Log lines and pass criteria

The texts are those of RESTARTS.md, "Log messages" (`telegram-bot-api/Client.cpp`, `ClientManager.cpp` of the server
branch at 29e2b8f; the L2 reasons are `timeout`, `disabled` or the error of TDLib's answer to the trigger; the routing
line of the branch `stage3-v2-server` at f461a74, `telegram-bot-api/ClientManager.cpp:584`), matched for the label of T
(`<id>`, or `<id>_test` on the test DC):

| Id | Line |
|---|---|
| L0 | `Start graceful restart of TDLib instance of bot <id> with uptime <s> because of request` |
| L7 | `Restart TDLib instance of bot <id> without hot handover: <reason>`: the decision of a usual restart, which the server logged before every restart with the option became a hot handover; a run fails with it |
| L8 | `Skip temporary key for the next TDLib instance of bot <id>: session_count is <0\|1\|unknown>`: the bot has 1 main session and no temporary keys (`0` or `1`), or `session_count` wasn't known in 5 s (`unknown`), so the server skips the key step |
| L1 | `Prepared temporary key for the next TDLib instance of bot <id> in <s> seconds` |
| L2 | `Failed to prepare temporary key for the next TDLib instance of bot <id> in <s> seconds: <timeout\|disabled\|error>` |
| L3 | `Hand over bot <id> to a new TDLib instance: cut in <c> seconds, copied <b> bytes of the database` |
| L4 | `Handed over bot <id> to a new TDLib instance for restart in <s> seconds; have <n> delayed queries` |
| route | `Route requests of bot <id> to the new TDLib instance <s> seconds after the switch: <connected\|timeout>`: from the switch the server sends the held and new requests of the bot to the old instance, except `getUpdates`, `setWebhook`, `deleteWebhook`, `getWebhookInfo`, `close` and `logOut`, until the new one is connected or 5 s have passed (`RESTART_SUCCESSOR_CONNECT_TIMEOUT`); the old instance isn't closed before |
| L5 | `Close retired TDLib instance of bot <id> after <s> seconds[, because of the lifetime limit]: <d> updates dropped[ (<type> <count>, ...)], <f> forwarded, <k> duplicates skipped`; the old instance drops only updates of the QTS sequence, listed by type since the release, in which it handles messages of private chats and basic groups |
| L6 | `Previous TDLib instance of bot <id> was closed` |
| cold | `Closed TDLib instance of bot <id> for restart in <s> seconds; have <n> delayed queries` |
| sessions | `Change session_count from <a> to <b>` (td-patch 0003, `[!SessionMultiProxy:<dc>:main]`), `[session_count:<n>]` |
| cancel | `Cancel graceful restart of TDLib instance: <reason>`, `Failed to restart TDLib instance of bot <id>: <message> (reason <reason>)`, where `<reason>` is the label `reason` of `tgbotapi_bot_tdlib_failed_restarts_total` |
| unexpected | `Close the old TDLib instance of bot <id>, because the new one was closed` (the new instance was closed after it was authorized, so the server closes the old one, which then logs no L5; `ClientManager.cpp:1061`), `Failed to read the database slot of bot <id>: <error>` (`Client.cpp:9301`), `Create the new TDLib instance of bot <id> again` (the new instance failed to start; `ClientManager.cpp:1053`), `Restart of TDLib instance of bot <id> lasts for <s> seconds in state <state>` (`ClientManager.cpp:316`), `Failed to set an option of hot handovers: <error>` (`Client.cpp:9027`) |

The criteria (plan 11.6), each for every restart unless stated:

* every restart request was accepted and started (L0); the bot's `tgbotapi_bot_tdlib_restarts_total` grew by the
  number of restarts and `tgbotapi_tdlib_failed_restarts_total` is 0 for every `reason`; no cancelled or failed restart; no unexpected
  line (above); after `Close the old TDLib instance ...` the run stops at once instead of waiting for L5;
* `server-handover`: L1 with a key time of at most 5 s (an L2 is a failure unless it falls into a network outage of
  the test machine, which the summary lists: P got no HTTP answer), no L8; `server-control`: L2 `disabled`, no L1 and
  no L8; `server-hot-1-session` (`--expect=hot` with `--fake-session-count` 0 or 1): one L8 `session_count is 0` or `1`
  at most 1 s after L0, no L1 and no L2;
* `server-handover` and `server-hot-1-session`: one routing line after L4 and before L5 with `connected` and at most 5 s
  (`--max-route-seconds`): a `timeout` means that the new instance wasn't connected in 5 s; `server-control`: one
  routing line after L4 and before L5, its reason and time reported; `server-cold`: no routing line. The summary shows
  per handover when requests moved to the new instance, why, and how many probes were answered between the switch and
  the routing line, which the server sent to the old instance (a client can't see which instance answered), and over
  all handovers how many moved because the new instance was connected and the median and the largest time;
* `server-handover`, `server-hot-1-session` and `server-control`: no L7, L3 with `cut in` < 0.5 s, then L4; L5 without
  the lifetime limit, then L6; `server-handover` and `server-control`: after L6 exactly one
  `Change session_count from 1 to 3` (N - 1 with `HH_FAKE_SESSION_COUNT=N`) per DC and none between L4 and L6, and the
  `TDLIB_TEST_SESSION_COUNT` warning; `server-hot-1-session`: no `Change session_count` line after L4, because every
  instance keeps its 1 main session, and no `TDLIB_TEST_SESSION_COUNT` warning; `server-cold`: the cold line and no L7,
  no L1-L8 line and no `TDLIB_TEST_SESSION_COUNT` warning;
* every post of P exactly once and in order: the message identifiers of the first deliveries, taken in the order of
  their `update_id`, increase (all updates of one `getUpdates` answer have the same receive time); only posts of C
  count (message identifiers are per channel), posts of other runs are ignored, and a post whose `sendMessage` answer
  P didn't get is identified by its text `#<n> <tag>` and must not arrive twice; every `update_id` once and
  increasing; every manual message, button press and chat member update exactly once, and
  every prompted action received (missing ones fail the run: make the actions, or rerun `analyze`);
* one in-flight request per restart (unless `--inflight=none`), answered OK, with exactly one copy in C seen by P
  (`in-flight v<k> (...): sent after ... s, after the cut, channel copies seen by the poster: 1`); in `server-handover`
  and `server-control` it must also finish after the cut, otherwise it didn't test the in-flight path (use a slower
  URL or a bigger `--upload-mib`);
* every message and document that T sent to C (`load <n>`, `after <n>`, `f<k>`) and that was answered OK has exactly
  one copy in C seen by P (requests answered in the last 10 s aren't checked);
* no failed request, except `Forbidden: bot was blocked by the user` (USER_IS_BLOCKED) while U keeps T blocked after a
  prompt and 429 on chat actions right after a network outage. The one 429 of the live `server-handover` of
  2026-12-10 (`sendChatAction`, `retry after 2`) came 26 s after a restart, outside the probes every 50 ms, which never
  included chat actions: 2993 actions in 51 minutes, never less than 0.99 s apart, so it was most likely Telegram's
  flood limit at one chat action per second (an estimate), which the baseline needs (above); it still fails the run;
* `server-handover` and `server-hot-1-session`: request pause (the slowest probe that was active at any time from 1 s before the cut to 2 s
  after the routing line, or to 2 s after the cut without one: a single window, which holds the requests that the old
  instance answers until the routing line and the first requests of the new instance, minus the baseline median; a
  request delayed by the cut may be answered after that window; the summary shows the part after the routing line
  apart) and update pause (P's post to T's receipt, counted from P's `sendMessage` answer) of at most 1.0 s; reported,
  not checked, in `server-control` and `server-cold`; at least 3 posts and 10 probes around every cut (posts from 1 s
  before the cut, from 1 s before L0 for a cold restart, until 5 s after the cut; probes from 1 s before to 2 s after
  the cut);
* the first `getChat` of C and of U after every routing line (after the switch without one, and after a cold
  restart) and T's message to C sent right after that line succeeded without any `getChat` workaround by the client,
  and the first file operation of the new instance succeeded (its time is reported: the file session creates its own
  key once, about 1.6 s); the message and the file operation are those of their restart, by its number, not the first
  ones after the log time of the line: T sends them a few ms after it reads the line, and the container's clock may be
  ahead of the host's by more (the live `server-handover` of 2026-12-10, whose T sent the message right after L4: p50
  0.002 s from the log time of L4 to the message, and 3 of 50 messages started before it, by up to 0.056 s);
* no line with `AUTH_KEY_`, `Logging out`, `Destroy auth key`, `Invalidate main key`, `Truncate`, `CRC`,
  `from on updates_differenceTooLong`, `from updatePtsChanged`, `PTS changes from`, `PTS decreases from`,
  `Lost promise` or `Failed to initialize` until the end-of-run logOut;
* no message of private chats and basic groups was missing: `tgbotapi_missing_messages_total` didn't grow between the
  first and the last metrics of the run for any `phase` and `cause` (METRICS.md, "Missing messages"); the summary lists
  the missing ones by labels and the recovered ones; a missing message is counted 60 s after a later one, so the run
  lasts at least `--message-gap-wait-seconds` (62) after the last handover; a server, which doesn't export the metric,
  is reported, not failed;
* the detector of missing messages received the private messages of the run: `tgbotapi_checked_messages_total`, summed
  over its label `source`, grew between the first and the last metrics at least by the messages of U, which T received,
  and the prompts, which T sent, from 5 s after the first metrics to the last ones; otherwise the detector is blind, and
  0 missing messages mean nothing; the summary also lists the checked messages by `source` and
  `tgbotapi_repeated_messages_total` by `phase` (in the overlap mostly the copies of the second instance; in the normal
  phase messages, which TDLib gave twice to one instance), which aren't criteria;
* the clock of the container agrees with the host's within 0.25 s: the server logs `Graceful restart of TDLib
  instance of bot <id> was requested` while it handles a restart request, so its log time must lie between the
  host's times of sending the request and receiving the answer;
* the log of the server was followed to the end of the run (`docker logs -f` didn't stop early);
* no token of T or P, `api_hash` or statistics token in any file of the run directory.

The summary also reports per restart the key time, the cut, the delayed queries, the drain of the old instance (its
dropped, forwarded and duplicate updates), the pauses and the evidence, the non-200 answers of
`tgbotapi_bot_requests_total`, the peaks of `tgbotapi_bot_tdlib_restart_in_progress` and
`tgbotapi_bot_tdlib_restart_delayed_requests`, how often `tgbotapi_bot_instance_uptime_seconds` was reset, and the
states of the statistics page. Each run directory `<data>/<run>/` (`<run>` is `server-<step>-<time>`) holds
`events.jsonl`, `server.log` (redacted), `server-logout.log` (the server's lines from the end-of-run logOut on,
redacted, checked for unexpected lines) and `summary.txt`; `server_test.py analyze <run directory>` analyses it again.
The exit codes are those of the harness.

### Offline checks of the test

`server_test.py selftest` checks the analysis on synthetic runs (every criterion fails on its fault, among them two
posts inverted inside one `getUpdates` answer, probes delayed by the cut beyond its window, a slow first request after
the routing line, a slow request that the old instance answers between 2 s after the cut and a routing line 3.6 s
after the switch, a missing first message to C, a routing line with `timeout`, missing or after L5, and a routing line
in a cold run; a first message to C that starts before the log time of its routing line passes), the parser on
the real log formats of the server's tests, on the exact texts of its unexpected lines and on every line in the colors
of TDLib (a colored run is analysed as a plain one), the start (sync posts aren't posts of the run, a post skipped by
the first `getUpdates` is foreign), the chat actions (one at a time, one per second, a `429` delays the next one by
its `retry after`), the pre-run check (the prompt and the `NOW:` line of a handover with k=0; it passes with `m0`,
`b0`, the block and the unblock, and without them is a setup error that first says to check the time of the actions,
also in a whole
run against the mock whose T gets no private update: exit code 2, and T is logged out; its actions aren't those of a
handover), the missing messages (a clean run passes with 0, missing messages fail a hot and a cold run and are listed
by labels, a detector, which received no message, fails a hot and a cold run, one, which received less than the
private messages, fails, and a server without the metrics is reported, not failed), the end-of-run logOut (skipped
without a login, after an abort and with `--keep-volume`; once it is due, no request of T is sent or counted), the
redaction, the checks of the environment file and of `--server-env`, and the command line of `docker run` (no variable
on it).
`server_test.py dry` runs whole runs against a mock in the same process, which imitates the server's Bot API with
its restart states, the routing of requests to the old instance until the new one is connected, the statistics port
with restarts and metrics, among them the server totals of missing messages with 0 and the count of the private
messages, which the detector would receive, the log lines L0-L6 and L8 and the routing line in the colors of TDLib (L7
only in the
synthetic runs of `selftest`, which must fail with it), a new login, after which
TDLib delivers no post for 1.5 s, a flood limit of one chat action per second, the cloud Bot API of P and U's
actions after a prompt, also after that of the pre-run check, and `logOut` with the lines of TDLib and the server: a
hot run with the key step, a hot run of a bot with 1 main session (as `server-hot-1-session`), a control and a cold
run (the mock without the option, without an in-flight request, as `server-cold`) must pass, a duplicated (with
`--no-pre-check`) and a lost post, also with 1 main session, and a routing timeout must fail the run and an `AUTH_KEY_`
line must abort it; every
dry run also checks that P posted only after the sync, that the sync covered the 1.5 s of the new login, that no two
chat actions were less than 1 s apart, that the pre-run check passed before the first post of P and the first restart
request (or was skipped), that the last metrics came at least `--message-gap-wait-seconds` after the end of the last
handover, and that T was logged out after the end of the run with no request after it and the lines of the logOut only
in `server-logout.log` (an aborted run isn't logged out). `server_test.py mock` runs the mock alone,
for a docker stand-in in offline tests of the runner (`HH_CLOUD_API_URL=http://127.0.0.1:<port>` then points P to
it; no other address is accepted).

Assumptions: the container and the host share the clock (on Docker Desktop the VM's clock follows the host's, but it
can lag after the host sleeps), since the windows of the probes and posts are placed by the server's log times; the
run checks it at every restart request (above); T is logged out of the cloud Bot API
(Preparation); P can see T's posts in C with `getUpdates`, as in the harness's runs.

## Options

| Option | Default | Meaning |
|---|---|---|
| `--observe=S` | 0 | stage0: post and observe for S seconds |
| `--duration=S` | 120 | overlap: length of the overlap |
| `--phase=S` | 40 | subscribe: length of each phase |
| `--offline=S` | 8 | subscribe: how long A is offline in E4c |
| `--upload-every=S` | 0 | overlap, subscribe: both instances upload a document into C every S seconds |
| `--interval=S` | 60 | handover: minimum time between handovers (a handover also waits until the previous old instance closed); resize: between steps |
| `--drain-timeout=S` | 300 | handover: the longest life of a retired instance; resize: the longest wait for a step to settle |
| `--min-drain=S` | 2 | handover: the shortest life of a retired instance |
| `--inflight=url\|upload\|none` | url if `HARNESS_INFLIGHT_URL` is set, else upload | handover: the in-flight request |
| `--inflight-lead=S` | 2 | handover: how long before the cut it starts |
| `--upload-mb=N` | 20 (5 in overlap) | size of the uploaded documents |
| `--manual-every=N` | 5 | handover: manual message and button every N-th handover, 0 to disable |
| `--post-interval=S` | 5 | seconds between posts of P (plus 4 posts around each cut; at most 16 per minute) |
| `--load-interval=S` | 1 (2 in overlap) | chat actions of T to U |
| `--load-send-interval=S` | 10 | handover: messages of T to U (or to C without U) |
| `--warmup=S`, `--tail=S` | 20, 40 | handover: baseline before the first and wait after the last handover |
| `--td-verbosity=N` | 2 | verbosity of the TDLib log; 4 for details of E4, only with `--allow-verbose-log=1`. Requests to TDLib (with `api_hash` and the token) are never logged: the tag `td_requests` is disabled; the tag `get_difference` is logged at 2 |
| `--cut-timeout=S` | 2 | handover: the longest cut; a cut that isn't committed in time is cancelled |
| `--successor-delay=S` | 0 | handover: start B S seconds after the commit |
| `--unconfirmed-ok=1` | 0 | analyze: prompted manual actions that weren't made don't fail the run |
| `--ignore-session-limit=1` | 0 | overlap, subscribe, handover, resize: run two instances even if the server allows fewer than 2 main sessions for the bot (G0 becomes a warning), to find out whether the limit is enforced; test bots only: the documented result is `AUTH_KEY_DUPLICATED`, which still aborts the run. `run_tests.sh` passes it when `HH_IGNORE_SESSION_LIMIT=1` |
| `--sessions=cap1\|reserve1` | cap1 | overlap, subscribe, handover, resize (reserve1 only): the main session policy, see "Reserve-1 tests" |
| `--fake-session-count=N` | none | overlap, subscribe, handover, resize: act as if the server allowed N main sessions (2-100, `xtest_session_count` of the test-only patch 0006); only with `--ignore-session-limit=1` and N above the server's `session_count`; test bots only |
| `--grow-phase=S` | 30 | overlap, subscribe with reserve1: how long B runs after A closed and B grew |
| `--successor-key=on\|off` | on with reserve1, else off | handover: A prepares the temporary key of B's main session before each cut (td-patch 0004, see "Successor key"); off for a control run; on needs Neff >= 2 |
| `--successor-key-timeout=S` | 10 | handover: the longest wait for the successor key; then the preparation is cancelled and the cut runs anyway |
| `--count=N` | 10 (2 in resize) | handover: number of handovers; resize: number of shrink-and-grow cycles |
| `--summary=path` | `<data>/summary-<mode>-<time>.txt` | where the summary is written |

## Files in the data directory

* `events-<mode>-<time>.jsonl`: every event; `hh analyze /data/events-....jsonl` analyses it again.
* `summary-<mode>-<time>.txt`: the summary printed at the end.
* `tdlib-<mode>-<time>.log`: the TDLib log of all instances; each line has `[#<client>]`; it may contain message
  texts and identifiers, but no tokens are written by the harness.
* `bot-0/`, `bot-1/`: the two database slots of T; `bot-db`: the slot in use; `files/`: files of T.

## Exit codes

0: all criteria passed; 1: a criterion failed; 2: wrong usage; 3: aborted for safety.

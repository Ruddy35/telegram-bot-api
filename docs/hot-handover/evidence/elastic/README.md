# Elastic main sessions: can a running TDLib instance change its number of main sessions safely?

Research and offline experiments of a research agent, 2026-12-07, checked by the session that started it (code
claims of Q1 re-read, patch sizes, warnings and test totals re-measured). Everything ran offline against an
extended fake DC, with no token and no network. Tags: code = TDLib with td-patches 0001-0003 unless marked P4
(+0004) or P5 (+0005); measured = a file in `out/`; doc = official documentation quoted in
`../research/official-docs.md`; est. = estimate.

## Summary

- Today any runtime change of the number of main sessions closes **all** main sessions and executes every in-flight
  query twice on the server (code, measured).
- td-patch draft 0004 (+51/-12 in 4 files) makes shrink and grow graceful: in-flight queries finish in their own
  sessions with no resend and no duplicate (measured).
- Recommended variant: **reserve 1** ("N-1"): every instance runs N-1 main sessions; at a hot handover the successor
  B starts with 1 and grows to N-1 after the old instance A has closed, so A + B <= N at every moment. Production
  (N = 20) keeps 19 of 20 sessions instead of 1 of 20 with the cap of td-patch 0003.
- While A is alive, B must not reuse A's saved temporary keys: the cap-N/2 and fully elastic variants need draft
  0005 (+2/-1) as well.
- The test passes 64/64 in each of three modes: today's TDLib (0001-0003), with 0004, and with 0004+0005; all builds
  have 0 warnings; the wire test of 0003 still passes with 0004 (31/31 baseline, 16/16 patch).

## 1. Verdicts

1. **Runtime change today: destructive in both directions.** The server changes the count through `tmp_sessions`
   in `config` (ConfigManager.cpp:1219-1222). Any change closes all main sessions of every DC and opens new ones with
   new session_ids. Every in-flight query comes back with a resend error and is sent again in a new session, so the
   server runs it twice (code SessionMultiProxy.cpp:99, 118, 138; Session.cpp:504-528; NetQueryDispatcher.cpp:99-100).
   Methods with a `random_id` are deduplicated by the server (RANDOM_ID_DUPLICATE while the first call is still
   running); methods without one, such as edits or answerCallbackQuery, run twice (est.). Recreated sessions keep
   their saved temporary keys when the new count is above 1; at a count of 1 the session needs a new PFS handshake.
   On the main DC new sessions trigger getDifference (Session.cpp:704-714). The x-options of 0003 do nothing at
   runtime (F4 of the design confirmed).
2. **Distribution and `is_primary_`.** A query goes to the session with the fewest queries in flight, ties at
   random; chained queries (messages into one chat) are pinned to `session_rand % count`; queries without
   authorization go to session 0 (SessionMultiProxy.cpp:39-63). `is_primary_` is true for every session of the main
   proxy on every DC and false for file sessions (NetQueryDispatcher.cpp:251-262), so the `invokeWithoutUpdates`
   wrapper of 0003 covers **all N** main sessions of a retired instance (measured T1).
3. **Graceful shrink: 0004.** New queries go only to the first k sessions; sessions at index k and above keep their
   in-flight queries and close as soon as those finish. A change of use_pfs, or destroying the auth key, still
   recreates all sessions as before.
4. **Graceful grow: the same patch.** Existing sessions are untouched, new ones are appended, and a draining session
   that is needed again is taken back. The runtime trigger is a new x-option, `xreserved_main_session_count`: the
   instance uses `max(session_count - reserved, 1)` sessions. It and `xsingle_main_session` of 0003 both apply at
   runtime with 0004.
5. **Elastic handover: feasible, with a key constraint.** doc api/datacenter#parallel-sessions: with PFS "to create
   a new concurrent session clients **must** generate a new temporary auth key, not just change the session_id". B
   opens a copy of A's database, so a session `#i` that B opens while A is alive loads A's live key. 0005 makes new
   sessions create their own key while `xkeep_temp_auth_keys` is set.

## 2. Measured results

N = 4, every main session with a saved temporary key; "arrivals" are executions at the server.

| Experiment | Today | With 0004 |
|---|---|---|
| T2: server lowers 4->2, 8 in flight | 4 old sessions closed, 2 new; 8 of 8 resent, 16 arrivals; resends 0.96 s later (per-session connection throttle, ConnectionCreator.cpp:99-101) | 0 sessions created; 8 arrivals for 8, 0 resends; new queries only on slots 0/1; slots 2/3 close 1 ms after their last answer |
| T3: server raises 2->4, 4 in flight | 2 old closed, 4 new; 4 of 4 resent | both old session_ids kept, 2 added, 0 resends |
| T4: reserve 2 of 4, removed while slots 2/3 still drain | no effect | new queries on slots 0/1 only; draining sessions taken back, none created or closed; 16 of 16 once |
| T5: xsingle 4->1, then cleared | no effect | slot 0 keeps its key (no handshake); slots 1-3 close after their queries; grow adds 3 sessions with their saved keys; 20 of 20 once |
| T6: 8 chats, 4->1 while each chat's first message is in flight | no effect | 0 of 6 follow-up messages sent before their predecessor finished; 0.010 s CPU in 1 s (no busy loop); 16 sent, 0 failed, 16 arrivals |
| T1: `xinvoke_without_updates` with 4 sessions | 8 of 8 wrapped across all 4 sessions | same |

In every experiment every request got exactly one OK response (`out/elastic_test-today.out`,
`out/elastic_test-elastic.out`, `out/elastic_test-elastic-guard.out`).

**T7, handover simulation.** A has 8 requests in flight; the cut is the sequence of 0003 (xkeep, xinvoke, binlog
barrier and copy); B opens the copy; A's sessions finish 0.3 s apart. In all variants A's 8 requests reached the
server once and finished OK.

| Variant | Max A+B | B's mean sessions while A drains | Keys shared with a live session of A |
|---|---|---|---|
| cap 1 (0003 as designed) | 2 | 1 | 0 |
| half (reserve 2 on both) | 4 | 2 | 60 samples without 0005; 0 with it |
| A at N, B at 1, B grows after A closes | **5 = N+1** | 0.89 | 0 (B reaches 4 sessions 20 ms after A closes) |
| reserve 1 everywhere, B at 1, grows after A closes | 4 | 0.86 | 0 |
| elastic (A shrinks to 1 at the cut, B grows as A's sessions close) | 4 | 1.67 | 14 samples without 0005; 0 with it |

## 3. Prototype sizes (measured with `git apply --stat`)

| Patch | Lines | Contents |
|---|---|---|
| `patches/0004-elastic-main-sessions.patch` | +51/-12, 4 files | SessionMultiProxy.cpp +41/-11, .h +3, NetQueryDispatcher.cpp +4/-1, OptionManager.cpp +3 |
| `patches/0005-fresh-temp-keys-while-kept.patch` | +2/-1 | SessionProxy.cpp |
| `patches/variant-grow-only.diff` | +19/-4, 4 files | grow only; a shrink still recreates and resends (measured `out/elastic_test-grow-only.out`: its T2 fails as expected) |
| cap N/2 without runtime changes | about +5/-2 (est.) | the reserve option plus 0005 |
| elastic variant | 0004 + 0005 + about +10 (est., not prototyped) | a signal from A's TDLib with the number of its open sessions |

Both patches apply in order, with the reverse check of CMake passing, to a fresh copy of the 0003 tree
(`out/apply_check.out`).

## 4. Recommendation

**Reserve 1, with the full 0004** (not grow-only):

- every instance sets `xreserved_main_session_count = 1` from its start; B also starts with `xsingle_main_session`;
- when A closes, B clears xsingle (graceful grow), then clears xkeep, so its watchdog keeps the keys it took over;
- no feedback, no wait at the cut and no new handshakes: B reuses A's keys only after A is gone, as every TDLib
  restart does;
- Bot API changes on top of the 0003 design: about +5 lines (est.);
- the full 0004 also protects normal operation: without it a server-side change of `tmp_sessions` resends every
  in-flight query.

Throughput dip: B has 1 main session for up to A's longest in-flight request (60.9 s in production, F18 of the
design), then N-1.

Alternatives:

- **Cap 1** (0003 today): 1 of N sessions permanently.
- **Cap N/2**: N/2 permanently with no dip; needs 0005 and N/2 handshakes at B's start.
- **A at N plus B at 1 (N+1)**: the same code with reserve 0, but it breaks a documented MUST NOT ("must not open
  more concurrent sessions … than … tmp_sessions … otherwise the server will terminate all sessions an
  AUTH_KEY_DUPLICATED error, which will also invalidate the authorization key", doc api/datacenter#parallel-sessions);
  in this fork that means logout and deletion of the bot's data. Only if a live test on a test bot shows that the
  server tolerates N+1 for the length of a drain.
- **Elastic**: the only variant with N sessions in normal operation and A+B <= N. Needs 0005, the feedback signal,
  a handshake for every grown session and a wait at the cut whenever all of A's sessions are busy; a later step if
  the dip of reserve 1 proves too costly.

## 5. Open risks for live tests

1. Server tolerance of N+1 (test bots only).
2. Whether closed or draining sessions still count toward `tmp_sessions`; assumed safe because every cold restart
   does the same (est.). Soak with an abort on any `AUTH_KEY_*` line.
3. Unacknowledged pushes of a closing session: TDLib delays acknowledgements up to 30 s and closing a connection
   doesn't flush them (SessionConnection.h:129, SessionConnection.cpp:1159). Unsequenced updates (callback and
   inline queries) could be lost, or resent to another session and duplicated. The final close of A has the same
   exposure today. A fix (force the acknowledgement, then close) is not prototyped, about +5 lines (est.).
4. Handshake bursts with 0005 (cap N/2 and elastic): their time and failure rate.
5. Update subscription per connection (E4) remains the hard gate of the design.
6. Chained messages after a resize wait for their predecessor on the client rather than on the server: measure burst
   latency into one chat.

## 6. Method notes

- The fake DC can hold `help.getConfig`, so the test chooses when the server's `tmp_sessions` changes, which is the
  production trigger (code ConfigManager.cpp:1219-1222).
- Offline limitation: a single main session is named without `#0` and never loads a saved key (code
  SessionMultiProxy.cpp:144, 164; SessionProxy.cpp:130-142), and the fake DC can't create a new key because TDLib
  checks the server's RSA key, so "B at 1" and cap 1 are measured for session counts only.
- Q1 trace: the hook of `session_count` (OptionManager.cpp:738-739) calls `update_session_count`, which sends
  `update_options` to the main proxy of every DC (NetQueryDispatcher.cpp:302-315); any change sets `is_changed`
  (SessionMultiProxy.cpp:99); `init()` runs `sessions_.clear()` (:138), destroying all SessionProxy actors, and
  creates new ones (:139-167); `Session::close()` (Session.cpp:504-528) moves sent queries back to pending and
  returns each with `set_error_resend`; SessionProxy resends its own pending queries in `tear_down`
  (SessionProxy.cpp:147-154); the dispatcher resends them (NetQueryDispatcher.cpp:99-100). Message ids are
  deduplicated only within a session (doc mtproto/description#session).
- 0004 changes (P4 SessionMultiProxy.cpp): `send` (:42-50) chooses only among the first `session_count_` sessions;
  `update_options` (:96-123) calls `resize_sessions` when only the count changed, `init()` otherwise;
  `resize_sessions` (:148-182) creates proxies only for empty slots, each with its own generation (:175);
  `close_idle_sessions` (:184-195) resets draining slots with no queries left; `on_query_finished` (:197-208) checks
  the generation per slot and closes a draining slot when its count reaches 0. A slot's count drops only when its
  Session returns the query (SessionProxy.cpp:81-85), so 0 means nothing is left to resend; a follow-up message whose
  predecessor is in another session is returned with `ResendInvokeAfter` before it is sent (Session.cpp:1132-1139)
  and restarted after the predecessor finishes (SequenceDispatcher.cpp:369-376; ChainScheduler.h:166, 215).

## Files

- `patches/`: 0004, 0005 (td-patches format) and the grow-only variant.
- `src/`: `elastic_test.cpp` (scenarios T1-T7; modes `today`, `elastic`, `elastic-guard`), `fake_dc.h` (the fake DC
  of `handover/fake_dc.h` extended with held answers and session counters), `CMakeLists.txt`, `build-today.sh`.
- `out/`: test outputs, the patch application check and build logs (0 warnings).

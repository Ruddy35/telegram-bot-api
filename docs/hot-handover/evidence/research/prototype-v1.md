Raw output of the agent, kept as evidence. Paths: `TD/` = `td/` with td-patches 0001 and 0002, `BA/` = the repository root, `H/` and `P/` = the temporary working directory of the research (not kept); the final design is `docs/hot-handover/README.md`.

# Prototype v1 report

PROTOTYPE REPORT (label: prototype). H = <scratch>/handover/prototype. Nothing was modified in /home/user/telegram-bot-api (git status is clean), src-pr3 or build-pr3. No token was used and nothing connected to Telegram. All runs used fake keys, either against a local fake DC or with no network.

== 1. TDLib patch 0003 (the TDLib part of the design) ==
File: H/0003-hot-handover-sessions.patch, in td-patches format with a description header; a copy is in H/handover/. Patched copies are in H/td/td/telegram/net/, the originals in H/orig/.
Size: +20/-5 in 3 files that no existing patch owns (measured: git apply --stat). The design's draft was +34/-5.

The three changes. Each does nothing while its x-option is unset.
(a) NetQueryDispatcher.cpp (+5/-2): get_session_count() returns 1 when xsingle_main_session is set. get_use_pfs() and is_premium (which sets the upload/download session counts) read the raw session_count, so PFS stays on and the file session counts are unchanged.
(b) Session.cpp connection_send_query (+12/-3): if is_primary_, xinvoke_without_updates is set and the query is not auth.bindTempAuthKey, the packet becomes the 4 bytes of 0xbf9459b7 followed by the query. A gzipped query is decompressed with gzdecode and sent uncompressed. The check runs at send time.
(c) TempAuthKeyWatchdog.h timeout_expired (+3): while xkeep_temp_auth_keys is set, it calls set_timeout_in(RESYNC_DELAY = 5 s) instead of sending auth.dropTempAuthKeys.

Build and format checks:
- Compiled with the exact flags of build-pr3: Session, NetQueryDispatcher and Td.cpp, rc=0, 0 warnings each (measured H/obj/*.status, H/build_td.log).
- Td.cpp.o is the only object that emits the inline TempAuthKeyWatchdog::timeout_expired (measured with nm). The other files that include the header (Global, SessionProxy, ConfigManager) compile with 0 warnings and don't emit it (measured H/build_header_users.out). So putting Session/NetQueryDispatcher/Td objects into a copy of libtdcore.a links the whole patch (H/lib/libtdcore.a).
- clang-format with TDLib's .clang-format changes nothing in the 3 patched files (measured).

Patch application:
- It applies with the CMake mechanism (an empty git dir plus git apply), and the reverse check makes CMake skip it once applied (measured H/apply_check.out).
- A full configure of a copy of the repository applied it automatically: "Applied .../0003-hot-handover-sessions.patch to TDLib sources" (measured H/cmake-build/run.out).

Cost: one thread-safe option read per query on primary sessions (est., negligible). TDLib already reads my_id per query (code TD/td/telegram/NetQuery.cpp:55); TsSeqKeyValue takes an rw-lock (code TD/tddb/td/db/TsSeqKeyValue.h:58-60).

Alternative kept: H/variant-storer/, the design's wrapper that keeps the query compressed inside gzip_packed, plus is_primary_. Session.cpp +26/-3, 0 warnings (measured H/variant-storer/compile.out).

CMake guard draft for the repository's CMakeLists: H/cmake/guard.cmake, 8 lines. It checks that "xsingle_main_session" appears in NetQueryDispatcher.cpp whenever td-patches/0003 exists. Tested in script mode on a patched tree, an unpatched tree and a tree without the patch file: 3/3 PASS (measured H/cmake/guard_test.out). It isn't part of the TDLib patch.

== 2. Offline tests (all pass; H/offline_results.txt, rerun with H/run_offline_tests.sh) ==

A. Wire test: real TDLib against a fake DC (H/test/wire_test.cpp, H/handover/fake_dc.h).
How it works:
- The TDLib database gets the fake permanent keys of test/restart/fake_auth.cpp, valid server salts, a SOCKS5 proxy pointing to 127.0.0.1, and optionally session_count and saved bound temporary keys.
- The fake DC decodes the obfuscated transport (AES-CTR from header bytes 8..56) and decrypts each MTProto 2.0 message (KDF2 with x=0, AES-IGE) with the known keys. It then parses the wrapper chain: invokeWithLayer, initConnection (including the JSONValue params), invokeAfterMsg(s), invokeWithoutUpdates, gzip_packed, and finally the query name from telegram_api.tl.
- It never answers.
Each check is labelled B (must hold with and without the patch) or P (must hold only with the patch).
Results:
- Linked with the patched libtdcore: 25/25 B and 13/13 P PASS (measured H/wire_test.out).
- Linked with the original build-pr3 libtdcore and run with --expect-unpatched: 25/25 B PASS and 13/13 P FAIL (measured H/wire_test_unpatched.out). This shows the checks detect a missing patch.
Scenarios:
- S1 (control): no query is wrapped; bots.setBotCommands goes out as gzip_packed; one main session without temporary keys.
- S2 (xinvoke set before setTdlibParameters): all 4 queries are wrapped exactly once (updates.getState, help.getConfig, help.getNearestDc, bots.setBotCommands). The wrapper is innermost, inside invokeWithLayer and initConnection. The large query is uncompressed inside the wrapper, and there is no double wrapping.
- S3 (setOption at runtime, then network None and Other): before the option 2 queries are sent, none wrapped; after it 2/2 are wrapped, on new connections. An unanswered query is not resent after the reconnection; msgs_state_req is sent instead. This confirms the design's F5 offline.
- S4 (control, session_count=4): the [session_count:4] warning appears, and 4 main sessions start with temporary keys.
- S5 (xsingle, session_count=4): getOption(session_count) still returns 4 (the Bot API guard works). No warning; exactly 1 main session; PFS is on; no query is sent with the permanent key.
- S6 (control, 4 saved bound temporary keys): the keys are loaded, and the watchdog sends auth.dropTempAuthKeys within 3 s, encrypted with a temporary key, with except_auth_keys equal to exactly the 4 main keys.
- S7 (xkeep set): no dropTempAuthKeys for 12 s. After the option is cleared it is logged and on the wire 3.08 s later (limit 6 s).
- S8 (xsingle with saved keys "#0".."#3" and the single-session name): no saved key is loaded. The single-name key is dropped ("Drop saved tmp_auth_key") and erased from the binlog, and the session starts with temporary key 0, i.e. it makes its own key. This is the design's F3 for B.
- S9 (persistence): the x-options persist in the binlog. A reopened database still wraps (3/3) until setOption(empty) is sent before setTdlibParameters.

B. Harness selftest: 21/21 PASS (measured H/selftest.out).
- Analysis on synthetic events detects: loss, a duplicate of a pre-cut post, dedup of a channel post seen by both instances after the cut, a private message dropped by the gate in A (and reported when B lacks it), a button forwarded once, an AUTH_KEY line, a failed request, a 2.5 s update pause, a 1.6 s request pause, and stage0 GO/NO-GO.
- File checks: copy, pointer, no leftover tmp files, alternating slots, and a failed copy that leaves the pointer unchanged.

C. Harness dryrun: real TDLib instances on a fake database, each behind its own fake DC. 0 failed checks, analysis RESULT: PASS (measured H/dryrun.out).
- Guard on session_count=4: 1 main session and no warning.
- 3 hot handovers with the design's cut. Each cut took 0.105-0.107 s: network-off answer under 1 ms, 0.1 s quiet, barrier 1.7-2.3 ms, copy 1.4-1.8 ms for a 14 KB binlog.
- Each successor was authorized from the copy 1.6-2.8 ms after creation.
- The pointer alternated 1, 0, 1. The retired instance had both retirement options; the successor had xsingle=true, xkeep=true and xinvoke=empty, and cleared xkeep after the old instance closed.
- Every query of the retired instance after the cut was wrapped (1/1 per handover); none before the cut was wrapped; the last successor never wrapped.
- An unanswered in-flight probe kept the old instance open until the drain deadline.
- Requests held during the cut were delayed by at most 37 ms.

D. Docker build recipe, run without Docker (no daemon here) on a copy of the repository (src-pr3) with handover/ copied in (measured H/cmake-build/run.out).
- cmake -S handover -B build applied 0003, built all 607 targets in 631 s with 0 warnings, and selftest passed.
- After syncing the final sources, the rebuild had 0 warnings. That binary also passes selftest and dryrun (measured H/cmake-build/dryrun-cmake.out).

== 3. Live harness (H/handover/, copy it to handover/ in the repository root) ==
Files:
- handover_harness.cpp: one C++ program on td::ClientManager, linked statically like the server.
- fake_dc.h: the fake DC, used only by dryrun.
- CMakeLists.txt: add_subdirectory of the repository, so its CMake applies td-patches; links tdclient and tdcore.
- Dockerfile: Debian bookworm, like the repository's; the runtime image has curl and ca-certificates.
- README.md: exact commands, expected output and pass/fail criteria.
- slow_http.py: serves a video slowly for sendVideo by URL.
- 0003 patch: copied into td-patches by the Dockerfile.

Modes:
- stage0: one plain instance. Logs in on first use. Reports session_count (tmp_sessions), the main sessions with temporary keys and the [session_count:N] warning, and with --observe whether T receives P's posts. Gate G0 is N >= 2.
- overlap (E1): A on the bot database and B on a consistent copy, both online, both with xsingle and xkeep. Reports, per numbered post, the first receiver, which instances got it by push (within 0.3 s of the first receipt), and the delay of the second receipt (gap fill); per-instance request latency; and with --upload-every, concurrent uploads from both instances (file sessions). Run 10 min, then a 24 h soak.
- subscribe (E4/E4c): both subscribed, then A sets xinvoke and toggles its network, then A is offline for --offline seconds while P bursts and U presses b3, then A reconnects wrapped. The verdict is per-connection vs per-session subscription, and what happens to pushes and buttons sent while A was offline.
- handover (E2/E3), repeated hot handovers exactly as in the design:
  1. A goes to network None.
  2. Wait 0.1 s and until A delivers no update for 50 ms.
  3. setDatabaseEncryptionKey("") as the binlog barrier.
  4. Copy td.binlog (tmp, fsync, rename) to the other slot and move the pointer bot-db (fsync).
  5. A sets xkeep and xinvoke, then goes back online.
  6. B starts on the copy with xsingle=true, xkeep=true, xinvoke=empty; requests held during the cut go to B in FIFO order.
  7. A drains its in-flight request (a URL video or a new random upload started 2 s before the cut) and is closed when idle or at --drain-timeout.
  8. B clears xkeep.
  Around each cut P posts every 5 s plus 4 extra posts at -0.2, +0.05, +0.15 and +0.4 s (at most 16 per minute). T's load is chat actions to U and messages. Every 5th handover U is prompted for m<k> and b<k>. P's getUpdates watches T's channel posts so each in-flight video can be checked to appear exactly once.
- analyze: rerun the analysis on an events file.
- selftest, dryrun: offline.

Safety:
- Before a second instance starts, the guard aborts unless there is no [session_count:N] warning (which proves the patch works), there is at least one main session, a temporary key is in use, and session_count >= 2.
- The run aborts and closes every instance at the first AUTH_KEY_DUPLICATED, SESSION_REVOKED, Lost authorization, Invalidate main key, Drop main key or Destroy auth key line, at an unexpected logout or close, or when a request fails with AUTH_KEY_*.
- Tokens come only from the environment and are passed to curl through a config on stdin, never on a command line.
- Outputs: events-*.jsonl (all events), summary-*.txt and tdlib-*.log in the data directory. Exit codes: 0 pass, 1 fail, 2 usage, 3 aborted.

== 4. Instructions for the owner's server (also in H/handover/README.md) ==
1. Prepare: test bots T and P; channel C with T and P as admins; U presses Start in the chat with T. T must not be used anywhere else during the run: stop its test container; if T is still on the cloud Bot API, log it out once. Never run the harness with the production bot.
2. Create harness.env (chmod 600) with HARNESS_API_ID, HARNESS_API_HASH (the server's TELEGRAM_API_ID/HASH), HARNESS_BOT_TOKEN (T), HARNESS_POSTER_TOKEN (P), HARNESS_CHAT_ID (-100...), HARNESS_USER_ID (U), and optionally HARNESS_INFLIGHT_URL (a public URL served by: python3 handover/slow_http.py video.mp4 8099 100000).
3. Build:
   git clone --recursive <fork> telegram-bot-api && cd telegram-bot-api && cp -r <H>/handover handover && docker build -f handover/Dockerfile -t handover-harness .
4. Run:
   mkdir -p /srv/handover-data
   alias hh='docker run --rm -it --user "$(id -u):$(id -g)" --env-file harness.env -v /srv/handover-data:/data handover-harness'
5. Offline checks first:
   docker run --rm handover-harness selftest        expect "selftest: ALL OK (0 failed)"
   docker run --rm -v /tmp/hh-dry:/data handover-harness dryrun        expect "dryrun: 0 failed checks" and "RESULT: PASS"
6. Stage 0:
   - Production bot, zero risk, from the running server's log: docker logs <container> 2>&1 | grep -E 'session_count|for (main )?DC|tmp_auth_key'. A [session_count:N] line with N >= 2 means the server allows N main sessions.
   - T: hh stage0 --observe=60. Expect "G0: the server allows at least 2 main sessions (session_count = N)" to PASS, and "the bot under test receives the poster's channel posts". If N < 2, stop: the harness refuses the other modes anyway.
7. E1: hh overlap --duration=600, then hh overlap --duration=86400 --upload-every=600. Pass: no AUTH_KEY_* or session error lines, both instances stay authorized, no post lost, no request failed. Read the first-receiver distribution.
8. E4: hh subscribe --phase=60 --offline=8, pressing b1/b2/b3 when NOW is printed. The summary says either "the subscription is per connection" (keep the design's cut order) or "per session" (correct but slower). For E4c, if b3 reaches nobody, an unsequenced update was lost and the make-before-break order is needed.
9. E2/E3: hh handover --count=10 --interval=60 --drain-timeout=300 --inflight=url (or --inflight=upload), sending m<k> and pressing b<k> on NOW. Pass is RESULT: PASS, which requires all of:
   - every #n exactly once after the gate and dedup;
   - posts in order;
   - every m<k> and b<k> exactly once;
   - every in-flight v<k> completed in the retired instance, with exactly one channel copy;
   - 0 failed requests;
   - update pause and request pause no more than 1.0 s above the baseline median;
   - all handovers switched;
   - 0 AUTH_KEY or session lines;
   - no retired instance closed at the drain timeout.
10. Send back the summary-*.txt, events-*.jsonl and tdlib-*.log of each run.

== 5. Facts found while testing ==
- The x-options persist: OptionManager writes every option to the binlog (code TD/td/telegram/OptionManager.cpp:386-401; measured S9). The Bot API must therefore set all three explicitly at every instance start, and the database copy must be made before A sets its retirement options. The design's order already does that.
- TDLib's watchdog registers only the temporary keys of the main DC's main sessions (code TD/td/telegram/net/Session.cpp:255-258, 1411-1414). Every sync therefore drops the instance's own file-session temporary keys too (measured S6: except list = exactly the main keys). This is existing behaviour, and it confirms design risk 10.
- Official text strengthens the file-session risk: doc https://core.telegram.org/api/datacenter#parallel-sessions says "only file transfer sessions on media DCs may always be opened in parallel, regardless of the value of tmp_sessions" (H/official-docs/pages/api_datacenter.md:91). doc https://core.telegram.org/api/errors#406-not-acceptable says "AUTH_KEY_DUPLICATED error ... is only emitted if any of the non-media DC detects that an authorized session is sending requests in parallel from two separate TCP connections" (api_errors.md:162). The harness therefore has --upload-every for the E1 soak, and --inflight=upload in handover mode.
- TDLib's prefix mechanism (NetQuery::add_verification_prefix) only works on queries that already failed (code TD/td/telegram/net/NetQuery.cpp:175-178), so it can't be reused at send time.

## Build

Yes. All builds have 0 warnings with the TDLib warning flags of build-pr3. Patched TDLib objects (Session, NetQueryDispatcher, Td): 0 warnings. Other files that include the changed header: 0 warnings. wire_test, linked against both the patched and the unpatched libtdcore: 0 warnings. The harness, linked statically against the patched copy of libtdcore.a: 0 warnings. The Dockerfile build step was also run without Docker (no daemon here) on a copy of the repository: CMake applied 0003 itself and built all 607 targets in 631 s with 0 warnings, and that binary passes selftest and dryrun. Offline results: wire_test 25/25 baseline and 13/13 patch checks PASS with the patch. Without the patch, the 25 baseline checks pass and all 13 patch checks fail, as expected. Harness selftest 21/21 PASS. Dryrun: 0 failed checks and RESULT: PASS (3 handovers, cut about 0.106 s each). CMake guard test 3/3 PASS. The patch applies, and the CMake reverse check skips it once applied.

## Line counts

TDLib patch 0003: +20/-5 in 3 files. NetQueryDispatcher.cpp is +5/-2, Session.cpp is +12/-3 (1 include, 1 comment line, 10 lines of code), TempAuthKeyWatchdog.h is +3/-0. The design's draft was +34/-5. The alternative that keeps gzip inside the wrapper is Session.cpp +26/-3, +34/-5 in total. The CMake guard draft for the repository's CMakeLists.txt is +8 (outside the TDLib patch). Offline wire test: test/wire_test.cpp 656 lines, plus the shared handover/fake_dc.h at 516 lines. Live harness: handover/handover_harness.cpp 2614 lines (this includes analysis, selftest and dryrun), CMakeLists.txt 18, Dockerfile 32, README.md 260, slow_http.py 44.

## Deviations from the design

[
 "The task's step 1 asks for split mode: a subscribed updates session plus wrapped request sessions inside one instance. It is not implemented, because the design refutes it in §0.3: it would be a second main session (doc https://core.telegram.org/api/errors#406-not-acceptable). What is implemented is the design's 0003: one main session, the wrapper only in the retiring instance, and the watchdog hold.",
 "Only queries of primary sessions (is_primary_) are wrapped, not every query except bind. Doc https://core.telegram.org/method/invokeWithoutUpdates says file queries are already sent without subscription ('this is enabled by default for file queries'), and CDN DCs might reject the wrapper (est.). This costs no extra line, because the is_primary_ check sits in the same condition.",
 "A gzipped query is decompressed and sent uncompressed inside invokeWithoutUpdates, instead of keeping gzip_packed inside the wrapper. This saves 14 lines (Session.cpp +12/-3 instead of +26/-3) and costs only bandwidth: it affects the retiring instance's main-session queries only (est.). The design's variant compiles with 0 warnings and is kept in H/variant-storer.",
 "The optional §4.4 gap timeout in UpdatesManager is not included. It isn't needed for correctness, and the harness measures how long A's in-flight requests take to complete after the cut, which decides whether it is worth adding.",
 "The CMake guard is 8 lines checking one file, NetQueryDispatcher.cpp. This is enough because git apply and the README's patch recipe apply each patch all or nothing. It is a separate draft for the repository's CMakeLists.txt and is not part of the TDLib patch.",
 "New requirement for the Bot API part: the x-options are persistent (measured, wire_test S9). Every instance start must therefore set all three explicitly, including xkeep_temp_auth_keys=empty for a non-successor. The design only lists the successor's options.",
 "The harness uses sibling slots bot-0 and bot-1 with a pointer file bot-db, instead of dir_ and dir_/1/ with dir_/db. The layout only matters to the Bot API's directory handling, not to Telegram.",
 "The harness can't observe TDLib's pending_updates_ or new_*_queues_. Its quiet step waits 0.1 s and then until A has delivered no update for 50 ms (at most 1 s). There is no TQueue or webhook in the harness: 'delivered' is modelled in the analysis from the raw receipts, using the design's gate (drop common-box and qts updates in a retired instance, forward unsequenced updates, dedup channel-box updates).",
 "The poster sends its posts one at a time through curl to api.telegram.org, so the 4 extra posts around each cut go out back to back, each request taking the round trip to api.telegram.org (est.), rather than at the exact offsets. Running them in parallel would let the poster itself reorder posts.",
 "Offline limits: the fake DC never answers. PFS handshakes, binding and the server's handling of updates can't be exercised offline; the watchdog hold is verified in wire_test through saved bound temporary keys instead. The dryrun hands over faster than TDLib's 5 s ping timeout so that each retired instance reconnects at once.",
 "One addition beyond the design: overlap mode has --upload-every, so the 24 h E1 soak also runs both instances' file sessions at the same time. The official text exempts only file sessions on media DCs (doc https://core.telegram.org/api/datacenter#parallel-sessions)."
]

## Files

[
 "<scratch>/handover/prototype/0003-hot-handover-sessions.patch",
 "<scratch>/handover/prototype/td/td/telegram/net/Session.cpp",
 "<scratch>/handover/prototype/td/td/telegram/net/NetQueryDispatcher.cpp",
 "<scratch>/handover/prototype/td/td/telegram/net/TempAuthKeyWatchdog.h",
 "<scratch>/handover/prototype/variant-storer/Session.storer-variant.diff",
 "<scratch>/handover/prototype/cmake/guard.cmake",
 "<scratch>/handover/prototype/cmake/guard_test.out",
 "<scratch>/handover/prototype/test/wire_test.cpp",
 "<scratch>/handover/prototype/wire_test.out",
 "<scratch>/handover/prototype/wire_test_unpatched.out",
 "<scratch>/handover/prototype/handover/handover_harness.cpp",
 "<scratch>/handover/prototype/handover/fake_dc.h",
 "<scratch>/handover/prototype/handover/CMakeLists.txt",
 "<scratch>/handover/prototype/handover/Dockerfile",
 "<scratch>/handover/prototype/handover/README.md",
 "<scratch>/handover/prototype/handover/slow_http.py",
 "<scratch>/handover/prototype/handover/0003-hot-handover-sessions.patch",
 "<scratch>/handover/prototype/selftest.out",
 "<scratch>/handover/prototype/dryrun.out",
 "<scratch>/handover/prototype/offline_results.txt",
 "<scratch>/handover/prototype/run_offline_tests.sh",
 "<scratch>/handover/prototype/build_td.sh",
 "<scratch>/handover/prototype/build_header_users.out",
 "<scratch>/handover/prototype/apply_check.out",
 "<scratch>/handover/prototype/cmake-build/run.out",
 "<scratch>/handover/prototype/cmake-build/dryrun-cmake.out",
 "<scratch>/handover/prototype/lib/libtdcore.a",
 "<scratch>/handover/prototype/handover-harness"
]
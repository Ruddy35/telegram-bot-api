# Hot handovers of a bot with 1 main session on a VPS, 2026-12-12

These are the results of the server-level live test of PR #23, deviation V16 of `docs/hot-handover/README.md`. With
`--tdlib-restart-hot-handover`, every restart is a hot handover. This includes bots with `session_count` 0 or 1,
which use no temporary keys. The owner's local agent ran the test on the same VPS as `../live-2026-12-11-vps/`. Its
own report, in Russian, is `console/AGENT-REPORT-VPS-PR23.md`.

The test bot T has the real `session_count = 0`. It ran as it is, without the test-only `TDLIB_TEST_SESSION_COUNT`.
During every handover its two instances used 2 main sessions on its permanent key, one more than the documented limit
(RESTARTS.md, "When it applies").

The analysis below was redone by the developer session from the files of this directory. Every number has a file.

## Setup

- **Code:** ecef1a1, the head of PR #23. The server test image was rebuilt from it (`sysinfo.txt`, the first line of
  `server-hot-1-session-20261212-223118/summary.txt`).
- **Logins:** the last login of T before the run was about 22 hours earlier (`console/AGENT-REPORT-VPS-PR23.md`). The
  run was its only login, and it logged T out at its end.
- **In-flight request and manual actions:** as in `../live-2026-12-11-vps/README.md`. The slow URL is on the VPS
  itself, and the agent acted with the owner's account on every `NOW:` line (`--manual-every=1`). The agent's watcher
  read the output as a stream, started before the step. Every `ACTION start` line has the time at which the watcher
  saw its `NOW:` line (`console/hh-watch/server-hot-1-session-remote-20261212-233115.log`).
- **Times:** the run directories, `status.tsv` and the `.out` files at the top of `console/` use the time of the VPS
  (UTC+2). `console/AGENT-REPORT-VPS-PR23.md` and the files in `console/hh-watch/` use Moscow time (UTC+3).
- **Anonymization:** the placeholders of `../live-2026-12-11-vps/README.md`. The 11 real callback query ids are
  replaced by `9000000000000000053` and up, continuing the numbering of the two other VPS archives. No token-like
  string is present. The other large numbers in `server-dry/` and in the offline console files come from the mock of
  `handover/server_test.py`: random bot and callback query ids, the channel -1001234567890 and the user 555000111.

## Runs

| Run | Step | Result |
|---|---|---|
| `console/server-offline-20261212-222412.out`, `server-dry/` | selftest (171 checks) and 9 dry runs, among them `hot-1-session` and `hot-1-session-lost` | PASS |
| `server-hot-1-session-20261212-223118` | 10 hot handovers of T with `session_count = 0` | PASS |

`HH_SERVER_TEST_ARGS='--manual-every=1 --count=10'` overrode the step's own `--count=20`, and `status.tsv` records only
the step's own arguments. The full command line is in line 3 of
`console/hh-watch/server-hot-1-session-remote-20261212-233115.log`, and the summary says "10 restarts requested".

## Results

From the 10 per-handover lines of `server-hot-1-session-20261212-223118/summary.txt`, compared with the hot run of
the bot with temporary keys (`TDLIB_TEST_SESSION_COUNT=4`) on 2026-12-11:

| Measure | 1 main session, min / p50 / max | with temporary keys, 2026-12-11, p50 / max |
|---|---|---|
| key step | skipped: `Skip temporary key for the next TDLib instance of bot 1000000001: session_count is 0` in all 10 | 1.282 s / 1.654 s |
| cut (L3) | 0.138 / 0.147 / 0.204 s | 0.166 / 0.214 s |
| requests to the new instance after the switch, `connected` 10 of 10 | 0.291 / 0.298 / 0.557 s | 0.289 / 0.377 s |
| **request pause** above the baseline median (0.148 s; 0.145 s on 2026-12-11) | 0.019 / **0.116** / 0.175 s | 0.162 / 0.405 s |
| **update pause** | 0.092 / **0.155** / 0.421 s | 0.173 / 0.474 s |
| first file operation after the routing line | 0.758 / 0.771 / 0.804 s | 2.014 / 2.209 s |
| retired instance closed after the switch | 7.524 / 8.044 / 8.420 s | 6.213 / 7.814 s |

The first file operation is faster because without temporary keys the new instance needs no key for its upload
sessions.

Every criterion of the summary passed:

- **The new path ran.** One L8 within 1 s after every L0, no L1 or L2. No `Change session_count` line after L4: every
  instance kept 1 main session. The server ignored `TDLIB_TEST_SESSION_COUNT`, which wasn't set.
- **Exactly once.** 169 posts with 0 lost, 0 duplicates and 0 inversions. 214 `update_id`s, each once and increasing.
- **Manual actions.** 44 manual updates (prompts k=0-10: `m<k>`, `b<k>`, the block and the unblock), each exactly
  once, none missing. From `events.jsonl`, `m<k>` arrived 0.76-1.10 s and `b<k>` 2.80-3.23 s after its `NOW:` line.
- **Requests.** 10 of 10 in-flight `sendVideo` completed after the cut, with one copy in the channel, and 84 messages
  and files of T had one copy each. 0 failed requests. 29 answers `USER_IS_BLOCKED` to `sendChatAction` came while the
  owner kept T blocked after a prompt; they are not failures.
- **The key.** No `AUTH_KEY_`, `Logging out` or `Destroy auth key` line in `server.log`. The end-of-run logOut
  succeeded in 0.159 s. Its own lines are in `server-logout.log`, with nothing unexpected.

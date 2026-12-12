# Diagnostic runs on the VPS, 2026-12-11/12

These are the results of the diagnostic runs that followed `../live-2026-12-11-vps/`. They were made on the same VPS
by the owner's local agent, and the archive was collected on 2026-12-12 at 00:03 VPS time. The agent's own report, in
Russian, is `console/AGENT-REPORT-VPS-PR18.md`.

The goal was to explain the two failed control runs of 2026-12-11, in which the bot under test T didn't receive the
manual actions of the only prompt. Two causes were suspected: authorizations of T piled up by earlier runs, or a bug
of the control path, the handover without the successor key. **Neither was the cause.** The agent's watcher had made
the actions after the runs had ended, which explains the failures on its own. With the watcher fixed, all three
control runs passed, so the control path delivers private updates. The token of T was revoked before these runs, so
they don't test piled-up authorizations (`../live-2026-12-11-vps/README.md`, "Control runs").

The analysis below was redone by the developer session from the files of this directory. Every number has a file.

## Setup

- **Test code:** 95c0a8f, the test of PR #18. Before the first restart it runs a pre-run check (the prompt of a
  handover with k=0), and at the end of every run it logs T out of the local server.
- **Server:** the image wasn't rebuilt. It is the image built from ed9bbbf, with the same id as in
  `../live-2026-12-11-vps/sysinfo.txt` (`sysinfo.txt`).
- **Token:** before the runs, the token of T was revoked in @BotFather and the new one was set with `set-secret`
  (`console/AGENT-REPORT-VPS-PR18.md`). The id of the bot doesn't change.
- **Configuration and anonymization:** as in `../live-2026-12-11-vps/README.md`: fake session count 4, the slow URL on
  the VPS, the same placeholders, including the synthetic callback query ids. No token-like string is present. The
  other large numbers in `server-dry/` are the random ids of mock bots.
- **Times:** the run directories, `status.tsv` and the console files at the top of `console/` use the time of the VPS
  (UTC+2), so the runs are dated 2026-12-11 23:17-23:59. The files in `console/hh-watch/`, the watcher's logs and its
  copies of the output, use Moscow time (UTC+3), 2026-12-12 00:17-01:00.

## Runs

| Run (VPS time) | Step | Result |
|---|---|---|
| `console/server-offline-20261211-231728.out`, `-233232.out`, `server-dry/` | selftest and dry runs, twice | PASS |
| `server-control-20261211-232521`, `-232928` | control with the pre-run check, watcher not yet fixed | setup error (exit code 2) at the pre-run check: `m0`, `b0`, block and unblock MISSING |
| `server-control-20261211-233748` | b: control, `--manual-every=1`, with the pre-run check | PASS |
| `server-control-20261211-234612` | c: the same with `--no-pre-check`, as on 2026-12-11 | PASS |
| `server-control-20261211-235253` | d: as b, with the pre-run check, and with `successor_connect_timeout_seconds=0`, so requests go to the new instance at once | PASS |
| `server-handover-20261211-235913` | e: 10 hot handovers | aborted for safety (exit code 3) before the first restart: Telegram refused the login of T |

**The first two control attempts failed the same way as the runs of 2026-12-11.** The watcher got the `NOW:` line of
k=0 together with the setup error, 94.8 s and 94.9 s after the test had printed it. Both runs had already stopped by
then (`console/hh-watch/server-control-remote-20261212-002519.log` and `-002925.log`). After this, the agent fixed its
watcher: the reader starts first, and then the step is started without waiting for ssh
(`console/hh-watch/hh-step-remote.py`).

## The control path delivers private updates

From the summaries of b, c and d, and their per-handover lines:

| Measure | b | c | d (routing off) |
|---|---|---|---|
| pre-run check | `m0` +0.7 s, `b0` +2.7 s, block +3.7 s, unblock +5.9 s after `NOW:` | skipped | `m0` +0.7 s, `b0` +2.7 s, block +3.7 s, unblock +6.0 s |
| manual updates, each exactly once | 24 (k=0-5) | 20 (k=1-5) | 24 (k=0-5) |
| cut (L3) | 0.149-0.174 s | 0.146-0.162 s | 0.147-0.175 s |
| requests to the new instance after the switch | `connected` 5 of 5, p50 1.337 s, max 1.466 s | `connected` 5 of 5, p50 1.409 s, max 1.480 s | `timeout` 5 of 5, at once |
| **request pause** above the baseline median, p50 and max | **0.325 s, 0.529 s** | **0.029 s, 0.221 s** | **1.668 s, 1.815 s** |
| update pause | 1.152-1.355 s | 1.227-1.347 s | 1.004-1.178 s |
| first file operation after the routing line | 1.982-2.145 s | 2.006-2.119 s | 3.325-3.588 s |
| posts sent, lost | 90, 0 | 90, 0 | 90, 0 |
| end-of-run logOut | OK in 0.156 s | OK in 0.156 s | OK in 0.151 s |

In all three runs:

- 5 of 5 in-flight requests completed after the cut;
- 0 requests failed;
- there were 0 forbidden log lines;
- the lines of the logOut are in `server-logout.log`, with nothing unexpected.

Without a successor key, the new instance creates its own temporary key, which takes about 1.3-1.5 s after the
switch. Routing requests to the old instance meanwhile (PR #17) cuts the request pause from 1.5-1.8 s (d) to
0.02-0.53 s (b, c) and the first file operation from about 3.5 s to about 2.0 s. The update pause, 1.0-1.4 s in all
three runs, stays: the new instance gets the updates only once it is connected.

## The login limit of Telegram

Telegram refused the login of T in run e 3.3 s after the server started, for about 26 minutes
(`server-handover-20261211-235913/server.log`): `Logging out due to error 429: Too Many Requests: retry after 1568`.
The test aborted the run 1 s later, at the forbidden line `Logging out`. T had logged in 5 times in the 34 minutes
before, once per run, with a new volume each time: the two failed attempts, b, c and d. The test then logged T out at
the end of each run. Telegram doesn't document the exact
limit on bot logins. A hot handover in production doesn't log in, because the new instance gets the database and the
key of the old one, so production is unaffected. Plan test runs with logins to spare.

## The agent's mistakes in these runs

From `console/AGENT-REPORT-VPS-PR18.md` and the watcher's logs:

1. **Real actions on mock prompts.** In the first offline step, as on 2026-12-11, the watcher acted on the `NOW:`
   lines of the mock runs and made real actions with T (12 `ACTION start` lines in
   `console/hh-watch/server-offline-remote-20261212-001727.log`). These actions don't affect any live run. The agent
   now ignores `NOW:` lines in offline steps.
2. **The late watcher**, see "Runs" above.
3. **Shell quoting.** Quotes around `HH_SERVER_TEST_ARGS=...` with spaces made the first attempts of c, d and e fail
   with exit code 127 before anything ran (`console/hh-watch/server-control-remote-20261212-004427.log`, `-004455.log`,
   `server-handover-remote-20261212-004524.log`). These attempts are not in `status.tsv`.

# Server-level acceptance on a VPS, 2026-12-11

These are the results of the server-level acceptance test (`handover/server_test.py` through
`handover/run_tests.sh server-*`) of master ed9bbbf, which contains PR #17: requests go to the old instance until the
new one is connected, and the server salts are saved with the successor key. The owner's local agent ran them on a
VPS. Its own report, in Russian, is `console/AGENT-REPORT-VPS-PR17.md`. **Its conclusion about the two control runs
is wrong**: the private updates weren't lost, the actions were made after the runs had ended (section "Control runs"
below). The agent retracted it in the next archive, `../live-2026-12-12-vps/console/AGENT-REPORT-VPS-PR18.md`.

The analysis below was redone by the developer session from the files of this directory. Every number has a file.

## Setup

- **VPS:** Ubuntu 26.04 x86_64, 6 vCPU, 5 GB of memory and 4 GB of swap, Docker 29.1.3
  (`console/AGENT-REPORT-VPS-PR17.md`, `sysinfo.txt`).
- **Server:** the test image `telegram-bot-api:hh-test` was built from ed9bbbf (the first line of the `summary.txt` of
  every live run).
  The hot handover runs with the test-only td-patch 0006 and `TDLIB_TEST_SESSION_COUNT=4`: the old instance A runs 3
  main sessions, and the new instance B starts with 1 and grows to 3 after A is closed. The real `session_count` of
  the test bot is 0.
- **In-flight request:** a `sendVideo` by the URL of a slow file served by the VPS itself
  (`http://203.0.113.20.nip.io/hh.mp4`, 300000 bytes/s).
- **Manual actions:** the agent made them with the owner's account on the `NOW:` lines of the live runs
  (`--manual-every=1` in the hot run), except prompts 1-15 of the hot run (below). It read the output of the step
  through ssh with `console/hh-watch/hh-step-remote.py`. Its watcher also acted on the mock `NOW:` lines of the offline
  step, before any live run: 6 `ACTION start` lines in `console/hh-watch/server-offline-remote-20261211-030614.log`.
- **Times:** the run directories, `status.tsv` and the console files at the top of `console/` use the time of the VPS
  (UTC+2). The files in `console/hh-watch/`, the watcher's logs and its copies of the output, use Moscow time (UTC+3).

The archive is anonymized with the placeholders of `../live-2026-12-07/README.md`:

| Original | Replaced by |
|---|---|
| bot under test T | `1000000001`, `@hh_t_xxxxxxxx_bot` |
| poster P | `1000000002` |
| owner's account U | `1000000003` |
| channel C | `-1001000000009` |
| the IP address of the VPS | `203.0.113.20` |
| the ids of callback queries (`qid` in `events.jsonl`), whose high 32 bits were the same in every real one | `9000000000000000001` and up, one per distinct id |

Tokens were never written. The tools redact them, and no token-like string is present. The other large numbers in
`server-dry/` are the random ids of mock bots. The test bots and the channel were created for these tests only.

## Runs

| Run | Step | Result |
|---|---|---|
| `console/server-offline-20261211-020616.out`, `server-dry/` | selftest and dry runs | PASS |
| `server-handover-20261211-021205` | 50 hot handovers with the successor key | FAIL only because prompts 1-15 got no action; analysed again with `--unconfirmed-ok`: PASS (`console/server-handover-20261211-021205-analyze-unconfirmed-ok.out`) |
| `server-control-20261211-030358` | 5 handovers without the successor key (`successor_key_timeout_seconds=0`) | FAIL: `missing: m5, b5, block/unblock 5`; the actions came late |
| `server-cold-20261211-031019` | 3 cold restarts (`session_count` 0) | PASS |
| `server-control-20261211-031606` | the same as the first control run | FAIL, the same |

## Hot handovers

From the 50 per-handover lines of `server-handover-20261211-021205/summary.txt`:

| Measure | min | p50 | max |
|---|---|---|---|
| key preparation (L1), the bot isn't paused | 1.136 s | 1.282 s | 1.654 s |
| cut (L3) | 0.151 s | 0.166 s | 0.214 s |
| switch after L0 | 1.287 s | 1.450 s | 1.837 s |
| requests to the new instance after the switch | 0.283 s | 0.289 s | 0.377 s |
| **request pause** above the baseline median of 0.145 s | 0.147 s | **0.162 s** | 0.405 s |
| **update pause** | 0.116 s | **0.173 s** | 0.474 s |
| first file operation after the routing line | 1.906 s | 2.014 s | 2.209 s |
| retired instance closed after the switch | 5.702 s | 6.213 s | 7.814 s |

The design target, a pause under 1 s instead of the 30 s of a failing drain, is met. Further results from the same
summary:

- **Routing:** requests went to the new instance because it was connected in 50 of 50 handovers, never at the
  timeout.
- **Posts and updates:** 809 posts with 0 lost, 0 duplicates and 0 order inversions. 950 `update_id`s, each once and
  increasing.
- **Manual actions:** 140 manual updates (prompts 16-50, 4 each), each exactly once.
- **In-flight requests:** 50 of 50 in-flight `sendVideo` completed after the cut, with one copy in the channel.
- **Failures:** 0 failed requests and 0 forbidden log lines (`AUTH_KEY_`, `Logging out`, `Destroy auth key`, ...).
- **Main sessions:** one `Change session_count from 1 to 3` after every L6.
- **Not failures:** two network outages of the VPS (`+2371..+2441 s`, `+2576..+2646 s`) had no effect. 77 answers
  `USER_IS_BLOCKED` to `sendChatAction` while the owner kept T blocked after a prompt.

Prompts 1-15 got no action. The cause was the same as in the control runs below: the watcher began reading the output
only when the `ssh -f` call that started the step returned. The agent's report blames ssh sending the output in 4 KB
blocks. But with the same watcher, the offline step got all its 282 lines within 0.13 s, at the step's end
(`console/hh-watch/server-offline-remote-20261211-030614.log`). From handover 16 on, the actions were made by a watcher
attached to the running step, which skips that start (`console/hh-watch/server-handover-remote-20261211-032751.log`).
The step itself wasn't restarted.

## Control runs

The two runs without the successor key:

| Measure | `030358` | `031606` |
|---|---|---|
| cut (L3) | 0.156-0.185 s | 0.162-0.175 s |
| requests to the new instance after the switch, `connected` 5 of 5 | p50 1.427 s, max 1.503 s | p50 1.399 s, max 1.473 s |
| request pause, max | 0.173 s | 0.313 s |
| update pause | 1.158-1.394 s | 1.154-1.365 s |
| first file operation after the routing line | 1.938-2.126 s | 1.877-2.138 s |
| posts sent, lost | 89, 0 | 89, 0 |

Both failed only "every prompted manual action was received (missing: m5, b5, block/unblock 5)", with 0 manual updates
received. The cause was the agent's watcher. It started reading the output of the step only when the `ssh -f` call
that started the step returned, which happened at the end of the step. Measured from the `NOW:` line of k=5:

| Event | `030358` | `031606` |
|---|---|---|
| `NOW:` printed (`events.jsonl`, event `prompt` with k=5) | 0 s | 0 s |
| the server stopped (`server.log`, `Stopping engine`) | +38.0 s | +38.2 s |
| the watcher got the line, together with `RESULT: FAIL` (`console/hh-watch/server-control-remote-20261211-040355.log`, `-041604.log`) | +41.1 s | +41.0 s |
| `m5` sent (the same logs, `act 5: send m5`) | +41.5 s | +41.4 s |

The agent's report gives "`m5` 0.45 s after `NOW:`": it counted from the moment its watcher got the line. Two
explanations were suspected before this was found: piled-up authorizations of T, or a bug of the control path. The
late actions explain the failures on their own. With the watcher fixed, the same server image passed three control
runs (`../live-2026-12-12-vps/`), so the control path delivers private updates. The token of T was revoked before
those runs, so they don't test piled-up authorizations; the hot run above, which received the actions of prompts 16-50
after earlier runs that never logged out, is the evidence against them. The reasoning and what stays untested are in
`handover/README.md`, "Pre-run check and logOut".

## Cold restarts

`server-cold-20261211-031019`: every restart logged `Restart TDLib instance of bot 1000000001 without hot handover:
session_count is 0` and closed the instance 0.52-0.53 s after L0 (`server.log`). Per-restart lines of `summary.txt`:

- request pause 0.918-0.939 s above the baseline median;
- update pause 0.680-0.775 s;
- 56 posts, 0 lost;
- PASS.

# Live tests of the hot handover, 2026-12-07/08

These are the results of the first live runs of the harness on two test bots, made by the owner's local agent on a
Mac (Docker, arm64) at commit 9cbac05. Moscow time. The agent's own report, in Russian, is
`console/AGENT-REPORT.md`.

The archive is anonymized:

| Original | Replaced by |
|---|---|
| bot under test T | `1000000001`, `@hh_t_xxxxxxxx_bot` |
| poster P | `1000000002`, `@hh_p_xxxxxxxx_bot` |
| owner's account U | `1000000003` |
| channel C | `-1001000000009` (title `hh test xxxxxxxx`) |
| the owner's home directory | `/Users/owner` |
| the public server of the slow URL | `203.0.113.10` |

Tokens were never written: the runner redacts them, and no token-like string is present. The test bots and the
channel were created for these tests only.

The analysis below was redone by the developer session from the events files, not taken from the agent's report.
Every number has a file.

## Setup

- **Series 1:** td-patch 0003, cap of 1 main session per instance, with `--ignore-session-limit=1`. The test bot has
  `session_count = 0`, meaning the server sent no `tmp_sessions` (`summary-stage0-1796668146.txt`). The production
  bot has `session_count = 20` (`console/prod-stage0-20261207-214201.out`).
- **Series 2:** reserve 1 (`--sessions=reserve1`) with 0004, and 0006 faking 4 main sessions, so that A runs 3
  sessions and B 1, with temporary keys.
- **Local fixes of the harness during the runs:**
  - `console/local-fix-getchat.patch`: a new instance loads the owner's chat and the channel with getChat before
    sending to them, as the server does for unknown chats;
  - `console/local-fixes-reserve.patch`: the same, plus probes with getCommands instead of testNetwork, which bots
    may not call.

## Results

| Question | Result | Evidence |
|---|---|---|
| Does the server invalidate the key of a bot without `tmp_sessions` running 2, or with the fake count up to 4, main sessions at once? | No. 0 `AUTH_KEY_*`, session, logout or key-drop lines in every TDLib log and events file. Two instances overlapped for more than 2 h in total (3 overlaps of 600 s, a soak of 5855 s, an overlap with reserve 1 of 600 s). 58 hot handovers. | `tdlib-*.log`, `events-*.jsonl` |
| Is the update subscription per connection (E4)? | Yes | `summary-subscribe-1796674169.txt` |
| Exactly once? | 0 lost posts in every run. The "duplicates" of two runs are posts of the previous run with the same numbers: compared by message id, duplicates = old posts (23 and 6). Manual messages, buttons and chat member updates were delivered exactly once in every run. | `summary-handover-*.txt`, `events-handover-*.jsonl` |
| Do in-flight requests complete in the old instance? | Yes: uploads of 100 MB, 3 uploads of 400 MB, and 10 sendVideo by URL (the nip.io run) completed after the cut, with exactly one copy in the channel | `summary-handover-1796676885.txt`, `-1796678017.txt` |
| Failed requests | None is caused by the handover. All come from the harness or the environment: `400 BOT_METHOD_INVALID` (testNetwork probes), `400 USER_IS_BLOCKED` (while the owner's account kept T blocked), `400 Chat not found` (before the getChat fix), `429` on chat actions after network outages of the Mac | `events-*.jsonl` |
| Update pause over 1 s | The cloud Bot API delayed P's own posts: P's sendMessage took 3-4 s. After P's answer, every post near a cut reached T within 0.33 s. | `events-handover-*.jsonl` (`p_send` vs first `upd`) |
| Reserve 1 mechanics | Max A+B = 4 at every handover. Every successor started with 1 main session and grew to 3 sessions 0.001-0.009 s after its predecessor closed. resize: shrinks waited for in-flight requests (0.23-4.8 s), grows took 0.012 s, 0 failed. | `summary-handover-1796685988.txt`, `summary-overlap-1796685254.txt`, `summary-resize-1796688164.txt` |

## Pause of requests: temporary keys cost about 2 s

| Run | Successor connected after the cut | Slowest request near a cut | Baseline median |
|---|---|---|---|
| cap 1, no PFS (`handover-1796674400`, `-676076`, `-676885`, `-678017`) | 0.46-0.77 s | 0.86-1.04 s | 0.25-0.32 s |
| cap 1, `handover-1796675406` | 0.48-0.55 s | 5.28 s (the Mac lost its connection) | 0.25 s |
| reserve 1, fake 4, PFS (`handover-1796685988`) | 2.19-2.73 s | 2.78 s | 0.27 s |

With PFS the successor's single main session creates its own temporary key: about 1.6 s for the key, then the bind
and getDifference. The production bot has PFS (`session_count = 20`), so the design as built would pause requests
for about 2-2.5 s per hot handover, against 30 s per failed attempt today. A private message and a button sent
right after the cut reached B 1.0-1.6 s after the owner's action (handovers 5 and 10 of `handover-1796685988`,
times of `console/hh-watch/handover-reserve-20261208-022627.log`).

Planned fix, to be built in Stage 3:
- the old instance creates and binds the successor's temporary key on the reserved slot at the start of a restart,
  before Pausing;
- the cut copies it with the database, and the successor's session loads it.

## Harness defects found (fixed after these runs)

1. A new instance doesn't know chats without getChat (`console/local-fix-getchat.patch`).
2. `testNetwork` is refused to bots.
3. Posts of a previous run were counted by number.
4. `USER_IS_BLOCKED` during a prompted block counts as a failure.
5. The update pause includes the poster's own latency.
6. The overlap with reserve 1 reports a lost authorization when the harness closes A itself.
7. The runner warns about in-flight requests in `resize`, which has no cut.
8. Telegram doesn't download a URL with an IP address and gives up after about 15 s: use a host name on port 80
   (`http://<ip>.nip.io/...` worked).

## Limits

- The test bot only faked its session count, so the server treated it as a single-session bot. Update routing for a
  bot with a real `tmp_sessions` may differ.
- The test machine lost its network several times, for 1-6.5 min.

# Live harness of hot handovers

For a complete step-by-step procedure (in Russian) see `RUNBOOK.ru.md`; `run_tests.sh` runs every step below in
order with safety checks and packs the results without secrets (`handover/run_tests.sh help`).

The harness runs the stage 0 and stage 1 experiments of the hot handover design on a real test bot. It doesn't use
the Bot API server: the instances of the bot under test are TDLib clients inside the harness, built with TDLib and
`td-patches/0003-hot-handover-sessions.patch` exactly as the server is built. A second bot posts numbered posts
through `api.telegram.org`, and every received update, request, cut step and TDLib warning is written to an events
file, which is analysed at the end.

| Mode | Experiment | What it answers |
|---|---|---|
| `stage0` | one ordinary instance | the server's `tmp_sessions` for the bot (`session_count`), PFS, whether the bot receives the poster's channel posts (gate G0) |
| `overlap` | E1: instance A on the bot's database and instance B on a copy run together, one main session each | whether two instances of one bot run without `AUTH_KEY_*` errors; how pushes are distributed between them; latency of one main session |
| `subscribe` | E4: overlap; then A wraps its queries in `invokeWithoutUpdates` and reconnects; then A is offline for a while | whether the subscription to updates is per connection or per session; whether pushes queued for an offline session are delivered to its unsubscribed reconnection (E4c) |
| `handover` | E2/E3: repeated hot handovers, each cut as in the design | loss, duplicates, order, pauses of updates and requests, in-flight requests completing in the retired instance |
| `selftest` | offline | the analysis on synthetic events, the database copy and the pointer |
| `dryrun` | offline | three handovers of real TDLib instances on a fake database behind a local fake DC |
| `analyze <file>` | offline | the analysis of an events file again |

## Safety

* Use only test bots. **Never run the harness with the production bot**: its stage 0 is read from the logs of the
  running server (below).
* Before `overlap`, `subscribe` and `handover` the harness checks the first instance: it must run one main session
  (no `[session_count:N]` warning of TDLib, i.e. the patch works) with a temporary key, and the server must allow at
  least 2 main sessions for the bot (`session_count >= 2`). Otherwise it aborts before the second instance starts,
  because two instances at once would make the server invalidate the bot's key (`AUTH_KEY_DUPLICATED`).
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
   # optional: a slow URL for sendVideo by URL, see "In-flight requests"
   HARNESS_INFLIGHT_URL=http://<public address>:8099/video.mp4
   ```

5. Build the image from a checkout of the fork that contains this directory:

   ```
   git clone --recursive -b <branch with handover/> <fork> telegram-bot-api && cd telegram-bot-api
   docker build -f handover/Dockerfile -t handover-harness .
   ```

   The build copies `handover/0003-hot-handover-sessions.patch` to `td-patches/` inside the image only, applies
   `td-patches/0001`-`0003` through the CMake of the repository and builds TDLib (about the same time as the server
   image). The server build of the checkout is not changed. Compilation of TDLib needs up to 3 GB of memory per job
   (`--build-arg BUILD_JOBS=2` by default): don't build on a host whose memory is needed by a production server.

6. A data directory, which keeps T's harness database between runs:

   ```
   mkdir -p /srv/handover-data
   alias hh='docker run --rm -it --user "$(id -u):$(id -g)" --env-file harness.env -v /srv/handover-data:/data handover-harness'
   ```

## Offline checks (no tokens, no network)

```
docker run --rm handover-harness selftest
docker run --rm --user "$(id -u):$(id -g)" -v /tmp/hh-dry:/data handover-harness dryrun
docker run --rm --entrypoint wire-test handover-harness /data/wire /usr/local/share/handover/telegram_api.tl /usr/local/share/handover/mtproto_api.tl
```

Expected: the wire test of td-patch 0003 (real TDLib against a fake DC) ends with
`baseline: 31 passed, 0 failed; patch: 16 passed, 0 failed` and `ALL OK (patched TDLib)`;
`selftest: ALL OK (0 failed)`; the dry run prints `dryrun: PASS ...` lines, `dryrun: 0 failed checks` and
`RESULT: PASS`, with lines like

```
handover 1: T1 -> T2, cut 0.106 s (network off 0.000, quiet 0.101, retirement 0.000, barrier 0.002, copy 0.001, 14608 bytes)
dryrun: PASS  a failed pointer write cancels the handover; A stays active
dryrun: PASS  T1: every query after the cut is wrapped (1/1)
```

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

**Gate G0**: `session_count >= 2` for T and for the production bot. If it is 1, hot handovers aren't possible for
that bot (the server allows one main session), stop here; the harness refuses the other modes anyway.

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
held and then sent to B. Around each cut the harness sends a request every 50 ms (`getMe`, and `testNetwork` 4 times
per second). A finishes its in-flight requests (the in-flight video or document started 2 s before the cut) and is
closed; then B lets its watchdog drop A's temporary key. `--successor-delay=S` starts B S seconds after the commit:
updates dropped by A's gate must still arrive through B's catch-up (run it once with `--successor-delay=2`; the pause
criteria don't apply then).

Expected per handover:

```
handover 3: T3 -> T4, cut 0.13 s (network off 0.001, quiet 0.101, retirement 0.001, barrier 0.01, copy 0.01, 2000000 bytes); T4 authorized after 0.005 s, connected after 0.4 s; T3 closed 42 s after the cut
in-flight v3 (url) in T3: sent after 45 s, after the cut, channel copies seen by the poster: 1
```

and the criteria:

| Criterion | Pass |
|---|---|
| every post exactly once | no lost and no duplicated `#n`, after the gate of the retired instance and the dedup set of channel updates |
| posts in order | no inversions |
| every manual message and button exactly once | each `m<k>`, `b<k>` and chat member update once |
| every prompted manual action was received | every prompted `m<k>` and `b<k>` was received by some instance; if you didn't make one, rerun `analyze <events> --unconfirmed-ok=1` |
| every handover has at least 3 posts and 10 requests around it | otherwise the pause criteria prove nothing |
| every instance set its x-options | all `setOption` of the x-options succeeded |
| every in-flight request completed once | each `v<k>` sent by the retired instance, and exactly one copy in the channel |
| no request failed | 0 failed requests |
| update pause <= 1.0 s | the slowest post around a handover minus the baseline median (no posts around handovers fail it) |
| request pause <= 1.0 s | the slowest request made around a handover minus the baseline median (no requests fail it) |
| all handovers switched | as many as `--count`, none cancelled |
| no AUTH_KEY_*, logout, session or catch-up error | 0 such TDLib lines; catch-up errors are a getDifference after `differenceTooLong` or `updatePtsChanged`, and `PTS changes from`/`PTS decreases from`, which skip updates |
| retired instances closed before the drain timeout | none closed at the timeout |

`RESULT: PASS` means all of them. Send back the summary, the events file and the TDLib log of each run.

### In-flight requests

`--inflight=upload` sends a new random 20 MB document (`--upload-mb`) through the old instance before each cut.
`--inflight=url` sends a video by `HARNESS_INFLIGHT_URL`; the harness appends `?k=<k>&r=<random>` so that Telegram
downloads it every time. To make the download take 20-60 s, serve a video slowly from a port reachable from the
Internet:

```
python3 handover/slow_http.py /path/to/video.mp4 8099 100000   # 100 kB/s
```

## Options

| Option | Default | Meaning |
|---|---|---|
| `--observe=S` | 0 | stage0: post and observe for S seconds |
| `--duration=S` | 120 | overlap: length of the overlap |
| `--phase=S` | 40 | subscribe: length of each phase |
| `--offline=S` | 8 | subscribe: how long A is offline in E4c |
| `--upload-every=S` | 0 | overlap, subscribe: both instances upload a document into C every S seconds |
| `--count=N` | 10 | handover: number of handovers |
| `--interval=S` | 60 | handover: minimum time between handovers (a handover also waits until the previous old instance closed) |
| `--drain-timeout=S` | 300 | handover: the longest life of a retired instance |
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
| `--ignore-session-limit=1` | 0 | overlap, subscribe, handover: run two instances even if the server allows fewer than 2 main sessions for the bot (G0 becomes a warning), to find out whether the limit is enforced; test bots only: the documented result is `AUTH_KEY_DUPLICATED`, which still aborts the run. `run_tests.sh` passes it when `HH_IGNORE_SESSION_LIMIT=1` |
| `--summary=path` | `<data>/summary-<mode>-<time>.txt` | where the summary is written |

## Files in the data directory

* `events-<mode>-<time>.jsonl`: every event; `hh analyze /data/events-....jsonl` analyses it again.
* `summary-<mode>-<time>.txt`: the summary printed at the end.
* `tdlib-<mode>-<time>.log`: the TDLib log of all instances; each line has `[#<client>]`; it may contain message
  texts and identifiers, but no tokens are written by the harness.
* `bot-0/`, `bot-1/`: the two database slots of T; `bot-db`: the slot in use; `files/`: files of T.

## Exit codes

0: all criteria passed; 1: a criterion failed; 2: wrong usage; 3: aborted for safety.

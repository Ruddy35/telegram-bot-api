Raw output of the agent, kept as evidence. Paths: `TD/` = `td/` with td-patches 0001 and 0002, `BA/` = the repository root, `H/` and `P/` = the temporary working directory of the research (not kept); the final design is `docs/hot-handover/README.md`.

# Hot handover of TDLib instances: minimal staged design (label: design)

## How to read this document

**Abbreviations.**
- `BA/` = `/home/user/telegram-bot-api/` (master-equivalent code, image sha-c77a2a1).
- `TD/` = `.../scratchpad/src-pr3/td/` (TDLib with patches 0001 and 0002 applied).
- `H/` = `.../scratchpad/handover/`. My scratch files are in `H/design/`.

**Claim tags.** Every claim carries one tag:
- **code**: a file and line;
- **doc**: a URL plus a quote;
- **measured**: a file;
- **est.**: an estimate.

The official pages were fetched on 2026-12-07 by the official-docs agent. I re-checked the decisive quotes in `H/official-docs/pages/`.

---

## 0. Verdict

### 0.1 The candidate as stated is unsafe

doc https://core.telegram.org/api/datacenter#parallel-sessions:
- "The client **must not** open more concurrent sessions towards the home DC than the number specified in **tmp_sessions** (which defaults to `1` if the flag is absent), otherwise the server will terminate all sessions an `AUTH_KEY_DUPLICATED` error, which will also invalidate the authorization key, forcing the user to log in again."
- "if **tmp_sessions** is greater than `1`, the client **must** enable Perfect Forward Secrecy for all of its sessions: each session binds its own temporary authorization key".

doc https://core.telegram.org/api/errors#406-not-acceptable: "opening additional parallel main sessions (i.e. multiple session_ids over the same authorization key, or multiple TCP connections to the main DC) is what triggers this error".

The candidate breaks these rules in three ways. Each instance would run TDLib's normal main sessions (N = session_count each). The byte copy carries A's saved temporary key. And each instance's TempAuthKeyWatchdog deletes the other's temporary keys:
- code `TD/td/telegram/net/NetQueryDispatcher.cpp:239-262`;
- code `TD/td/telegram/net/SessionMultiProxy.cpp:165`;
- code `TD/td/telegram/net/SessionProxy.cpp:130-141`;
- code `TD/td/telegram/net/TempAuthKeyWatchdog.h:63-131`.

### 0.2 The penalty destroys data in this fork

TDLib has no handling for AUTH_KEY_DUPLICATED. The next 401 on the main DC calls `G()->log_out` (code `TD/td/telegram/net/Session.cpp:934-972`). The Client's logout path then:
- erases the webhook record;
- deletes the bot's database and files directories (code `BA/telegram-bot-api/Client.cpp:10389-10402`);
- lingers 1-1800 s before a new login (code `Client.cpp:10408-10425`).

This is exactly the "the session gets kicked or deleted" outcome the owner feared.

### 0.3 The "updates session" split inside an instance is refuted

It would be a second main session, so it falls under the same rule. It is also unnecessary: the network toggle plus invokeWithoutUpdates on the retiring instance gives the same effect (§4).

### 0.4 A compliant version exists for bots that Telegram grants tmp_sessions >= 2

The docs describe exactly this mode for bots. doc https://core.telegram.org/api/updates: "When using bot parallel sessions », each session shares the account's full authorization and may receive updates, all sharing the same pts/seq/qts sequence: each update will be delivered via only one of the currently active sessions, chosen randomly."

It is compliant if all of the following hold:
- each instance runs **one** main session, so A + B = 2 <= tmp_sessions;
- each session binds its **own** temporary key;
- no instance drops the other's temporary keys while both run.

### 0.5 The production bot probably has tmp_sessions >= 2 (measured, indirect)

The production export counts these Docker log lines by component (measured: `.../upload-20261207/bot-api-20261207/raw/events.jsonl`, `source_counts`): `SessionProxy.cpp: 36`, `Session.cpp: 36`, `SessionMultiProxy.cpp: 1`, `AuthDataShared.cpp: 1`.

What SessionProxy.cpp can print:
- `Loaded tmp_auth_key` (:137);
- `Drop saved tmp_auth_key` (:140);
- `Have tmp_auth_key` (:268);
- one ERROR `Failed to fetch update` (:75) (code).

All except the ERROR exist only with temporary keys.

Why temporary keys imply tmp_sessions >= 2:
- For bots, PFS is on only when `session_count > 1` (code `NetQueryDispatcher.cpp:368-370`).
- The Bot API never sets `use_pfs` (code `BA/telegram-bot-api/Client.cpp:9769-9785`).
- `session_count` comes only from the server's tmp_sessions (code `TD/td/telegram/AuthManager.cpp:1532-1533`, `TD/td/telegram/ConfigManager.cpp:1219-1222`).

The single SessionMultiProxy.cpp line can only be one of two messages:
- `[session_count:N]`, printed only for the main DC's main proxy with N > 1 (code `SessionMultiProxy.cpp:139-141`);
- `Destroy auth key`, printed on logout (code :114). The bot did not log out.

TDLib also has bot-specific branches for `session_count > 1` (code `OnlineManager.cpp:144`, `UpdatesManager.cpp:3063`, `UpdatesManager.cpp:4609`, `MessageEntity.cpp:4664`). So this mode exists for bots.

Stage 0 confirms N from the log text at zero risk.

### 0.6 Patch sizes

- **TDLib:** a draft td-patch 0003 of **+34/-5** in 3 files that no existing patch owns. It compiles with the build flags and 0 warnings (measured: `H/design/0003-hot-handover-sessions.draft.diff`, `H/design/obj/compile.out`, `H/design/obj/watchdog_tu.log`). With the x-options unset it changes nothing.
- **Bot API:** about **+250/-20** (est.), behind `--tdlib-restart-hot-handover`. It hands over only when `getOption("session_count") >= 2`; otherwise today's cold restart runs unchanged.

### 0.7 Expected effect

What the bot should see (est., §8): requests paused about 0.25-0.75 s, new updates paused about 0.3-0.8 s, and nothing lost, duplicated or failed.

Today, measured in `report.txt`: 7 of 7 attempts were cancelled after 30.01-30.05 s. Each attempt froze update delivery for 30 s, and none succeeded.

---

## 1. Facts this design rests on (checked)

| # | Fact | Tag |
|---|---|---|
| F1 | One permanent key carries all sessions of an instance: main (session_count), upload (4/8), download (2/8), download_small (2/8), with one `AuthDataShared` | code `TD/.../NetQueryDispatcher.cpp:239-262` |
| F2 | Every Session has its own random session_id and logs it at WARNING | code `TD/.../Session.cpp:261-269` |
| F3 | Main sessions save their temporary key only if `session_count_ > 1 && is_primary_`; otherwise a saved key is dropped at start | code `SessionMultiProxy.cpp:165`, `SessionProxy.cpp:106, 130-141` |
| F4 | The watchdog sends `auth.dropTempAuthKeys(except = this instance's main keys)` after each key registration and on resyncs | code `TempAuthKeyWatchdog.h:63-131`; doc https://core.telegram.org/method/auth.dropTempAuthKeys "Delete all temporary authorization keys except for the ones specified" |
| F5 | `setNetworkType(None/Other)` closes only TCP connections. The Session, its session_id and in-flight RPCs survive, and queries without an ack are re-checked, not resent | code `TD/td/telegram/StateManager.cpp:34-48`, `Session.cpp:316-330, 679-700` (tdlib-sessions) |
| F6 | invokeWithoutUpdates is documented per connection | doc https://core.telegram.org/method/invokeWithoutUpdates "Invoke a request without subscribing the used connection for updates (this is enabled by default for file queries)."; doc api/updates "Update events are sent to an authorized user into the last active connection (except for connections needed for downloading / uploading files)." / "to start receiving updates the client needs to init connection and call API method" |
| F7 | getDifference by pts/qts returns everything after the state. Channel catch-up is triggered by updateChannelTooLong returned from getDifference | doc api/updates "it's enough to simply store the last known PTS, and request new updates by passing that PTS to getDifference" / "updates.getChannelDifference will be automatically triggered (only for channels that need catching up) by a set of updateChannelTooLong updates that will be returned by the updates.getDifference call." |
| F8 | Unordered updates are applied at once and are not part of a sequence | doc api/updates "If `seq_start === 0`, the updates can be applied: this is a special case for updates that aren't ordered and should just be applied immediately." In the schema, the bot updates updateBotInlineQuery, updateBotInlineSend, updateBotCallbackQuery, updateInlineBotCallbackQuery, updateBusinessBotCallbackQuery, updateBotWebhookJSON(Query), updateBotShippingQuery, updateBotPrecheckoutQuery and updateMessagePoll have no pts/qts. The participant, reaction, boost, business, poll-vote, paid-media, managed-bot, guest and stars-subscription updates have qts (code `TD/td/generate/scheme/telegram_api.tl:382-511`) |
| F9 | For bots, pts/qts are saved at most every 0.05 s; channel pts at once | code `UpdatesManager.cpp:586-621`, `UpdatesManager.h:165` |
| F10 | `setDatabaseEncryptionKey` with the same key reindexes td.binlog in the binlog actor before it answers. The empty key maps to "cucumber" | code `TD/td/telegram/Requests.cpp:2053-2056`, `TD/tddb/td/db/binlog/ConcurrentBinlog.cpp:80-83`, `Binlog.cpp:308-312`; `TdDb.cpp:671-675` (tdlib-sessions) |
| F11 | setOption requests sent before setTdlibParameters are applied before NetQueryDispatcher exists, so before any session | code `TD/td/telegram/Td.cpp:860-873, 914-916` |
| F12 | `getOption` returns internal options such as session_count; internal options are only excluded from updateOption | code `TD/td/telegram/OptionManager.cpp:759-801`, `Requests.cpp:8116-8120` |
| F13 | The TQueue is one per process, keyed by tqueue_id. After a push a Client wakes only its own long poll or webhook | code `BA/telegram-bot-api/ClientParameters.h:38`, `Client.cpp:18839-18850` |
| F14 | The server deduplicates sends by random_id across sessions. TDLib already retries messages.sendMedia RANDOM_ID_DUPLICATE (error 500): 84 delays and 0 failures in the production window | doc api/updates (random_id paragraph); doc `errors.json` (500 RANDOM_ID_DUPLICATE for messages.sendMedia); measured `report.txt` section 04 |
| F15 | The bot is almost never idle. Active requests at 15-s samples were 27, 18, 3, 1, 110, 30, 33. There are about 660k responses in 3.5 h and about 11 sendVideo/s; about 1 URL video every 12 s stays active 20-60 s. So "wait for a quiet moment" designs cannot work | measured `report.txt` sections 01-04 |

---

## 2. The candidate, item by item

| Candidate element | Decision | Why |
|---|---|---|
| Two instances overlapping on one auth key | **Keep, only if tmp_sessions >= 2 and only with 1 main session per instance** | doc datacenter#parallel-sessions (quoted in §0.1) |
| Split sessions inside an instance (a subscribed "updates" session plus wrapped request sessions) | **Reject** | It would be a second main session (doc errors#406). The retiring instance does not need it: wrap all its queries and reconnect (F5, F6) |
| Wrap all ordinary requests in invokeWithoutUpdates | **Only in the retiring instance A** | B must subscribe with its first unwrapped call (F6). The wrapper improves latency only; the design stays correct without it (§7) |
| Copy the database directory after the pts save | **Keep, with a barrier** | A copy at an arbitrary moment can be torn, or can miss the last 0.05 s pts save (F9). Use offline + an empty update pipeline + 0.1 s + `setDatabaseEncryptionKey("")` (F10) |
| B opens the copy: same key, no login | **Keep, with fresh temporary keys** | With 1 main session the temporary key is never saved, and a saved one is dropped (F3) |
| ClientManager routes to B when B is ready, A serves meanwhile | **Change: hold requests during the 0.15-0.25 s cut, then send them all to B at once** | A cannot serve new requests quickly after the cut: its pts is stale, so every result waits up to 0.7 s for gap filling (code `UpdatesManager.cpp:3150-3161`, `UpdatesManager.h:164`). B queues them until it has connected |
| A finishes in-flight requests, then closes | **Keep**. A uses td_api::close, never logOut | logOut destroys the shared key (code `NetQueryDispatcher.cpp:313-333`) |
| Database directories alternate | **Keep**: slot 0 = dir_, slot 1 = dir_/1/, atomic pointer `dir_/db` | TDLib keeps only td[_test].binlog there for bots (code `TdDb.cpp:49-55`, `Client.cpp:9788-9795`). Pointer idea from the botapi-handover prototype |
| Global TQueue helps | **Yes** | F13 |
| Webhook handover without double delivery | **Reuse the existing pause** | A's WebhookActor is paused (no deliveries in flight) and hung up at retirement. B gets the restore query at creation (code `ClientManager.cpp:478-489`). Transferring the actor live would cost about 40 lines (est.); deferred |

---

## 3. The design in one page

```
t0  ClientManager: start_restart -> Pausing (getUpdates held; other methods -> A)
    A: answer the parked long poll; pause the webhook; getOption("session_count") -> hot iff >= 2
t1  A Paused -> ClientManager Draining (ALL requests held) -> A.continue_restart
    A: setNetworkType(None)                                   [A stops receiving]
    A: wait 0.1 s and until pending_updates_ and new_*_queues_ are empty
    A: setDatabaseEncryptionKey("")                           [binlog barrier: complete, compacted, synced]
    A (scheduler 10): copy td.binlog -> other slot (tmp + sync + rename); write db pointer (tmp + sync + rename + dir fsync)
    A: setOption(xkeep_temp_auth_keys=true), setOption(xinvoke_without_updates=true), is_retired_ = true (gate on),
       hang up the paused WebhookActor, setNetworkType(Other), state Draining(retired), resolve P2
t2  ClientManager (P2 ok, A retired): old_client_ = A; client_ = B (successor, opens the pointer slot);
    B gets the webhook restore query; all held requests -> B (FIFO); restart counted; state None
    B: options xsingle_main_session=true, xkeep_temp_auth_keys=true, xinvoke_without_updates=empty; authorized from
       the binlog within ms; queued requests wait for its connection (PFS handshake); getDifference from the cut
t3  A: finishes its in-flight requests (wrapped, not subscribed, gate on); closes when idle or at the drain deadline
t4  ClientManager: A hangs up -> B.on_predecessor_closed -> setOption(xkeep_temp_auth_keys=empty)
    -> B's watchdog drops A's stale temporary key within 5 s; malloc_trim; the next restart may start
```

The cut is **irreversible** after the pointer write. A never resumes receiving updates.

| Event | Handling |
|---|---|
| Any failure before the pointer write | `cancel_restart`: network back on, nothing changed |
| B fails | A new B is created from the pointer slot on the next request |
| Process crash | The process resumes from the pointer slot |

---

## 4. TDLib td-patch 0003-hot-handover-sessions (draft, +34/-5, compiled)

The full diff is in `H/design/0003-hot-handover-sessions.draft.diff`. The files are not owned by 0001 or 0002 (code `BA/td-patches/*.patch` headers). With the x-options unset, the behaviour is identical to today.

### 4.1 `NetQueryDispatcher.cpp:364-370, 245` (+5/-2)

```cpp
int32 NetQueryDispatcher::get_session_count() {
  if (G()->get_option_boolean("xsingle_main_session")) {
    return 1;  // leave room for the main session of the other TDLib instance of the bot during a hot handover
  }
  return max(narrow_cast<int32>(G()->get_option_integer("session_count")), 1);
}
bool NetQueryDispatcher::get_use_pfs() {
  return G()->get_option_boolean("use_pfs") || G()->get_option_integer("session_count") > 1;
}
// is_premium (upload/download session counts) also reads the raw session_count
```

Effects:
- **Budget:** A + B = 2 <= tmp_sessions.
- **PFS stays mandatory:** it follows the raw tmp_sessions (doc datacenter).
- **No saved temporary key:** with one main session, persist is false (F3). B never reuses A's key and creates its own (doc datacenter: "must generate a new temporary auth key").
- **Unchanged paths:** the bot branches for `session_count > 1` read the raw option and are unchanged (code §0.5).

### 4.2 `Session.cpp` `connection_send_query` (1123-1176) (+25/-3)

While `xinvoke_without_updates` is set:
- every query except `auth.bindTempAuthKey` is prefixed with `invokeWithoutUpdates#bf9459b7`;
- a gzipped body becomes `gzip_packed#3072cfa1` inside the wrapper;
- the decision is made at send time, so resends after reconnects are wrapped too.

On the wire this gives invokeWithLayer(initConnection(invokeAfterMsg(invokeWithoutUpdates(q)))).

Evidence: prototype and byte test by tdlib-sessions, 20/20 (measured: `H/tdlib-sessions/proto/wrap_test.out`). My version adds the bind exception and compiles (measured: `H/design/obj/compile.out`).

### 4.3 `TempAuthKeyWatchdog.h` `timeout_expired` (+4)

```cpp
if (G()->get_option_boolean("xkeep_temp_auth_keys")) {
  // another TDLib instance of the bot uses its own temporary keys during a hot handover
  return set_timeout_in(RESYNC_DELAY);
}
```

This postpones `auth.dropTempAuthKeys` while both instances run. Without it:
1. B's first sync deletes A's temporary key.
2. A gets -404 and regenerates its key in a new session (code `Session.cpp:627-631`).
3. A resends its in-flight queries in that new session.
4. A's watchdog then deletes B's key, and the cycle repeats.

Compile check: measured, `H/design/obj/watchdog_tu.cpp` and `.log`.

### 4.4 Optional `UpdatesManager.cpp:3161` (+1/-1, est.)

While wrapped, use a 0.001 s gap timeout. A's own send results then complete after one getDifference RTT instead of up to 0.7 s.

### 4.5 CMake guard

Add a CMake guard (+8, est.) like the 0002 check (code `BA/CMakeLists.txt:44-60`). Without 0003 the x-options are ignored silently, A and B would open 2N main sessions, and the key would be lost.

---

## 5. Bot API changes (per site; totals about +250/-20, est.)

The per-site table is in the structured `code_sites`. The main blocks:

- **Guard** (Client.cpp `restart` 8647-8672 + callback): `getOption("session_count") >= 2` and the flag. Otherwise the cold path runs, byte-for-byte as today.
- **Cut** (Client.cpp `check_restart` 8702-8776, `on_restart_network_disabled` 8778-8791, new `on_restart_database_saved` / `on_restart_database_copied`): reuses GoingOffline/Offline (0.1 s instead of 0.5 s in hot mode), then barrier, copy, pointer and retirement.
- **Slots and pointer** (Client.cpp `start_up` 8945, setTdlibParameters 9790, options 9769-9785):
  - `database_directory_` alternates;
  - cert.pem, `files_dir_` and the logout rmrf stay at `dir_`;
  - TDLib's storage scanner ignores `1/` (code `FileStatsWorker.cpp:141`, `FileLoaderUtils.cpp:255-257`, from botapi-handover).
- **Switch at P2** (ClientManager.cpp `on_restart_closing` 434-443 → `finish_restart` 464-497): `finish_restart` already creates the Client, restores the webhook and sends the held queries. The Starting state and the unretire path of the prototype are gone.
- **Two instances per bot** (ClientManager.h/.cpp `create_client_actor`, `raw_event`, `hangup_shared`, `close`, stats guards): uses a link-token bit, as in the prototype (Container ids keep the low 8 bits for the type; code `TD/tdutils/td/utils/Container.h:118-146`).
- **Gate, dedup and wakeup** (Client.cpp `add_update_impl` 18809-18856, `add_message_update` 18871, `ClientManager::wakeup`): see §7.
- **Safety:**
  - a retired instance, or a successor that is not yet authorized, never runs the destructive logout cleanup (Client.cpp:10389);
  - one handover at a time while A drains (ClientManager.cpp `check_restarts` 288-310);
  - B releases the temporary-key hold only after A has closed.

Reused unchanged:
- restart selection, cooldown and backoff;
- `restart_queries_` with its limits;
- Pausing: long-poll answer, webhook pause, generations and deadline;
- `WebhookActor` pause and hangup;
- the webhook restore builder;
- BotStatActor and BotMetrics (two instances add up per bot; code `BotMetrics.cpp:133-148`).

---

## 6. Handover state machine

### 6.1 ClientManager (per bot)

| State | Routing | Events |
|---|---|---|
| None | → client_ | `check_restarts` → **Pausing** |
| Pausing | getUpdates held; others → A | P1 ok → **Draining** (+ A.continue_restart). P1 error → None (cancel: held → A, backoff 300 s × failures) |
| Draining | all held (<= 10000, then 429) | P2 ok and `A.is_retired()` → hot switch: `old_client_ = A`; create successor B; webhook restore → B; held → B FIFO; restart counted → **None** (A draining). P2 ok and not retired → **Closing** (cold, unchanged). P2 error → None (cancel) |
| Closing | all held | cold path unchanged |
| (A draining, overlaps None) | → B | A hangs up → B.on_predecessor_closed, malloc_trim, `restarting_client_id_ = 0`. B hangs up → keep the record; the next request creates a successor on the pointer slot. Shutdown → close both; erase when both are gone |

### 6.2 Client A (old instance)

| State | Action | Exit |
|---|---|---|
| Pausing | Answer the long poll. Pause the webhook. Hot: wait for the getOption answer, not for 0 active requests | Deadline (drain timeout) → cancel. Ready → **Paused** (P1 ok) |
| Paused | Wait | continue_restart → Draining |
| Draining (hot, not retired) | Immediately setNetworkType(None) | → **GoingOffline** (5 s timeout) |
| GoingOffline | Wait for the answer | ok → **Offline**. Error or timeout → cancel (network on) |
| Offline (hot) | After 0.1 s: `pending_updates_` and the 5 `new_*_queues_` must be empty, else re-check every 50 ms | Deadline → cancel. Empty → send the barrier → **Retiring** |
| Retiring | Barrier answer → copy and pointer on scheduler 10 → set the two x-options, `is_retired_`, dedup entry, webhook hangup, network on, deadline = now + drain timeout, P2 ok | Any error → cancel (network on, A unchanged) → **Draining(retired)** |
| Draining (retired) | Gate on. Serves only in-flight work | Idle (own queues and handlers empty) or deadline → td_api::close → **Closing** → stop → hangup |
| cancel while retired | Only from close/logOut/Closing (A closes anyway) | No unretire. No network or webhook change. `restart_promise_` already resolved |

### 6.3 Client B (successor)

- Created with `is_successor`, on the pointer slot.
- Options at WaitTdlibParameters: `xsingle_main_session=true`, `xkeep_temp_auth_keys=true`, `xinvoke_without_updates=empty`. They are applied before any session (F11).
- Authorized from the binlog, then processes the held queries. Its first network call subscribes it; TDLib injects getDifference on `new_session_created` (code `Session.cpp:703-714`).
- `on_predecessor_closed` → clear `xkeep_temp_auth_keys` → the watchdog syncs at most 5 s later.

### 6.4 Timeouts

| Timeout | Value |
|---|---|
| `RESTART_CHECK_INTERVAL` | 0.05 s |
| `RESTART_NETWORK_TIMEOUT` | 5 s |
| `RESTART_HOT_OFFLINE_DELAY` | 0.1 s, new (>= 2 × `MAX_PTS_SAVE_DELAY`) |
| `--tdlib-restart-drain-timeout-seconds` | bounds Pausing + cut, and separately A's lifetime after retirement. Recommend 300 in hot mode; in-flight sendVideo reached 60.9 s (measured `report.txt`) |
| Watchdog postponement | 5 s |
| Dedup entry TTL | 24 h after A closes |
| Held queries | fail after drain timeout + 120 s (unchanged) |

---

## 7. Cut protocol and exactly-once argument

### 7.1 Invariants

**I1. Snapshot = the cut S.**
- A is offline. Its update pipeline is empty after the offline wait, so every update A received is in the TQueue.
- No pts change happens after network-off except for data already received. Saves run at most 0.05 s after a change (F9); channel pts are saved at once.
- After 0.1 s the barrier makes td.binlog complete and synced (F10), and the copy is that file.
- The pointer moves to the copy before A sends any further query.
- The binlog is not written by A between the barrier and the copy, except by its own timers (est.).

**I2. Gate in A after S** (add_update_impl):

| Update type | Action in A | Why |
|---|---|---|
| Common-box messages (private chats, basic groups) and every qts type: poll_answer, (my_)chat_member, chat_join_request, boosts, reactions, business_*, purchased_paid_media, managed_bot, guest, subscription | **drop** (counted as Filtered) | B's getDifference from S returns them by pts/qts (F7) |
| Unsequenced types: inline_query, chosen_inline_result, callback_query, custom_event/query, shipping_query, pre_checkout_query, poll, stop_message_draft | **forward**, then wake B through ClientManager | Delivered to one session only and not recoverable by getDifference (F8, doc "chosen randomly") |
| Channel-box messages: message/edited_message in supergroups, channel_post/edited_channel_post | **forward through the shared dedup set** | A may receive a few of them after S: pushes that were in flight at the toggle are resent to the same session (doc mtproto/description: "the server will resend not-yet acknowledged content-related messages to a new connection"). A also gets them from its own getChannelDifference for its send results. B gets them by push, by updateChannelTooLong or by its gap logic. Without dedup they would be duplicated or late |

**I3. B from S.** getDifference returns every common/qts update after S (F7). This includes outgoing service messages produced by A's in-flight requests, which the Bot API forwards (code `Client.cpp:19263-19308`); A dropped them, so they are delivered exactly once. Channel-box updates pass the dedup set, keyed by `chat_id message_id edit_date`: insert during the overlap (A and B), then check-and-erase in B.

**I4. TQueue delivery.** Pre-cut updates already in the TQueue are untouched. A answered the long poll at Pausing. The webhook was paused with nothing in flight and hung up before B's WebhookActor started from the TQueue head. TQueue offsets are global (F13).

**I5. Requests.** Every HTTP query lives in exactly one Client:
- A until P1;
- held between P1 and P2;
- B after P2.

A answers its own in-flight queries. A never logs out. A's in-flight sendMedia continues in the same MTProto session across the toggle (F5), so no RANDOM_ID_DUPLICATE side effects are introduced. TDLib already retries that error as a delay (F14).

**I6. Budget.** At most 2 instances per bot, each with at most 1 main session. So at most 2 concurrent main sessions, each with its own temporary key, and at most 2 <= tmp_sessions. The guard forbids the overlap if the raw `session_count < 2`.

File sessions double during the overlap (8+8+8 per instance). TDLib already runs 8 upload sessions to the home DC's non-media addresses in production without the error (code `NetQueryDispatcher.cpp:247-256`; measured: no AUTH_KEY lines in the export). So the server evidently does not count file sessions (est.). The soak test checks this.

**I7. Latency.** If the wrapper unsubscribes A's new connection, which is per-connection semantics (F6; E4 checks it), then after S pushes go only to B and the gate rarely acts.

If E4 shows per-session semantics instead, the design stays **correct**. But about half of the common/qts pushes would reach A during its drain, and B would fetch them after up to 0.7 s of gap wait. That is still fractions of a second, but slower.

If E4c shows that a session's queued pushes are **not** delivered to an unsubscribed reconnecting connection, use the **make-before-break** order (+10 lines, est.):
1. A reconnects unwrapped after S, with the gate on.
2. When B reports connectionStateReady, A sets the wrapper and toggles the network once more.

This keeps a subscribed connection at all times.

### 7.2 Residual cases (documented)

- **Duplicates after a crash.** A pts-save lag of at most 0.05 s exists only for crashes.
- **Updates pushed while nothing is subscribed.** In the cut window of about 0.1-0.5 s (est.), updates go to Telegram's storage: pts/qts ones are recovered by B; unsequenced ones depend on the server, as in every cold restart or process restart today, where the window is longer.
- **Stale allowed_updates in A.** If the bot changes allowed_updates through B during A's drain, A filters its forwarded updates by its old mask (est., negligible).

---

## 8. What the bot observes (polling bot; est. unless marked)

| Interval | Duration |
|---|---|
| Pausing | <= 0.05 s poll + the getOption round trip (ms) |
| Cut | network-off answer (ms) + 0.1 s + barrier (est. 5-30 ms) + copy and pointer with fsync (est. 5-30 ms) ≈ 0.12-0.2 s |
| B open from the binlog | ms (measured offline: 'Logged in' 7 ms after the restart started, botapi-handover `hot_test.log`) |
| B connect | PFS DH + bindTempAuthKey + initConnection ≈ 3-5 RTT ≈ 0.1-0.5 s |

- **Requests:** held from P1 to P2 (about 0.15-0.25 s), then queued in B until it connects. Maximum pause about 0.25-0.75 s.
- **Updates:** the TQueue backlog is served by B right after its authorization. New updates arrive after B's getDifference, a maximum pause of about 0.3-0.8 s.
- **A's in-flight requests:** + about 0.15 s offline, + up to 0.7 s gap fill (1 RTT with §4.4).
- **Webhook bots:** additionally wait until the bot's handler answers the in-flight deliveries (existing pause).
- **Unchanged guarantees:** no failed request, no new login, webhook and allowed_updates kept.

**Live pass target:** request and update pause <= 1.0 s.

---

## 9. Failure handling

| Failure | Result |
|---|---|
| Guard false (N < 2, flag off, getOption error) | Cold restart, unchanged |
| Pausing deadline, setWebhook/logOut/close during Pausing | Existing cancel paths; A continues |
| setNetworkType(None) fails or times out (5 s) | cancel, network on |
| Pipelines not empty before the deadline | cancel |
| Barrier error, copy error, pointer write error | cancel; pointer unchanged; a stray copy in the other slot is harmless and overwritten next time |
| B fails to initialize | Record kept; the next request creates a successor on the pointer slot; A finishes |
| B gets 401 before authorization (broken copy) | Cleanup guard prevents the rmrf of the shared directory; recreate as above (est., rare) |
| A exceeds the drain timeout | A closes; its remaining requests get the existing closing error (only for requests longer than the drain timeout) |
| logOut/close after the switch | Reach B. B's logOut destroys the key; A then gets 401, and its cleanup is skipped because it is retired; both close |
| Shutdown during the drain | Close both; the record is erased when both are gone |
| SIGKILL at any moment | Restart opens the pointer slot. Before the pointer write that is A's state; after it, the cut or B's later state. The TQueue binlog is intact |
| Power loss | Pointer, copy and directory are fsynced. The binlog and TQueue durability are as today (lazy sync) |
| Downgrade to a binary without the patch while db=1 | Would open the stale root slot. Document it, or normalize on a clean close (+6, est.) |

---

## 10. Metrics and logs

Log lines (WARNING):
- `Hand over bot <id> to a new TDLib instance: cut in <s> s`;
- `Retired TDLib instance of bot <id> closed after <s> s: <n> active requests finished, <d> updates dropped, <f> forwarded, <k> duplicates skipped`;
- `Cancel graceful restart ...` (existing).

Existing metrics count the restarts. `tgbotapi_bot_updates_total{result="filtered"}` includes the gate's drops.

Alert on any `AUTH_KEY_`, `Logging out`, `Invalidate main key`, `Destroy auth key`, `Truncate` or `CRC` line.

---

## 11. Test plan

### 11.1 Offline (no network)

- **Regression:** the 18 existing scenarios with the flag off, and again with the flag on but no session_count (guard false → cold). Both must pass unchanged (code `BA/test/restart/restart_test.py`; measured with the prototype: `H/botapi-handover/proto/cold_regression.log`).
- **New scenarios** (fake session_count = 4 written by fake_auth):
  - `hot_inflight`: a hanging request does not block; requests during the handover have max latency below 100 ms offline; pointer flips.
  - `hot_polling_pending`: 2 handovers; every queued update exactly once and in order.
  - `hot_long_poll`.
  - `hot_webhook`: 200 updates, 10 connections, handler calls the API, 3 handovers; no duplicates or losses.
  - `hot_cut_failures`: inject at each step: network timeout (test hook), barrier error, read-only target directory, pointer error. Each must cancel with A unchanged and the pointer unchanged.
  - `hot_kill_*`: SIGKILL in each phase, then restart; must authorize from the pointer slot with no TQueue loss.
  - `hot_shutdown`, `hot_close`.
  - `hot_restart_all` with 3 bots: serialized.
  - `hot_successor_failure`: inject a B init error; the successor is recreated on the next request.
  - `hot_guard`.
  - `hot_single_session`: Session log names have no `#i`, `for temp auth key` appears, and there is no `[session_count` warning (this also proves 0003 is in the binary).
- **Unit tests:**
  - every UpdateType is classified, and the table matches the telegram_api.tl origin (pts/qts/none);
  - dedup: insert and check during the overlap, check and erase after, TTL, reset at the next handover;
  - wrapper bytes (`wrap_test`, 20/20).
- **Docs:** `test_docs.py` (README option table).

Not possible offline (VERIFICATION.md): receiving updates from TDLib, the gate on real updates, getDifference, the watchdog, PFS handshakes. These are covered by the live tests.

### 11.2 Live

See the `live_tests` field and §12.

---

## 12. Live experiment protocol (owner's server, two test bots)

### 12.1 Setup

- **Roles:**
  - T = bot under test, served by a separate test container of the patched image;
  - P = poster bot, using the official `api.telegram.org`, so that it does not depend on the server under test;
  - U = the owner's account, for manual DMs and button presses;
  - C = channel where P and T are admins;
  - optional G = supergroup with Bot-to-Bot mode.
- T must be logged out from the cloud Bot API before it runs locally (doc https://core.telegram.org/bots/api#logout).
- **Server options:** `--tdlib-restart-hot-handover --tdlib-restart-drain-timeout-seconds=300 --http-stat-port=... --http-stat-token=...`, verbosity 2.
- **TDLib logs:** an RTMIN+1 memory-log dump after each block (code `BA/telegram-bot-api/telegram-bot-api.cpp:161, 727-729`). For E4, verbosity 4 on T's container.

### 12.2 Rates (below documented limits)

- P posts `#<n> t=<unix_ms>` every 5 s, plus 4 burst posts per handover at -0.2, +0.05, +0.15 and +0.4 s around the trigger. That is at most 16 per minute in C, below the 20 messages per minute per group (doc https://core.telegram.org/bots/faq).
- T's load:
  - sendVideo by URL to C every 20 s, from the owner's throttled HTTP server, so that Telegram answers POSTPONED_TIMEOUT for 20-60 s;
  - sendChatAction to U every 0.3 s;
  - sendMessage to U every 2 s;
  - editMessageText of one status message every 5 s;
  - answerCallbackQuery for each callback.
- U: when the harness prints `NOW`, 0.3 s after a trigger, send `m<k>` and press the inline button `b<k>`. About 1 in 5 handovers is marked, so the manual workload stays reasonable.
- Triggers: `curl -f -H "Authorization: Bearer <token>" 'http://127.0.0.1:<stat port>/?restart=<T id>'` every 60 s.

### 12.3 What to log

- harness trigger times;
- P: seq, message_id, send time;
- T's consumer (getUpdates, timeout 25, all types): update_id, type, chat, message_id, text/data, date, edit_date, receive time;
- T's load generator: method, marker, start, end, HTTP code, message_id;
- P's getUpdates as an observer of T's channel posts (each caption marker exactly once);
- the server log lines above;
- metrics every 5 s;
- `ls <dir>/<token>/ <dir>/<token>/1/` and `cat db` every hour.

### 12.4 Pass criteria

Per handover and overall:
1. Every `#n` exactly once, in order.
2. Every `m<k>` and `b<k>` exactly once.
3. Every sendVideo returns HTTP 200, with exactly one channel message per marker.
4. 0 request errors.
5. Max request pause and max update pause <= 1.0 s; p99 request latency <= baseline + 0.5 s.
6. 'Handed over' count equals the number of triggers; 0 'Failed to restart'.
7. 0 forbidden log lines (§10); no new login.
8. A closes before the drain timeout; RSS returns to baseline.

**Abort** at the first `AUTH_KEY_*` or logout: remove the flag and keep the evidence.

Optional negative control on a disposable third bot only: two unpatched instances on copies. It shows how fast the server enforces the rule, and it costs that bot its key.

---

## 13. Stages and decision gates

See the `stages` field. The gates:
- G0 after Stage 0: N >= 2 for the production bot, and for T or another available bot.
- G1 after Stage 1: E1 is clean; E4 picks the cut order and confirms the latency.
- G2 after the offline suite: green.
- G3 after L1-L4: green.
- Then the canary, then the default for bots with N >= 2.

---

## 14. Risks (highest first)

1. **Budget assumptions wrong.** The server might count file sessions, or count differently, and detection may be delayed. Mitigation: 24 h soaks, a single main session, the guard, and the abort criteria.
2. **Missing patch.** Without 0003 the x-options are ignored and the overlap is fatal. Mitigation: the CMake check and the `hot_single_session` test.
3. **Bots with tmp_sessions <= 1** get no improvement (the guard keeps them cold).
4. **Lower main-session throughput.** One main session instead of N. Measure it in E1. Variant: cap at N/2 and add one line to never save temporary keys (est.).
5. **Subscription per session.** Gives the I7 latency fallback.
6. **Unsequenced updates in an unsubscribed window.** Same exposure as today, with a smaller window; the make-before-break order is the contingency.
7. **Maintainers say "Binlog copying ... has unpredictable effects".** tdlib/td#3199, quoted via a summarizer. Mitigated by the barrier, a quiescent snapshot and alternating slots; residual risk is covered by the soak tests.
8. **Memory and drain length.** Two instances during the drain; A's requests longer than the drain timeout fail.
9. **Webhook bots** keep the existing pause delay.
10. **Delayed watchdog sync in B** drops B's file-session temporary keys once. Uploads and downloads re-handshake and resend their parts; both are idempotent (est.).
11. **tmp_sessions drops to 1 during an overlap.** A short window above the limit (est., rare).
12. **Downgrade with db=1** (§9).

## 15. Open questions

1. N for the production bot and the test bots, and whether it is stable.
2. Subscription per connection or per session.
3. Are a session's queued pushes delivered to an unsubscribed reconnect?
4. Are unsequenced bot updates ever returned by getDifference?
5. Does T receive P's channel posts?
6. Server rules for updateChannelTooLong after the cut.
7. Do file sessions count toward tmp_sessions?
8. Live connect time of B with PFS.

## 16. Files

- `H/design/0003-hot-handover-sessions.draft.diff`, the draft TDLib patch: +34/-5, 3 files.
- `H/design/obj/compile.out`: Session and NetQueryDispatcher, rc 0, 0 warnings.
- `H/design/obj/watchdog_tu.cpp` and `.log`: header compile check, 0 warnings.
- Reused evidence:
  - `H/botapi-handover/hot-handover-prototype.diff`, `proto/hot_test.log`, `proto/cold_regression.log`;
  - `H/tdlib-sessions/proto/session-wrap.diff`, `wrap_test.out`;
  - `H/official-docs/pages/` (api_datacenter.md lines 59-91, api_errors.md lines 162-170, api_updates.md lines 8-10, 32, 333, 356-358, errors.json).
- Production data: `.../upload-20261207/report.txt`, `bot-api-20261207/raw/events.jsonl` (untrusted, read only).

Nothing in `/home/user/telegram-bot-api`, `src-pr3` or `build-pr3` was modified.


## Structured fields

### feasible

yes-with-conditions. The official rules allow two TDLib instances of one bot to overlap only as "bot parallel sessions" of a single authorization. The concurrent main sessions on the home DC must stay at or below tmp_sessions, which defaults to 1, and each of them must bind its own PFS temporary key. If a client breaks this, the server answers AUTH_KEY_DUPLICATED, ends all sessions and invalidates the auth key. In this fork the logout that follows also erases the bot's webhook record and deletes its database and files directories (Client.cpp:10389-10402). That is exactly the "the session gets kicked or deleted" outcome the owner feared. So the candidate as stated is unsafe: two instances with TDLib's normal session set, on a byte copy of the database that carries the old temporary key, each one dropping the other's temporary keys. The in-instance split into a separate "updates session" is never needed and is itself a second main session. The handover becomes compliant only for bots that Telegram grants tmp_sessions >= 2, and it needs three changes. First, a TDLib patch of 34 lines (drafted; compiles with 0 warnings) that caps each instance at one main session, so A + B = 2 <= tmp_sessions, keeps PFS on, never saves or copies the temporary key, postpones auth.dropTempAuthKeys while both instances run, and wraps the retiring instance's queries in invokeWithoutUpdates. Second, a Bot API handover behind a flag that hands over only when getOption("session_count") >= 2 and otherwise runs today's cold restart. Third, an exact cut protocol. The production export points to tmp_sessions >= 2 for the production bot, but this is indirect: it has 36 SessionProxy.cpp lines whose only possible messages are about temporary keys, and 1 SessionMultiProxy.cpp line that can only be "[session_count:N]" or "Destroy auth key". Stage 0 must confirm this from the log text, at zero risk. Bots with tmp_sessions <= 1 cannot be hot-handed-over within the rules, and the guard keeps them on the cold path.

### summary

Verdict: the candidate design (two full TDLib instances on a byte copy of one bot database) is forbidden by the official docs unless Telegram grants the bot tmp_sessions >= 2. Breaking the rule gives AUTH_KEY_DUPLICATED: the auth key is invalidated, and in this fork the logout that follows erases the webhook record and deletes the bot's directories. The production export suggests the production bot already has tmp_sessions >= 2: PFS-only TDLib log lines appear (SessionProxy.cpp x36, SessionMultiProxy.cpp x1), while the Bot API never enables PFS itself. Stage 0 confirms this from the log text at zero risk.

The design is a budgeted "hot handover":
- TDLib td-patch 0003 (+34/-5 in 3 files that no other patch owns; the draft compiles with 0 warnings):
  - one main session per instance, so A + B = 2 <= tmp_sessions;
  - PFS kept from the raw option;
  - temporary keys never persisted, so B never reuses A's key;
  - auth.dropTempAuthKeys postponed while both instances run;
  - invokeWithoutUpdates on every query of the retiring instance.
- Bot API patch behind --tdlib-restart-hot-handover (about +250/-20, est.):
  - The bot is handed over only if getOption("session_count") >= 2; otherwise today's cold restart runs unchanged.
  - The cut: A goes offline for 0.1 s once its update pipeline is empty. setDatabaseEncryptionKey("") serves as a binlog barrier. td.binlog is copied into the other slot, and an atomic pointer file is switched to it.
  - A then retires and comes back online wrapped and gated: it drops pts/qts updates, which B fetches by getDifference from the cut, and forwards unsequenced updates (callbacks, inline queries, polls) plus channel and supergroup messages through a shared dedup set.
  - ClientManager creates B on the pointer slot right away and sends it all held requests. A finishes its in-flight requests (sendVideo by URL, 20-60 s) and closes.
  - B may drop A's stale temporary keys only after A has closed.

The cut is irreversible. If B fails, a new B is created from the pointer slot. A process crash at any moment resumes from the pointer slot.

What the bot should see (est.): requests paused about 0.25-0.75 s, new updates about 0.3-0.8 s, nothing lost, duplicated or failed. Today each failed attempt freezes updates for 30 s, 7 times a night, with 0 successful restarts.

Stages:
- 0: live experiments without code changes, including the tmp_sessions checks and a cold-restart baseline with numbered posts, DMs and button presses.
- 1: the TDLib patch plus single-instance live checks of the session budget and invokeWithoutUpdates semantics.
- 2: the Bot API handover.
- 3: the offline suite, 24 h live soaks with two test bots, then a production canary with abort criteria.

Bots with tmp_sessions <= 1 stay on the cold restart. For them, only a separate random_id-replay redesign could meet the requirement.
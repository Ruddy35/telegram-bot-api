Raw output of the agent, kept as evidence. Paths: `TD/` = `td/` with td-patches 0001 and 0002, `BA/` = the repository root, `H/` and `P/` = the temporary working directory of the research (not kept); the final design is `docs/hot-handover/README.md`.


# tdlib-sessions: how TDLib sessions work, and the smallest TDLib patch for split sessions and a retiring mode

Label: tdlib-sessions. Code is src-pr3/td (TDLib with patches 0001 and 0002). Prototype files are in `<scratch>/handover/tdlib-sessions/`. Copies of the official pages, downloaded on 2026-12-07, are in `.../tdlib-sessions/web/*.txt`. Every claim is tagged code (file:line), doc (URL + quote), measured (file) or est.

## Verdict first

**1. The official docs forbid the core of the candidate design.** The candidate has two TDLib instances working on one copied database, so two main sessions on one auth key at the same time. Telegram's docs say this is punished by AUTH_KEY_DUPLICATED, and that error also invalidates the key, unless the server grants `tmp_sessions` > 1.

- doc https://core.telegram.org/api/errors (406 section):
  - "An exception to this is the AUTH_KEY_DUPLICATED error, which is only emitted if any of the non-media DC detects that an authorized session is sending requests in parallel from two separate TCP connections, from the same or different IP addresses."
  - "In other words, the main connection to a non-media DC normally permits only a single MTProto session: opening additional parallel main sessions (i.e. multiple session_ids over the same authorization key, or multiple TCP connections to the main DC) is what triggers this error."
  - "If the client receives an AUTH_KEY_DUPLICATED error, the session was already invalidated by the server and the user must generate a new auth key and login again."
  - "Dedicated file transfer sessions on media DCs are exempt and may always be opened in parallel."
- doc https://core.telegram.org/api/datacenter#parallel-sessions:
  - "The client must not open more concurrent sessions towards the home DC than the number specified in tmp_sessions (which defaults to 1 if the flag is absent), otherwise the server will terminate all sessions an AUTH_KEY_DUPLICATED error, which will also invalidate the authorization key, forcing the user to log in again."
  - "Respecting tmp_sessions (using a single main session when it is absent or ≤ 1) is therefore mandatory".
- doc https://core.telegram.org/api/errors.json: AUTH_KEY_DUPLICATED means "Concurrent usage of the current session from multiple connections was detected, the current session was invalidated by the server for security reasons!"
- Field evidence:
  - tdlib/td#897 has TDLib logs "getConfig failed: [Error : 406 : AUTH_KEY_DUPLICATED]" and "updates.getDifference error: [Error : 406 : AUTH_KEY_DUPLICATED]".
  - tdlib/td#701 shows `updateServiceNotification` type AUTH_KEY_DROP_DUPLICATE, text "Authorization error. Use the "Log out" button…".
  - Telethon's errors.csv (third party) says the key "was used under two different IP addresses simultaneously, and can no longer be used".

**2. What the docs do not settle: how the server tells a "main" session from a "file" session.** TDLib already runs many parallel sessions on the home DC's ordinary addresses, all on the same permanent key, and they do not trigger the error.

- code NetQueryDispatcher.cpp:239-262: one `AuthDataShared` is shared by `main` (1 session), `upload` (4 or 8), `download` and `download_small`.
- code NetQueryDispatcher.cpp:254-256: the upload group has `allow_media_only=false`.
- code DcOptionsSet.cpp:75 skips media-only addresses unless allowed.
- code FileUploader.cpp:282-285: uploads go to `DcId::main()` with type `Upload`.

So the detector must classify by what a session does: file methods, which per the docs never subscribe. Whether sessions whose every request is wrapped in invokeWithoutUpdates are also exempt is undocumented. It is the most important live test (E3 below), and it can only be run with a throwaway bot.

**3. If wrapped-only sessions are exempt, the TDLib patch is one file, about 25 lines.** It is Session.cpp only (+24 −3 lines), switched by a custom `x`-option. Everything else uses existing td_api calls. The "split sessions inside an instance" part of the candidate is not needed (§2, §5).

**4. If they are not exempt, any same-key overlap is impossible.** The alternatives are in §5.4. The cheapest one keeps the current design (no overlap) and fixes the drain itself.

## 1. Which session sends what, how updates arrive, is_main, PFS (Q1)

**Session groups per DC.** code NetQueryDispatcher.cpp:239-262. The session counts are set at :245-248:
- `upload` is 8, or 4 on DC2/DC4.
- `download` and `download_small` are 2 each.
- All three become 8 if `is_premium` or `session_count` > 1.

Each group is a `SessionMultiProxy` with these flags:
- `main`: `is_primary=true`, `is_main = (raw_dc_id == main_dc_id_)`, `session_count` sessions. It runs on the main-session scheduler.
- `upload`: `is_media`, not media-only.
- `download` and `download_small`: `allow_media_only` (media-only addresses are preferred, DcOptionsSet.cpp:132-134).

**Dispatch by `NetQuery::Type`.** code NetQueryDispatcher.cpp:178-196, enum at NetQuery.h:54.
- `Common`, which is every API call, goes to main.
- `Upload` comes only from FileUploader.cpp:282-285.
- `Download` and `DownloadSmall` come from FileDownloader.cpp:148 and :377, FileGenerateManager.cpp:229 and GroupCallManager.cpp:87 and :126.

**Choosing a session inside a group.** code SessionMultiProxy.cpp:39-65: the session is picked by `session_rand`, otherwise the least-loaded one.

**Every Session uses its own random session_id.** code Session.cpp:261-265. It is logged as WARNING "Generate new session_id … for main DC" (:267-269).

**How pushes arrive.**
1. `SessionConnection::on_packet` handles anything that is not a result: `check_update`, then `callback_->on_update` (SessionConnection.cpp:552-569).
2. `Session::on_update` rejects only CDN sessions (Session.cpp:859-869).
3. `SessionCallback::on_update` parses `telegram_api::Updates` and calls `send_closure_later(G()->td(), &Td::on_update…)` (SessionProxy.cpp:70-78).
4. `Td::on_update` (Td.cpp:394-413) calls `UpdatesManager::on_get_updates`. For bots it also calls `online_manager_->set_is_bot_online(true)`. If a push fails to parse, a bot calls `update_mtproto_header()`, which re-creates all sessions.

So TDLib would accept pushes from any session. Media sessions get none because the server never subscribes them:
- doc https://core.telegram.org/api/updates: "Update events are sent to an authorized user into the last active connection (except for connections needed for downloading / uploading files)."
- doc https://core.telegram.org/method/invokeWithoutUpdates: "Invoke a request without subscribing the used connection for updates (this is enabled by default for file queries)."
- doc https://core.telegram.org/api/updates: "So to start receiving updates the client needs to init connection and call API method".

Subscription is described per **connection**.

**Pushes with parallel sessions.** doc api/updates and api/datacenter: "each update will be delivered via only one of the currently active sessions, chosen randomly". So a second subscribed instance would steal part of the pushes.

**What `is_main_` changes.**
- It registers temp keys with `TempAuthKeyWatchdog` (Session.cpp:255-257 and the handshake at :1412-1414).
- `on_connected`/`on_closed` drive the `ConnectionManager` token, which is TDLib's connection state (:559-563, :622-624).
- `on_new_session_created` synthesizes `updatesTooLong`, which leads to getDifference (:707-714).
- On 401, a non-main session drops the key without logging out, while a main one calls `G()->log_out` (:944-972, :650-653).
- Idle close after `ACTIVITY_TIMEOUT` = 300 s applies only to non-main sessions (:1513, Session.h:180).
- `SessionProxy` opens main sessions eagerly (SessionProxy.cpp:214).
- With PFS it pushes a dummy `updates` object (SessionProxy.cpp:239-241).
- A warning is logged if `session_count` > 1 (SessionMultiProxy.cpp:139-141).
- `is_primary` sets the ping and online cadence: `set_online(…, is_primary_)` (Session.cpp:353-367) and SessionConnection.h:149-163.

**PFS for bots is off.**
- Option `use_pfs` has no default.
- The Bot API does not set it: the option list at Client.cpp:9769-9785 does not include it.
- `get_use_pfs()` = `use_pfs || session_count > 1` (NetQueryDispatcher.cpp:364-370).

So bots use the permanent key in every session. TDLib sets `session_count` only from the server's `tmp_sessions` (AuthManager.cpp:1532-1534, ConfigManager.cpp:1219-1223), and the option is internal (OptionManager.cpp:539). This matches doc https://core.telegram.org/api/pfs: "When the server permits multiple parallel main sessions (by advertising tmp_sessions > 1), the client must apply PFS to all of its sessions". TDLib special-cases bots with `session_count` > 1 (MessageEntity.cpp:4664, OnlineManager.cpp:144), which hints that some bots do get `tmp_sessions` > 1 (est.).

**Today TDLib never uses invokeWithoutUpdates.** code: grep over td/telegram finds only the TL scheme line, telegram_api.tl:2308.

## 2. Where queries are wrapped, and the smallest insertion point (Q2)

**How a query is put on the wire.** code CryptoStorer.h:142-170, `QueryImpl::do_store`. It writes `header_` (invokeWithLayer + initConnection, MtprotoHeader.cpp:31-34, sent until the auth key's first API response: AuthData.h:169-189), then `InvokeAfter` (invokeAfterMsg or invokeAfterMsgs), then the data, possibly as `gzip_packed`. TDLib already places a wrapper (invokeAfterMsg) outside `gzip_packed`, so another outer wrapper follows existing practice.

**Smallest insertion point: `Session::connection_send_query`** (Session.cpp:1122-1176, at the `send_query` call at :1153-1155). It is the one place every authorized query passes, including queries resent after reconnects. Deciding at send time matters: wrapping at creation time (NetQueryCreator.cpp:44-60) would leave queries created before the switch unwrapped.

**Prototype.** `proto/session-wrap.diff` adds 24 lines and removes 3, in one file that no existing td-patch touches. If `G()->get_option_boolean("xinvoke_without_updates")` is true, it prefixes the bytes with `0xbf9459b7`. A gzipped query becomes `0x3072cfa1` + TL bytes and the gzip flag is cleared.

- It compiles with the build's own flags and adds no warnings (measured, `proto/Session_wrap.o`).
- `proto/wrap_test.cpp` checks byte for byte that the output is exactly `bf9459b7` + what CryptoStorer would have stored (plain or `mtproto_api::gzip_packed`), and that gunzip restores the query. 20 cases up to 70 KB all passed (measured, `proto/wrap_test.out`).
- On the wire the order becomes invokeWithLayer(initConnection(invokeAfterMsg(invokeWithoutUpdates(q)))). Results are parsed unchanged.
- No td_api change is needed: options named `x…` are accepted as application options (OptionManager.cpp:1082-1100). The Client already uses one, `xallowed_update_types` (Client.cpp:18784).
- Reading options from net threads has precedent: `NetQueryDispatcher::get_session_count` and ConnectionCreator.cpp:254, :282.

**Routing updates.getState, getDifference and getChannelDifference to a separate subscribed session**, only if the in-instance split is wanted. Creation sites:
- UpdatesManager.cpp:135 (`GetUpdatesStateQuery`)
- UpdatesManager.cpp:161 (`PingServerQuery`)
- UpdatesManager.cpp:200 (`GetDifferenceQuery`)
- MessagesManager.cpp:2253 (`GetChannelDifferenceQuery`)

The split needs:
- a new `NetQuery::Type::Updates` (NetQuery.h:54);
- a 5th `SessionMultiProxy` in the `Dc` struct, created at NetQueryDispatcher.cpp:251-262, with a dispatch case at :178-196 and lines in `stop()` and in the `update_*` loops (:283-358);
- a case in the `NetQueryDelayer` switch (NetQueryDelayer.cpp:52-61, whose default is UNREACHABLE);
- the four call sites;
- a no-wrap exception for that session.

That is about 25-30 lines in 7 files, MessagesManager.cpp included, and 0001 already owns that file (est. count). This session would also be a second main session even in a single instance, so it falls under the same AUTH_KEY_DUPLICATED question. §5 shows it can be avoided.

## 3. UpdatesManager: getDifference triggers, and what "retiring" really needs (Q3)

**Triggers** (all code, UpdatesManager.cpp unless stated):
- pushed `updatesTooLong` (:1227-1228);
- `updatesTooLong` synthesized by the main session on `new_session_created` (Session.cpp:707-714);
- `init_state` at startup, which runs getDifference, or getState if no pts is saved (:1851-1893);
- pts gap: `set_pts_gap_timeout` (:3054-3161, at most `MAX_UNFILLED_GAP_TIME` = 0.7 s, UpdatesManager.h:164), then `fill_pts_gap`, `fill_gap` and `get_difference` (:370, :447-477, :479-494);
- seq gap (:410, :2831, :3640) and qts gap (:426, :2869, :3693);
- `updateShortSentMessage` and "unacceptable" updates (:1268, :1299, :2553, :2628);
- failure retries (:1316, :1328, :2673, :2844), `updatePtsChanged` (:4616), `differenceTooLong` (:2175);
- bot ping: `OnlineManager` every 300 s plus random (OnlineManager.cpp:140-160, OnlineManager.h:37) calls `ping_server`, i.e. updates.getState (:1927-1944).

**Channel triggers.** code MessagesManager.cpp:5779-5785 (pts mismatch: the update is postponed and getChannelDifference runs), :4706-4710 (`updateChannelTooLong`).

**Key finding: a naive "stop fetching differences" deadlocks the old instance's own requests.**
- A send's own result (for example updateMessageID + updateNewMessage or updateNewChannelMessage with pts) goes through the same pts, seq and channel-pts checks.
- Once A stops receiving pushes, its pts is stale, so its own results arrive "after a gap".
- They are parked in `pending_pts_updates_` (UpdatesManager.cpp:3150-3161) or as postponed channel updates (MessagesManager.cpp:5782).
- They stay there until getDifference or getChannelDifference runs.
- Without it, `updateMessageSendSucceeded` never fires and the HTTP request hangs.

**Two options:**
- **R-a, no TDLib lines (recommended).** A keeps its normal UpdatesManager. Its getDifference calls are wrapped too, so they only pull and do not subscribe. Gaps are filled within about 0.7 s plus RTT and A's sends complete. Pulling with an older pts does not affect B: pts is an explicit parameter (est. from doc api/updates). A's Bot API Client must drop every update that would go to the TQueue after the cut, except completions of its own pending requests. That part belongs to the Bot API layer.
- **R-b, about 10-15 lines in UpdatesManager.cpp and MessagesManager.cpp (est.).** No difference fetching, and pts/qts/seq/channel updates are applied without gap checks. This is more intrusive and touches delicate ordering code. MessagesManager.cpp is owned by 0001.

**Existing flags.**
- `ignore_background_updates` does not stop fetching. It only stops pts saving (:586-621), erases the saved pts at start (:1858-1864), and turns off persistent channel pts (MessagesManager.cpp:34643-34649). Its availability needs `can_ignore` (Td.cpp:150-151, :335-337). It is persisted, so a copy would make B start from getState and lose updates. Do not use it.
- `setNetworkType` none and then other bumps the network generation (StateManager.cpp:34-48). `Session::on_network` then closes only the connections (Session.cpp:316-330); the Session, its session_id and its in-flight queries survive.
- A force close calls `on_closed(Status::OK())` (SessionConnection.cpp:1159-1163). Queries that were not acknowledged are marked unknown and later re-checked with msgs_state_req; they are not resent blindly (Session.cpp:679-700).

So that network toggle is a ready-made "drop the subscribed TCP connection, keep in-flight RPCs" switch. The fork already uses it for draining (Client.cpp:8745, :8760).

## 4. Database and the copy (Q4)

**What the bot's directory holds.**
- The Bot API leaves `use_file_database` and `use_chat_info_database` at false and sets `use_message_database=false` (Client.cpp:9788-9795, Client.h:125). So there is no SQLite (TdDb.cpp:367-376), only `td.binlog`, plus `td.binlog.new` during a reindex.
- `td.binlog` holds auth keys `auth<dc>`, salts, `main_dc_id`, options, `updates.pts`, `updates.qts` and `updates.date`, and channel pts for channels the bot is a member of (AuthDataShared.cpp:52-53 and :77, NetQueryDispatcher.cpp:372 and :427, OptionManager.cpp:58-96, UpdatesManager.cpp:586-621, MessagesManager.cpp:34643-34701).
- Pending message sends are not persisted for bots: `save_send_message_log_event` returns early without a message database (MessagesManager.cpp:21982-21985).

**Encryption.** An empty key becomes `DbKey::raw_key("cucumber")` (TdDb.cpp:671-675, Td.cpp:1457). The key is constant, so a byte copy needs no re-keying.

**When writes reach the file.**
- pts and qts for bots are saved at most every `MAX_PTS_SAVE_DELAY` = 0.05 s (UpdatesManager.cpp:586-621, UpdatesManager.h:165). The save happens after the update was processed and sent to the client, so for up to 50 ms the delivered pts is ahead of the saved pts.
- Channel pts is saved right away.
- The binlog actor writes to the file within `FLUSH_TIMEOUT` = 1 ms (ConcurrentBinlog.cpp:97, :114-126). fsync happens only on `force_sync` or the lazy 30-s sync (:128-190). This does not matter for a copy on the same host, which reads the page cache.

**Is a byte copy of a live directory consistent?** Not at an arbitrary moment:
- The tail may be torn. B then truncates it with `LOG(ERROR) "Truncate"` (Binlog.cpp:571-577), which breaks the fork's rule that tests have no ERROR lines.
- A reindex does unlink and then rename (Binlog.cpp:633-690), so `td.binlog` can be briefly missing.
- The latest pts save may still be pending, and then B fetches again what A already delivered, i.e. duplicates.

**A deterministic cut using existing td_api only.**
1. In A, `setNetworkType(None)`. No new pushes can arrive.
2. Wait until the Client has handled every received update. The fork's checks already do this, and it must be at least 0.05 s for the pts timer.
3. `setDatabaseEncryptionKey("")`. This is the same key ("cucumber"): Requests.cpp:2053-2056 calls `Binlog::change_key`, i.e. `do_reindex` (Binlog.cpp:308-312). The `ok` comes only after a complete, compacted `td.binlog` has been written (sync barrier, rename). This acts as a checkpoint barrier.
4. Copy the directory while the network is still off.
5. Then set `xinvoke_without_updates` in A. Set it after the copy so B never inherits it; B should still reset it at start, as the Client does for `message_unload_delay` (Client.cpp:9775-9785).
6. `setNetworkType(Other)`.

The pts timer is still timing-based (est.). A TDLib-side immediate pts flush would make it fully deterministic, at about 3 lines in UpdatesManager.cpp.

## 5. The minimal patch, alternatives, and what could break (Q5)

### 5.1 Recommended, if E3 shows wrapped-only sessions are tolerated: patch 0003, Session.cpp only, +24/−3 lines

Handover sequence. Steps 1-4 are §4 steps 1-4.

1. A: network off.
2. A: drain received updates, at least 0.05 s.
3. A: `setDatabaseEncryptionKey("")` as the barrier.
4. Copy the directory to B's directory.
5. A's Client marks the cut and drops TQueue-bound updates from then on.
6. A: `setOption("xinvoke_without_updates", true)`.
7. A: network on. Its sessions reconnect with the same session_ids. In-flight results are delivered on the new connection, and every later query is wrapped, so the connection is never subscribed (if subscription is per connection, see E4).
8. B: starts on the copy. `init_state` runs getDifference from the cut, and its first unwrapped request subscribes B.
9. A finishes its in-flight requests with R-a gap filling and closes with td_api `close`. Never `logOut` (see 5.3).

TDLib lines: 24, in one file. The split-session part of the candidate is not needed, because the network toggle keeps in-flight queries (code above).

### 5.2 Variants and their sizes (est. counts)

| Variant | Lines / files |
|---|---|
| Session.cpp wrapper alone (5.1) | 24 lines, 1 file |
| + immediate pts flush | +3 lines, UpdatesManager.cpp |
| + R-b (no fetching, no gap checks) | +10-15 lines, 2 files |
| + dedicated updates session per DC (candidate's split) | +25-30 lines, 7 files |
| + `TempAuthKeyWatchdog` exception, needed only with `tmp_sessions` > 1 | +2 lines |

Why the last row: each instance calls `auth.dropTempAuthKeys` except its own keys, so each would destroy the other's temp keys (TempAuthKeyWatchdog.h:111-129). The other instance then sees −404, drops the temp key and binds a new one (Session.cpp:627-631).

### 5.3 What the wrapper and the overlap could break

- **AUTH_KEY_DUPLICATED and loss of the key, for both instances.** TDLib has no handling for it: no match for the name. A 406 just fails every request (#897). A later 401 on the main DC calls `G()->log_out` (Session.cpp:961-971), which ends in the Bot API's logout path.
- **logOut from A destroys B's key.** `destroy_auth_keys` sends MTProto `destroy_auth_key` for the shared permanent key (NetQueryDispatcher.cpp:313-333, SessionMultiProxy.cpp:76-78). During a handover, a Bot API `logOut` must go to B only, and A must only `close`.
- **Exported authorizations to other DCs** (DcAuthManager.cpp:145-195, `auth<dc>` keys) are copied too. A and B share those keys, which is the same duplicate risk on non-media DCs. FILE_MIGRATE goes to `resend(DcId)` (NetQueryDispatcher.cpp:386-396). Upload and download sessions are file sessions, which are exempt.
- **DC migration** (PHONE/USER/NETWORK_MIGRATE, `set_main_dc_id` at :399-427) only happens at login for bots. If it happened, `update_main_flag` would re-create sessions with new session_ids and resend in-flight queries (SessionProxy.cpp:174-181, Session.cpp:500-527).
- **Resends after a re-created session** (`update_mtproto_header`, `update_main_flag`, auth key change) can produce RANDOM_ID_DUPLICATE for a sendMedia the server is still processing. TDLib has no handling for it, so the send would fail while the message still gets posted (doc api/updates: "if the previous method call is currently inflight … a RANDOM_ID_DUPLICATE error will be emitted"). The network toggle avoids this; the session-recreating paths do not.
- **Network type changes** are the mechanism itself: only connections close.
- **Option `session_count` > 1**: A plus B would need 2N sessions while N are allowed, and PFS would be on (see the watchdog row in 5.2).
- **Whether the server accepts the wrapper around auth.bindTempAuthKey or help.* is unknown.** The wrapper only applies while the option is set.
- **The barrier rewrites `td.binlog`.** It is a few KB for bots (est.).

### 5.4 If E2/E3 show the overlap is punished

There is no same-key overlap design. The alternatives are below; the other labels' agents should weigh them.

- **(a) Keep the sequential restart and attack the drain.** The long requests are on the wire most of the time. For bots `total_timeout_limit` = 8 (NetQueryCreator.cpp:66-75), and the delayer backs off 1, 2, 4… s (NetQueryDelayer.cpp:75-100). TDLib can carry a session's in-flight RPCs across a TCP reconnect, but not across instances, so this needs Bot API-level request re-execution with random_id idempotency. TDLib does not expose random_id, and bots do not persist pending sends.
- **(b) A second authorization for B** (a fresh `checkAuthenticationBotToken`, i.e. its own auth key and its own "logged-in session" in the errors-page sense). This needs:
  - a pts cut without TDLib exposing pts;
  - the update distribution across two bot authorizations, which is undocumented (Bot API logOut: "otherwise there is no guarantee that the bot will receive updates");
  - login flood limits;
  - `auth.logOut` of A's key at the end.

## 6. Staged live experiments on the owner's server (only E0 and E1 are safe for a production bot)

- **E0, passive.** Read `tmp_sessions` for each bot: TDLib logs at verbosity 2 or higher show `[session_count:N]` (only printed if > 1) and the number of "Generate new session_id … main DC" lines; or read `session_count` from `td.binlog` with a small tddb tool and key "cucumber".
- **E1.** Control: the current sequential restart.
- **E2, throwaway bot.** Two unpatched servers on copies of the same bot directory, getMe every 100 ms for 120 s, same IP.
- **E3, throwaway bot.** As E2, but A runs the Session.cpp patch with the option set (a test-build hook sets it).
- **E4.** A single instance: set the option, toggle the network, then send private messages to the bot. Check whether pushes still arrive.
- **E5.** The full handover with the poster bot.
- **E6.** A sendVideo-by-URL that is in flight across the cut.

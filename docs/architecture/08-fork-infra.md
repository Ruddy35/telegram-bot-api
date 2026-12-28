## 8. Fork subsystems, TDLib layer, build, tests and upstream sync

### Purpose and scope

This section is the "infrastructure" map an engineer needs before changing anything:

* **(a) Fork subsystems** at the architecture level: per-bot memory accounting (`HeapSampler`), per-bot CPU accounting
  (`CpuSampler`), cumulative per-bot counters (`BotMetrics`), the Prometheus page builder (`MetricsWriter`) and its
  assembly (`ClientManagerMetrics.cpp`). How they hook into actors, what they cost, how to add a metric.
  The *semantics* of every metric, the restart policy and the statistical proofs are in `METRICS.md`, `RESTARTS.md`
  and `VERIFICATION.md` and are not repeated.
* **(b) The TDLib layer as the server uses it**: `tdactor` (actors, schedulers, ownership handles, closures,
  promises, `SleepActor`), `td::ClientActor` + `td_api`, `tddb` (`Binlog`, `BinlogKeyValue`, `TQueue`), `tdnet`,
  `tdutils` essentials.
* **(c) Build**: `CMakeLists.txt`, `td-patches/`, `Dockerfile`, `docker/entrypoint.sh`, `.github/workflows/docker.yml`.
* **(d) Tests**: `test/` (offline integration tests, allocator tests, doc tests, Docker tests) and how to add one.
* **(e) Upstream sync**: distance to `upstream/master`, what breaks on merge, the procedure.

Out of scope (see other sections): process bootstrap, thread map and HTTP front end (section 1), `ClientManager`
routing/restart glue (2), `Query` (3), `Client` core and the restart phases inside it (4), method handlers (5),
update pipeline and `TQueue` semantics (6).

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| `telegram-bot-api/HeapSampler.h` | `HeapSampler` (all static): `is_supported`, `is_audit_enabled`, `set_sampling_interval`/`get_sampling_interval`, `set_random_seed`, `create_owner`/`destroy_owner`, `set_context_owner`/`remove_context`, `PartGuard`, `OwnerStats get_owner_stats(owner)`, `Stats get_stats()`, `PART_COUNT = 3` | Public API of memory accounting |
| `telegram-bot-api/HeapSampler.cpp` (1532 lines) | anon. namespace: `RealAllocator real`, `ensure_initialized` (~L159), `bootstrap_allocate`, `add_live_bytes`, `reset_countdown`/`skip_allocation`/`need_sample_slow`/`need_sample` (~L327-371), `SampleInfo`, `RunInfo`, `OwnerInfo owners[]`, `ContextEntry context_table[]`, `SamplerLock`, `OperationTimer`, `add_owner_sample`, `sample_allocate`/`sample_reallocate_in_place`/`sample_free` (~L740-862), `reserve_region` (~L873), `audit_allocate`/`audit_free`, `do_allocate`/`do_free`/`do_reallocate` (~L1011-1116); `extern "C"` `malloc`, `free`, `calloc`, `realloc`, `reallocarray`, `memalign`, `posix_memalign`, `aligned_alloc`, `valloc`, `pvalloc`, `malloc_usable_size` and all `operator new`/`delete` (~L1356-1532) (all at cbd8511) | Malloc interposition + sampling + owner bookkeeping; a no-op stub when not enabled |
| `telegram-bot-api/CpuSampler.h/.cpp` | `CpuSampler` (actor), `CpuSampler::ThreadState` (two 1024-slot tables), `cpu_sampler_signal_handler`, `init`, `get_io_stat`, `start_up`/`tear_down`/`timeout_expired`/`flush`, `Samples`, `LAG_BUCKETS` | Per-thread `SIGPROF` CPU-time sampler and scheduler-lag probe |
| `telegram-bot-api/BotMetrics.h/.cpp` | `BotMetrics`, `QueryFailReason`, `RestartFailReason` with `create_restart_error`/`get_restart_fail_reason` (the reason as the code of the error status), enums `InputFileType`, `UpdateResult`, `DownloadResult`, `WebhookResult`, `CpuPart`, `MemoryPart`, `KeyStepResult`; `on_restart_failed`, `on_handover_key_step`; `register_context`/`unregister_context`/`add_cpu_samples` (static map `get_cpu_contexts()`), `declare_metrics`, `write_metrics`, `get_memory_stats`, `get_restartable_memory` | Cumulative per-bot counters; context -> bot map for CPU; owner of a `HeapSampler` owner id |
| `telegram-bot-api/MetricsWriter.h/.cpp` | `MetricsWriter::declare/add/add_histogram/finish/escape_label_value`, `Type` | Prometheus text-format builder (families in declaration order) |
| `telegram-bot-api/ClientManagerMetrics.cpp` | `ClientManager::on_query_abandoned`, `start_cpu_sampling`, `on_cpu_samples`, `declare_metrics`, `add_server_metrics`, `add_bot_metrics`, `get_metrics`, `REJECT_REASON_NAMES` | Glue: creates samplers, folds samples, builds `/metrics` |
| `telegram-bot-api/Client.cpp` | `Client::start_up` (context creation ~L8930), local `TdCallback::check_context` (~L8966), `Client::on_tdlib_context` (~L8983), `Client::~Client` (~L64), `add_update_impl` `PartGuard` (~L18838), `update_tdlib_statistics` (~L8825), `TdOnGetStorageStatisticsFastCallback`, `TdOnGetMemoryObjectCountsCallback` (~L6825) | Producers of contexts and of most `BotMetrics` events |
| `telegram-bot-api/telegram-bot-api.cpp` | `main`: `HeapSampler::set_sampling_interval` before `td::ConcurrentScheduler` (~L626) | Sampling interval is set before scheduler threads exist |
| `td-patches/0001-memory-object-counts.patch`, `td-patches/README.md` | `td_api::getMemoryObjectCounts`, `memoryObjectCount(s)`, `Requests::on_request(getMemoryObjectCounts)` (+5 `#include`s at the top of `Requests.cpp`), `MessagesManager::loaded_message_count_` (3 update sites in `MessagesManager.cpp`), `friend class Requests` in 15 classes (`Animations/Audios/Chat/Documents/FileReference/Messages/Poll/Stickers/Story/User/VideoNotes/Videos/VoiceNotes/WebPages` managers + `files/FileManager`); removes `CHECK_IS_USER()` from `getStorageStatisticsFast`; 19 file diffs | TDLib source change for metrics |
| `td-patches/0002-container-retired-slots.patch` | `td::Container` in `tdutils/td/utils/Container.h`: `retired_slots_`, `is_retired`, changed `size`, `ids`, `decode_id`, `release`, `reset_id`; 1 file diff | Retired slots (generation overflow after 16,777,215 releases) aren't counted, listed or reachable; restarts wait for `handlers_.empty()` |
| `td-patches/0003-hot-handover-sessions.patch`, `td-patches/0004-successor-temp-key.patch` | x-options of hot handovers in `OptionManager.cpp`, `NetQueryDispatcher.cpp`, `Session.cpp`, `SessionMultiProxy.{h,cpp}`, `SessionProxy.{h,cpp}`, `TempAuthKeyWatchdog.h`, `UpdatesManager.{h,cpp}` | Two instances of a bot during a hot handover (RESTARTS.md, "Hot handover") |
| `td-patches/0008-continue-main-sessions.patch`, `td-patches/0009-shared-log-tag.patch` | 0008: the hand-over table and the continuation in `net/Session.cpp`, counters in `mtproto/AuthData.h` and `SessionConnection`, the skip of too old updates in `SessionConnection::on_slice_packet` and `Session::on_too_old_update`, `TempAuthKeyWatchdog`; 0009: `GenAuthKeyActor::get_handshake_semaphore` (`net/Session.cpp`) and `Td::dec_stop_cnt` (`Td.cpp`) | Session continuation of hot handovers (RESTARTS.md, "Session continuation"); log tags without a data race (`log-tag-test`) |
| `td-patches/0005-deliver-skipped-messages.patch` | `MessagesManager::skip_old_pending_pts_update` (a branch for bots after the awaited message, with the outcome of every update and the counters `skipped_new_message_*` of its summary in `MessagesManager.h`), `UpdatesManager::get_difference_start_pts` (set in `run_get_difference`), `UpdatesManager::is_acceptable_skipped_update` (the private `is_acceptable_update`), `check_pts_chain` in `UpdatesManager.cpp` (called by `process_all_pending_pts_updates`, which postpones the updates of an inexact chain and starts `getDifference`, and `process_postponed_pts_updates`, which leaves them postponed), the check of the answer to a repair in `UpdatesManager::on_get_pts_update`, the answer with `pts_count` 0 to a repeated send in `process_pending_pts_updates`, `process_postponed_pts_updates`, `process_all_pending_pts_updates`, `postpone_pts_update`, `MessagesManager::add_pending_channel_update`, `process_get_channel_difference_updates`, `after_get_channel_difference`, `on_get_message` and `log_repeated_answer`, the warning about `updates.differenceTooLong` in `UpdatesManager::on_get_difference`; lines without the content of messages: the held updates in `UpdatesManager::hangup`, the remaining summary in `MessagesManager::hangup`, pushes and `getDifference` results dropped after `Td::clear` in `Td::on_update` and `Td::on_result` (`Td.cpp`), the first held update of `Filling gap` in `UpdatesManager::fill_pts_gap`, server message identifiers in the `get_difference` lines `Repair update with PTS` and `In get difference receive`, and `Failed to fetch update` in `net/SessionProxy.cpp` | A new message of a private chat or a basic group, which TDLib skipped after `updates.getDifference` moved the PTS past it, is delivered, if it was sent less than half of `message_unload_delay` ago and TDLib knows its users and chats; a chain of PTS updates, which repeats some PTS and misses others, and an answer to the repair of a single PTS with a later or known message aren't applied, and `getDifference` fills the gap; a send ends with the answer to its repeated query; every such update and chain and the updates lost at the close of an instance are logged (td-patches/README.md) |
| `telegram-bot-api/Handover.h/.cpp` | constants of hot handovers, `get_test_hook` (`TELEGRAM_BOT_API_TEST_HOOKS`), `get_retired_update_action`, `get_retired_drop_description`, `HandoverDedup`, dedup keys, `MessageGapDetector`, `LogLineLimiter`, `copy_database_and_switch` | Parts of hot handovers without `Client` (sections 2, 4, 6) |
| `CMakeLists.txt` | patch loop, configure check of td-patch 0002 in `Container.h` and of td-patches 0003, 0004, 0005 (lines, which only its current version has) and 0008 in `td/td/telegram/`, targets `telegram-bot-api`, `heap-sampler-test`, `container-test`, `handover-test`, `log-tag-test`, `order-test-server`, `restart-test-fake-auth`, `restart-test-fake-updates`, `restart-test-fake-dc` (with OpenSSL for the key exchange of `--handover`), `restart-test-hold-read`, `restart-test-world-dc`, `restart-test-world-preload`; options `TELEGRAM_BOT_API_APPLY_TD_PATCHES`, `TELEGRAM_BOT_API_HEAP_SAMPLING`, (upstream, plain cache variables, no `option()`) `TELEGRAM_BOT_API_ENABLE_LTO`, `MEMPROF` | Build |
| `Dockerfile`, `docker/entrypoint.sh`, `.dockerignore`, `.github/workflows/docker.yml`, `.gitmodules` (`ignore = dirty`) | | Image, env -> options mapping, release build/publish |
| `test/testlib.py` | `BOT_ID/TOKEN`, `BOT2_ID/TOKEN2`, `STAT_TOKEN`, `parse_metrics`, `check_metrics_page`, `metric_sum`, `prepare_work_dir`, `http_request`, `Server`, `wait_for` | Shared helpers for all Python tests/tools |
| `test/restart/restart_test.py` | `TestServer`, `Load`, `Hook`, `scenario_*` (18), `SCENARIOS`, `main` (`--server-arg`) | Offline integration tests of the server |
| `test/restart/hot_handover_test.py` | `HotServer`, `scenario_hot_*`, `SCENARIOS` | Offline integration tests of hot handovers |
| `test/handover/handover_test.cpp` | `test_retired_update_actions/dedup/hooks/copy`, `test_message_queued_bit`, `test_queue_once_orders`, `test_query_ring`, `test_query_and_close_calls` | Unit tests of `Handover.cpp` and checks of the calls in `Client.cpp` |
| `test/handover/order/order_test.py` | `Sources`, `Worker`, `check_completeness`; `Stand`, `Run` (`stand.py`); `FakeTdlib` (`fake_tdlib.py`); `REQUESTS`, `EVENTS` (`cases.py`); `Schema`, `Builder` (`tl_schema.py`); `TestDriver`, `Td` (`fake_client_actor.cpp`) | Every kind of answer and update of TDLib at every step of a hot handover: the object files of the server with a fake `td::ClientActor` (target `order-test-server`; `generate_json.cpp` writes the JSON conversion of TDLib objects for it) |
| `test/log_tag/log_tag_test.cpp` | `old_semaphore_sequence`, `new_semaphore_sequence`, `Logger`, `Mutator`, `check_sources` | td-patch 0009 against the former sequence of TDLib, with a concurrent logger (target `log-tag-test`) |
| `test/restart/continuation_test.py` | `FakeDc`, `Pushes`, `Updates`, `Run`, `scenario_*`, `main` (`--without-continuation`, scenario names) | End-to-end hot handovers with session continuation against `restart-test-fake-dc --handover` (report RC2, 6.7): every kind of update exactly once at every boundary of the phases, the lifetime, cancel and failure paths and the rule S of a cold start, the answers of TDLib between the cut and the commit (with `test/restart/hold_read.cpp`), sent messages in every phase; needs the build of the harness of `handover/` (test-only 0007) |
| `test/restart/hold_read.cpp` | `read` | A library for `LD_PRELOAD`: holds the thread of the server, which has just read data of a chosen connection, until the test allows it to go on (target `restart-test-hold-read`) |
| `test/restart/world.py` | `Run`, `Bot`, `Request`, `HttpClient`, `Clock`, `STORM`, `DAY`; `Telegram`, `Update`, `Send`, `Key` (`world_telegram.py`); `Scheme` (`tl_scheme.py`); the targets `restart-test-world-dc` (`world_dc.cpp`) and `restart-test-world-preload` (`world_preload.cpp`) | The unchanged server under random load, faults of Telegram as in the production logs and hot handovers, without a scenario; the fake Telegram server knows the right answer of every request and every update (VERIFICATION.md, "The whole server as in production") |
| `test/mutations/mutations.py` | `Mutation`, `MUTATIONS`, `TESTS`, `Program`, `get_command` | Takes the fixes of the hot handover back one by one: compiles only the changed file, links the program of a test with it and requires, that the test fails (VERIFICATION.md, "Mutations") |
| `test/restart/fake_auth.cpp`, `fake_updates.cpp` | `main` | Make a TDLib DB "authorized" offline, optionally with `session_count`; inject updates into `tqueue.binlog` |
| `test/restart/fake_dc.cpp`, `repeated_message_test.py` | `main`, `HandoverDc`, `run_handover`; `FakeDc`, `main` | The fake DC of `handover/fake_dc.h` in front of the real server's TDLib, which pushes updates offline, with `--handover` the session layer and the key exchange for both instances of a hot handover, pushes of messages, edits, callback queries, chosen inline results, poll states, posts of a channel and messages of a supergroup (`updates.getChannelDifference`), held queries (also `getDifference`), answers to `msgs_state_req`, messages sent by the bot, which the differences return with `updateMessageID`, chats and users known by identifier or username; the end-to-end test of the lines and counters of repeated and recovered messages, of the guard, of the closing-drop line and of the log tag |
| `test/heap/heap_sampler_test.cpp` | `test_stress/exact/attribution/edge/api/limits/drift/bias/first/accuracy/overhead`, `set_context` | Allocator-level verification of `HeapSampler` |
| `test/container/container_test.cpp` | `test_identifiers/overflow/reset_id`, `check_contents` | Verification of td-patch 0002 with the real generation step |
| `test/verify/latency_ab.py`, `verify_memory_accuracy.py`, `test_tools.py` | | Long experiments and their self-tests (see `VERIFICATION.md`) |
| `test/test_docs.py`, `test/test_docker.py`, `test/run_all.sh` | | Docs-vs-code checks, entrypoint/image tests, the one-shot runner |
| TDLib (`td/`, commit bc9c263e + patches) | `td/tdactor/td/actor/impl/{Actor-decl.h,Scheduler-decl.h,Scheduler.h,ActorId-decl.h,ActorInfo-decl.h}`, `ConcurrentScheduler.h`, `SleepActor.h`, `MultiPromise.h`; `td/tdutils/td/utils/{Promise.h,Status.h,Slice.h,JsonBuilder.h,buffer.h,FlatHashMap.h,Container.h}`; `td/td/telegram/{ClientActor.h,TdCallback.h}`, `td/td/generate/scheme/td_api.tl`; `td/tddb/td/db/{binlog/Binlog.h,binlog/ConcurrentBinlog.h,BinlogKeyValue.h,TQueue.h}`; `td/tdnet/td/net/*` | Runtime the server is written against |

### How it works (step-by-step data/control flow)

#### 8.1 tdactor as used by the server

| Primitive | Semantics (from `td/tdactor`) | Typical use here |
|---|---|---|
| `td::Actor` | Single-threaded object driven by events; virtuals `start_up` (default `yield()`), `tear_down`, `wakeup` (default `loop()`), `hangup` (default `stop()`), `hangup_shared` (default ignore), `timeout_expired` (default `loop()`), `raw_event`, `loop`; `set_timeout_in/at`, `stop()`, `actor_id(this)`, `actor_shared(this, token)`, `get_link_token()`, `set_context(shared_ptr<ActorContext>)` (sets `this_ptr_`, copies the current log tag), `set_tag` | `ClientManager`, `Client`, `WebhookActor`, `CpuSampler`, `Watchdog`, HTTP connections |
| `td::ActorId<T>` | Weak handle. `send_closure` to a destroyed actor is silently dropped (`send_immediately_impl` / `send_later_impl`: `actor_info == nullptr \|\| close_flag_` -> return; i.e. also dropped while the sending scheduler is closing), destroying the closure's arguments | Everywhere; a dropped `PromisedQueryPtr` is answered by its deleter (`Query.h` `PromiseDeleter`: 429 `retry_after` 5, `QueryFailReason::Dropped`; section 3) |
| `td::ActorOwn<T>` | Unique owner; destructor/`reset()` sends `Event::hangup()` -> target's `hangup()` -> usually `stop()`. `.release()` gives up ownership (actor must stop itself) | `ClientInfo::client_`, `ClientManager::cpu_samplers_`, `SleepActor(...).release()` |
| `td::ActorShared<T>` | Owner reference carrying a 64-bit link token; destructor sends `hangup_shared` with that token | `Client::parent_` -> `ClientManager::hangup_shared` reads `get_link_token()` = `ClientInfo` id |
| `send_closure(id, &T::m, args...)` | Runs **synchronously** if the target is on the current scheduler, not running and has an empty mailbox (`get_actor_sched_id_to_send_immediately`); otherwise mailbox / cross-thread queue | Normal calls |
| `send_closure_later(...)` | Always enqueued (never re-entrant, keeps order) | `TdCallback` -> `Client::on_result`; webhook restore in `ClientManager::start_up` |
| `create_actor<T>(name, args...)` / `create_actor_on_scheduler<T>(name, sched_id, ...)` | New actor; `ActorInfo::init` copies the creator's `Scheduler::context()` into the new actor if `ActorTraits<T>::need_context` (default true) | Context inheritance (8.4) |
| `td::ConcurrentScheduler sched(n, affinity)` | `n` extra threads + the main thread as scheduler 0; `create_actor_unsafe`, `start`, `run_main(timeout)`, `get_main_guard`, `finish` | `main` (12 schedulers: ids 0-11, map in section 1) |
| `Scheduler::run_on_scheduler(id, f)`, `destroy_on_scheduler(id, values...)` | Run `f` / free values on another thread. `run_on_scheduler` runs `f` **inline** when `id` is the current scheduler, otherwise in a `RunOnSchedulerWorker` actor created with `create_actor_on_scheduler` (so it inherits the caller's context); `destroy_on_scheduler_impl` frees under a fresh empty context. **Signature differs by TDLib version**: `Promise<Unit>` (lambda takes `td::Unit`) in bc9c263e, `SimpleAction` (no args) in 1.8.71; `Scheduler::Callback::register_at_finish` changed from `std::function<void()>` to `SimpleAction` too | GC of big caches on scheduler 2 (`Client::~Client`), `malloc_trim`, webhook certificates (scheduler 10), `ServerCpuStat::update` (scheduler 11) |
| `td::Promise<T>`, `PromiseCreator::lambda(f)` | Type-erased one-shot callback; a never-set `LambdaPromise` calls `f` with `Status::Error("Lost promise")` on destruction if `f` accepts `Result<T>`, or with a **default-constructed `T`** (`Auto()`) if `f` accepts only `T` (`Promise.h` `LambdaPromise::do_error`) | Shutdown promise in `main`, binlog close (`MultiPromiseActorSafe`) |
| `td::SleepActor(timeout, X)` | One-shot timer actor, `need_context = false`. `X` is `Promise<>` in bc9c263e; **`SimpleAction` in TDLib 1.8.71** (`td/utils/Action.h`, move-only callable, invoked only on timeout) | Periodic tasks of `ClientManager`, send-rate delays and delayed 409/429 in `Client` |

Context ids: `td::ActorContext` (`ActorInfo-decl.h`) has `virtual int32 get_id()` (0 by default), a log tag and a
`weak_ptr this_ptr_`. The scheduler keeps the current context in the thread-local `Scheduler::context_` and swaps it on
every event (`EventGuard::swap_context`) - **but only for actors with `need_context == true`**; for `need_context ==
false` actors (`SleepActor`, `MultiPromiseActor`, `PromiseActor`) the previous context stays current, which between
events is the scheduler's own default context (`Scheduler::init`/`SchedulerGuard`), i.e. unregistered. `ActorInfo::init`
gives a new actor `Scheduler::context()->this_ptr_.lock()`. `Td::start_up` calls `set_context(std::make_shared<Global>())`
(`Td.cpp`; `get_id() == Global::ID == -572104940`), so every TDLib actor of one instance that inherits its context
(on scheduler 0 and on its helper schedulers 1-3: `Global` sets database/gc/slow-net scheduler ids to current+1/+2/+3)
carries the same context pointer. The **pointer value** of the context is the "actor context id" both samplers use;
nothing is hooked into the scheduler itself (both just read `td::Scheduler::context()`).

#### 8.2 td::ClientActor and td_api

* `td/td/generate/scheme/td_api.tl` is compiled at build time (`tl-parser` -> `td_api.tlo` -> `generate_common`) into
  `td/td/generate/auto/td/telegram/td_api.{h,hpp}`, `td_api_0..9.cpp` **inside the source tree** (custom target
  `tl_generate_tlo` runs `tl-parser -e auto/tlo/td_api.tlo scheme/td_api.tl`, re-run when `td_api.tl` changes). Every
  TL constructor becomes a class `td_api::<name>` with fields `<field>_`, `get_id()` and `static const std::int32_t ID`;
  functions derive from `td_api::Function`, results/updates from `td_api::Object`.
* Inside TDLib a function is dispatched by `Requests::run_request` -> `downcast_call(*function, ...on_request(id,
  request))`, so every TL function **must** have a `Requests::on_request` overload or TDLib does not compile.
* The server creates one `td::ClientActor` per bot on scheduler 0 (`Client::start_up`) with a `TdCallback`.
  Requests: `Client::do_send_request` stores a `TdQueryCallback` in `handlers_` and
  `send_closure(td_client_, &td::ClientActor::request, id, std::move(f))`. Answers and updates (id 0) arrive in
  `TdCallback::on_result/on_error` on scheduler 0 and are forwarded with `send_closure_later` to `Client::on_result`.
  Dispatch is by `result->get_id() == td_api::X::ID` and `move_object_as<td_api::X>(result)`.
* A new TDLib method or field visible to bots needs TDLib support; anything TDLib doesn't expose requires a td-patch
  (recipe R5).

#### 8.3 tddb, tdnet, tdutils essentials

| Component | What to know |
|---|---|
| `td::Binlog` (`tddb/td/db/binlog/Binlog.h`) | Append-only event log (`BinlogEvent`: id, type, flags, data), optional encryption by `DbKey`; `init(path, replay_callback, db_key)` replays all events and takes a write file lock (`fd.lock(Write, path, 100)`); a second server on the same `--dir` aborts on `.ensure()` of `tqueue.binlog` init in `ClientManager::start_up`; `close()` |
| `td::ConcurrentBinlog` | `Binlog` driven by an actor on a given scheduler (9 for `tqueue.binlog` and `webhooks_db.binlog`) |
| `td::BinlogKeyValue<B>` | Key-value store as binlog events with a magic type; `external_init_begin/handle/finish` lets one binlog host several stores (TDLib's `td.binlog` uses magic `0x4327` = `LogEvent::HandlerType::BinlogPmcMagic`, key `DbKey::raw_key("cucumber")` when no encryption key, `TdDb.cpp`) |
| `td::TQueue` + `TQueueBinlog<B>` | Per-queue (= per-bot) ordered events with expiry; storage callback writes to the binlog. Semantics: section 6 |
| `tdnet` | `TcpListener` + `HttpInboundConnection` + `HttpReader` -> `HttpQuery` (API and stat ports); `HttpOutboundConnection`, `SslCtx`/`SslStream`, `HttpProxy`, `GetHostByNameActor` (webhooks). Section 1/6 |
| `tdutils` | `Slice`/`MutableSlice`/`CSlice` (non-owning views), `Status`/`Result<T>` (`TRY_STATUS`, `TRY_RESULT`, `.ensure()` aborts on error), `JsonBuilder`/`json_decode`, `BufferSlice` (refcounted chunks; total in `BufferAllocator::get_buffer_mem()`), `FlatHashMap` (open addressing: insert invalidates references), `Container<T>` (generation-checked ids), `FloodControlFast`, `TimedStat`, `PSLICE()/PSTRING()` |

#### 8.4 Attribution plumbing: contexts -> bots

```
Client::start_up (sched 4)                       TDLib instance (Td on sched 0, Global context ctx_T)
  ctx_C = make_shared<ActorContext>()              TdCallback::check_context(): first callback seen
  set_context(ctx_C)  (WebhookActor etc. created     in a new context with get_id()!=0
   by Client inherit ctx_C)                          -> send_closure_later(Client::on_tdlib_context, ctx_T)
  metrics_->register_context(ctx_C, Client, this)  Client::on_tdlib_context: register_context(ctx_T, Tdlib, this)
            |                                              |
            v                                              v
  BotMetrics::register_context(ctx, part, owner):
    get_cpu_contexts()[ctx] = {BotMetrics*, part, owner}   (FlatHashMap, sched 4 only; last registration wins)
    HeapSampler::set_context_owner(ctx, heap_owner_, part) (global table under mutex)
Client::add_update_impl: { HeapSampler::PartGuard g(Updates); tqueue_->push(...) }   (queued updates = part 2)
Client::~Client:          BotMetrics::unregister_context(ctx, this) for every ctx in cpu_contexts_
BotMetrics::~BotMetrics:  HeapSampler::destroy_owner(heap_owner_)  -> live sampled bytes move to owner 0
```

`BotMetrics` is created with `ClientInfo` (`std::make_shared<BotMetrics>()` in `ClientManager.h`), shared with
`Client`, `WebhookActor` and `BotStatActor`, and therefore survives graceful restarts: a restarted instance registers
its new contexts into the same object. `CpuPart` and `MemoryPart` share numeric values for `Client`/`Tdlib`
(static_asserts in `BotMetrics.cpp`) and the label array `PART_NAMES` (`client`, `tdlib`, `updates`).
`register_context` CHECKs `context != 0` and `owner != nullptr`. Buffers, which TDLib allocates on their first use in
a thread for the lifetime of the thread (1 MiB of `td::StackAllocator::impl`, `td/tdutils/td/utils/StackAllocator.cpp`,
in every thread with `get_thread_id() != 0`), would belong to the bot, whose context used the thread first; this is why
`ClientManager::start_up` allocates them in every scheduler first (`warm_up_threads`). `TdCallback::check_context` only reports a context
whose pointer differs from the last one seen by that callback object and whose `get_id() != 0` (i.e. `Global`);
`on_tdlib_context` ignores contexts already in `cpu_contexts_`. Typically 2 contexts per bot are registered.

#### 8.5 HeapSampler (memory accounting)

1. **Activation.** Compiled only if `TELEGRAM_BOT_API_HEAP_SAMPLING` is defined and the target is Linux/glibc
   (`TELEGRAM_BOT_API_HEAP_SAMPLER_ENABLED`); otherwise every API is a stub (`get_sampling_interval() == 0`).
   The executable then exports `malloc`, `free`, ..., `_Znwm`, `_ZdlPv` (confirmed with `nm -D` on a Release build).
2. **Lazy init** on the first allocation (`ensure_initialized`): `dlsym(RTLD_NEXT, ...)` for `malloc`, `free`,
   `calloc`, `realloc`, `memalign`, `malloc_usable_size`, `nallocx`; allocations made by `dlsym` or `getenv` during
   the initialization (thread-local `is_initializing`) are served from a static 1 MiB `bootstrap_buffer` (never freed;
   `free` ignores such pointers via `is_bootstrap`); other threads spin with `sched_yield` until init ends. No `nallocx` => glibc assumed; `check_glibc_chunk_header`
   verifies the chunk-header layout so sizes are read from the header without a call. Reads
   `TELEGRAM_BOT_API_MEMORY_AUDIT`. `reserve_region()` maps 2^38 bytes (256 GiB) `MAP_NORESERVE` for sampled blocks
   plus a `RunInfo` array (56 B x 2^26 pages, about 3.5 GiB) - virtual only (`tgbotapi_process_virtual_memory_bytes`
   was 279598686208 / 279598673920 on two idle probes, RSS about 16.8 MB). Both mappings get `MADV_NOHUGEPAGE` and
   `MADV_DONTDUMP` (`advise_sparse_mapping`), so the region is not in core dumps. Requires 4 KiB pages
   (`sysconf(_SC_PAGESIZE)`); on failure sampling stays disabled. Default interval 64 KiB from process start
   (`DEFAULT_SAMPLING_INTERVAL`; `main` then applies `--memory-sampling-interval-kib`, capped at 2^40 bytes by
   `set_sampling_interval`); `pthread_atfork` keeps the mutex consistent.
3. **Fast path** (`do_allocate`): `need_sample(size)` subtracts `size + 16` from the thread-local `countdown`; if not
   crossed, forward to the real allocator and add the real chunk size to the thread's exact counter
   (`add_live_bytes`, one of 4096 cache-line-padded per-thread counters, then a shared atomic). No locks. A new
   countdown is `floor(E * T) + 1` for exponential `E` from a thread-local xorshift64* generator, which is seeded from
   the clock and its address on the first draw, or by `set_random_seed` (used by `heap-sampler-test bias`).
4. **Slow path** (countdown crossed, about once per interval bytes): `sample_allocate` places the block in the
   reserved region - small blocks (<= 2016 B, align <= 16) in 16-byte-class slots of slab pages (never freed); the
   32-byte `SampleInfo` is at the start of the slot and the returned pointer is `slot + 32` (never page-aligned, which
   is how `sample_free` tells slots from runs); bigger blocks in power-of-two page runs with `RunInfo` per first page;
   >= 32 MiB runs are re-mapped with commit accounting (`commit_pages`, `MAP_FIXED` without `MAP_NORESERVE`); freed
   runs <= 1 MiB (`MAX_CACHED_RUN_CLASS` 8) are cached while the cache is <= 8 MiB, others are returned to the OS
   outside the lock (`decommit_pages`: committed runs re-mapped `MAP_NORESERVE`, others `madvise(MADV_DONTNEED)`).
   If the region is exhausted, `sample_allocate` returns `nullptr` and the block goes to the real allocator
   unsampled. `realloc` of a non-sampled block re-draws sampling for the new size (it can move into the region);
   a sampled page run may be resized in place (`sample_reallocate_in_place`). Under `SamplerLock`: `add_sample`
   computes `chunk`, weight
   `chunk / (1 - exp(-(n+16)/T))`, and attributes it to the owner of the **current context**
   (`td::Scheduler::context()`), adding `weight` to `owners[o].bytes[part]` and `weight*(weight-chunk)` to the variance.
5. **Free**: `is_sampled_block(ptr)` is a single range comparison against the region; sampled -> `sample_free`
   (subtract under lock; owner generation mismatch -> owner 0); otherwise real `free` and exact counter update.
   A block freed on another thread/context still decrements its original owner.
6. **Owners and contexts**: `owners[65536]` (0 = unattributed) with a `generation` bumped on create/destroy, so samples
   and context entries of a destroyed owner fall to owner 0 without scanning; `context_table` is a 65536-slot
   linear-probing table (max 3/4 full) `context -> {owner, part, generation}`; `PartGuard` sets a thread-local
   `part_override`, which `get_context_owner` applies **only if the current context is registered** (in an
   unregistered context the allocation stays owner 0, part 0). Freed owner slots are reused (`free_owners`), so the
   65535 limit is on concurrently existing `BotMetrics` objects.
7. **Audit mode** (`TELEGRAM_BOT_API_MEMORY_AUDIT=1`): every non-sampled block gets a 16-byte `AuditHeader`
   (owner/part/generation/chunk) and per-thread mmapped tallies; owner lookups use a 64-entry thread-local cache keyed
   by `context_version`. Only for verification.
8. **Reading**: `get_owner_stats` / `get_stats` take the mutex; `get_stats` sums per-thread counters (relaxed) plus
   `total_sampled_bytes`, and reports sampler overhead and lock/operation timing histograms.

#### 8.6 CpuSampler (CPU accounting)

1. `ClientManager::start_up` -> `start_cpu_sampling()` (if `--cpu-sampling-rate-hz > 0`, default 100): `CpuSampler::init()`
   installs a process-wide `SIGPROF` `SA_SIGINFO|SA_RESTART` handler (if it fails - or the platform lacks
   `SIGEV_THREAD_ID` - `LOG(ERROR) "Failed to start CPU sampling"`, `cpu_sampling_period_` stays 0 and no CPU/thread
   families are exported), then one `CpuSampler` per scheduler 0..11 (`SharedData::get_thread_count()`) via
   `create_actor_on_scheduler`, owned by `ClientManager::cpu_samplers_`.
2. `CpuSampler::start_up` (on its target thread): `timer_create(CLOCK_THREAD_CPUTIME_ID)` with
   `SIGEV_THREAD_ID` = this thread, period `1/rate` (min 1 ms), `sival_ptr = ThreadState*`.
3. Signal handler: ignores signals with `si_code != SI_TIMER`; adds `1 + si_overrun` samples for
   `(uint64)td::Scheduler::context()` (0 -> key 1 "unknown") into the **active** of two 1024-slot tables (64 probes,
   overflow -> unknown). Async-signal-safe, no allocation, context never dereferenced.
4. Every 50 ms `timeout_expired` measures the timer lag into a histogram; every 20th probe (1 s) `flush()` swaps the
   tables with signal fences, copies non-empty slots, adds thread CPU time and OS tid, and calls the callback **on the
   sampler's thread**, which does `send_closure(ClientManager, &ClientManager::on_cpu_samples, samples)`.
5. `ClientManager::on_cpu_samples` (sched 4): `BotMetrics::add_cpu_samples(ctx, n)` or
   `unattributed_cpu_samples_ += n`; per-thread CPU time, lag histogram and a 60-entry ring of max lags
   (`ThreadStats::recent_max_lags`). The lookup happens up to ~1 s after the samples were taken, so samples of a context
   unregistered in between (a bot closed or restarted) count as unattributed.
6. `tear_down` (on `ClientManager::finish_close` -> `stop()` -> `cpu_samplers_` destroyed -> `ActorOwn` hangup ->
   `CpuSampler::hangup` -> `stop()`) calls `timer_delete` before freeing the state.

#### 8.7 /metrics assembly

`HttpStatConnection` (token check, section 1) -> `send_closure(ClientManager::get_metrics, promise, args)` ->
`get_metrics`: once `close_flag_` is set it fails the promise with `Status::Error(500, "Closing")`, and
`HttpStatConnection::on_result` then closes the socket without any HTTP response (`HttpConnectionBase::write_error`;
section 1; probe at synthesis); otherwise it picks authorized bots (`was_authorized_`), newest
`first_start_time_` per bot label (`get_bot_label`: bot id, `_test` suffix for test DC); `declare_metrics(writer)`
declares **all** families (`ClientManager::declare_metrics` calls `BotMetrics::declare_metrics` between the server and
the per-bot `ClientInfo` families, which fixes the page order); bot memory of **all** listed bots is summed for
`tgbotapi_memory_unattributed_bytes`; per bot (or only the `?bot=<label>` one) `add_bot_metrics` (->
`BotMetrics::write_metrics` + `ClientInfo` gauges, which are always written, + `Client` gauges via
`client_.get_actor_unsafe()` - `tgbotapi_bot_info`, pending updates, cache stats - which are skipped while
`client_` is empty during a restart); server families only without the `?bot=` filter (`add_server_metrics`:
`/proc` stats, `HeapSampler::get_stats` if sampling is on, thread stats with one `/proc/self/task/<tid>/io` read per
scheduler thread, counters); `writer.finish()` drops families without samples. All on scheduler 4, synchronously.

`MetricsWriter`: `declare` CHECKs uniqueness; `add` on an undeclared name is a `LOG_CHECK` (**process abort**), and
`add` on a histogram family / `add_histogram` on a non-histogram family is a `CHECK`; histograms take non-cumulative
counts with one more element than bounds (`CHECK`); doubles `%.6f`, bounds `%g`; label text is written verbatim.

#### 8.8 Build

```
cmake configure
  ├─ TELEGRAM_BOT_API_APPLY_TD_PATCHES=ON (default):
  │    glob td-patches/*.patch (sorted); bare git dir <build>/td-patches-git;
  │    for each: `git apply --reverse --check` in td/  -> already applied: skip
  │              else `git apply --whitespace=nowarn`  -> failure: FATAL_ERROR
  ├─ (ON or OFF, while td-patches/0002-container-retired-slots.patch exists) td/tdutils/td/utils/Container.h
  │    must contain a changed line of each function changed by 0002 -> else FATAL_ERROR; no td/ -> FATAL_ERROR
  ├─ (ON or OFF, always) td/td/telegram/ must contain markers of td-patches 0003, 0004 and 0005 -> else FATAL_ERROR
  ├─ add_subdirectory(td EXCLUDE_FROM_ALL)
  ├─ telegram-bot-api  (sources listed explicitly; links memprof tdactor tdcore tddb tdnet tdutils; rt if needed)
  │    + TELEGRAM_BOT_API_HEAP_SAMPLING (ON) && Linux && !MEMPROF && no " -static " in flags
  │        -> compile definition + ${CMAKE_DL_LIBS}
  ├─ restart-test-fake-auth   (EXCLUDE_FROM_ALL; tdmtproto tddb tdutils)
  ├─ restart-test-fake-updates(EXCLUDE_FROM_ALL; tddb tdutils)
  ├─ restart-test-fake-dc     (EXCLUDE_FROM_ALL; test/restart/fake_dc.cpp; tdcore tdmtproto tddb tdnet tdutils)
  ├─ restart-test-hold-read   (EXCLUDE_FROM_ALL; test/restart/hold_read.cpp; a library for LD_PRELOAD)
  ├─ heap-sampler-test        (EXCLUDE_FROM_ALL; test + HeapSampler.cpp, always with the definition; tdactor tdutils dl)
  ├─ container-test           (EXCLUDE_FROM_ALL; tdutils)
  └─ handover-test            (EXCLUDE_FROM_ALL; test + Handover.cpp; tdapi tdutils)
```

* **Docker** (`Dockerfile`): stage 1 `debian:bookworm-slim` + `ca-certificates cmake g++ git gperf libssl-dev make
  zlib1g-dev`, `COPY . .` (`.dockerignore` drops `.git`, `build`, `build-*`, `**/__pycache__`; only the top-level
  `.git` is dropped, so the submodule's `td/.git` gitfile is a broken link - why the patch loop uses its own git dir),
  fails early if `td/CMakeLists.txt` is missing, Release build of `telegram-bot-api` only with `-j $BUILD_JOBS`
  (`ARG`, default 4; TDLib needs up to 3 GB per job). Stage 2: `ca-certificates libssl3 zlib1g`, system user
  `telegram-bot-api` (home `/var/lib/telegram-bot-api` = data volume), `/tmp/telegram-bot-api` owned by it,
  `ENV TELEGRAM_DIR/TEMP_DIR/HTTP_PORT(8081)/HTTP_STAT_PORT(8082)`, `USER telegram-bot-api`, `VOLUME`,
  `EXPOSE 8081 8082`, `ENTRYPOINT ["docker-entrypoint.sh"]`. No healthcheck; the server is PID 1 (`exec`).
* **Entrypoint** (`docker/entrypoint.sh`): for each env var from `compgen -e` named `TELEGRAM_*` except
  `TELEGRAM_API_ID`, `TELEGRAM_API_HASH`, `TELEGRAM_HTTP_STAT_TOKEN`, `TELEGRAM_BOT_API_*`: `--<lower, _->->`,
  `true` -> flag, `false`/empty -> omitted, else `--name=value`; container args appended last (they override).
  The three secrets are read by `main` via `getenv`.
* **CI** (`.github/workflows/docker.yml`, "Release"): only `workflow_dispatch` with the boolean input `prerelease`;
  nothing runs on push or pull requests. `concurrency: release-<ref>`, permissions `contents: write` and
  `packages: write`. `actions/checkout@v4` with `submodules: recursive` (shallow). The step "Choose the tag" reads V
  from `project(TelegramBotApi VERSION V ...)` as written and fails unless `version_ = "V";` is in
  `telegram-bot-api.cpp`. On `refs/heads/master` it fails unless the commit is still the head of `master`
  (`git ls-remote origin refs/heads/master`), because a re-run keeps "the same `GITHUB_SHA` (commit SHA) and
  `GITHUB_REF` (git ref) of the original event"
  (https://docs.github.com/en/actions/how-tos/manage-workflow-runs/re-run-workflows-and-jobs), so an old run would
  release an old commit under a new number and move `:latest` back. It reads the tags (`git ls-remote --tags origin`),
  fails if the commit already has a final tag `vV.<n>`, and picks `vV.<N>`, N = 1 + the highest n of the tags matching
  `^vV\.[0-9]+$` (numeric sort; rc, 4-part and other tags don't count), or `vV.<N>-rc<K>` for a pre-release, K = 1 +
  the highest K of the tags `vV.<N>-rc<K>`. Then Buildx, `docker/login-action@v3` (only with a tag, `GITHUB_TOKEN`),
  `build-push-action@v6` (no build cache configured), which pushes `ghcr.io/<owner/repo lower-cased>:<tag>` plus
  `:latest` if the tag has no `-`. The last step (only with a tag) unshallows the clone, fetches
  `tdlib/telegram-bot-api` `master` and runs `gh release create <tag> --target <commit> --generate-notes` with the
  notes "Bot API V, upstream tdlib/telegram-bot-api@<merge base>"; the API creates the tag, so a failed build leaves
  none. The permissions of `GITHUB_TOKEN` have no `workflows` key, so this step fails, after the image is pushed, for
  a commit that changes `.github/workflows` and stopped being the head of `master` during the build ("The `workflow`
  scope or `workflows:write` will be required when creating a release that targets a commit SHA that modifies an
  Actions workflow file and that SHA does not have an existing `ref` (branch head or tag)",
  https://github.blog/changelog/2023-11-02-github-actions-enforcing-workflow-scope-when-creating-a-release/); a
  re-run is then refused by the head check, and a run on the new `master` takes the same tag. The first release is
  such a commit. One run builds and tags because a tag created with `GITHUB_TOKEN` starts no workflow ("events
  triggered by the GITHUB_TOKEN will not create a new workflow run",
  https://docs.github.com/en/actions/how-tos/write-workflows/choose-when-workflows-run/trigger-a-workflow). On other
  branches the run only builds. Timeout 120 min.
  **No tests run in CI.**

#### 8.9 Tests

| Layer | Entry | Needs | What it proves |
|---|---|---|---|
| Allocator | `heap-sampler-test [stress exact attribution edge api limits drift bias first accuracy overhead]` | build target; re-execs itself with `GLIBC_TUNABLES=...tcache_count=0:arena_max=1` (glibc) or `MALLOC_CONF=tcache:false` (jemalloc) for exact comparisons; contexts are faked by writing `td::Scheduler::context()` directly (`set_context`) | Exact counter, unbiasedness/variance, API edge cases, attribution, fork safety |
| Container | `container-test` | build target; about 1 s | td-patch 0002: after 16,777,215 releases of a slot it is not reused, counted, listed or reachable by an id (including 0); `reset_id` never makes a live slot look retired; a moved-from container is empty. Fails with stock TDLib |
| Tool self-tests | `test/verify/test_tools.py` | Python only | `testlib` parsing/checking, statistics of `latency_ab.py`, `verify_memory_accuracy.py` |
| Docs | `test/test_docs.py` | Python only | Declared metric names == names in `METRICS.md`; every `--option`/`TELEGRAM_X` in docs exists |
| Server | `test/restart/restart_test.py <build> [--server-arg=...] [scenario...]` | `telegram-bot-api`, both fake tools; no network | Restarts, policies, options, stat token, metrics, CPU/memory attribution (18 scenarios, about 4-5 min); with `--server-arg=--tdlib-restart-hot-handover` 15 of them as hot handovers without the key step (bots without `session_count`) |
| Hot handovers | `test/restart/hot_handover_test.py <build> [scenario...]`, `handover-test telegram-bot-api/Client.cpp` | the same; bots with a fake `session_count` of 4, or 1 or none | Hot handovers without a prepared key: key step, cut, failures, kills, drain, metrics, bots with 1 main session, a failed option at the start, no usual restart with the flag, the restart policies with old instances alive; the gate table, dedup and the copy |
| Docker | `test/test_docker.py <build> [--image IMG]` | `telegram-bot-api`, `restart-test-fake-auth` (+ docker for `--image`) | Entrypoint mapping (with a fake `telegram-bot-api` on `PATH`), secrets not in argv, real server via entrypoint, invalid option stops it, image |
| All | `test/run_all.sh <build>` | builds the 5 targets itself; jemalloc runs only if `libjemalloc.so.2` is found | Everything except long experiments and `--image` |

**Offline bots.** `testlib.prepare_work_dir` runs `restart-test-fake-auth <dir>/<token>/td.binlog <bot_id>`, which
opens the binlog with `DbKey::raw_key("cucumber")`, and writes into the `BinlogKeyValue` with magic `0x4327`:
`auth=ok`, `auth_is_bot=true`, `my_id`, `main_dc_id=2`, fake `auth1..auth5` `mtproto::AuthKey`s with the auth flag.
TDLib then reaches `authorizationStateReady` without network. The two test bot ids are TDLib's built-in service bots
(`UserManager::get_anonymous_bot_user_id` = 1087968824, `get_channel_bot_user_id` = 136817688), so `getMe` works
offline; anything needing Telegram servers never completes (used deliberately: `start_hanging_request`, short
`http_timeout`s). `restart-test-fake-updates <dir>/tqueue.binlog <bot_id> <n>` (server stopped: the binlog is
locked) replays the queue and pushes `n` events `"message":{...}` with queue id = bot id (`get_tqueue_id` for the
production DC), expiring in 24 h; their TQueue ids become `update_id`s.

**`TestServer`** (`restart_test.py`, subclass of `testlib.Server`): `TestServer(name, args=(), update_count=0,
second_bot=False, extra_bots=(), expected_errors=(), stat_token=STAT_TOKEN, env=None, session_count=None, local=True)`;
fresh work dir `WORK_ROOT/<name>` (`rmtree` first, so names must be unique per run), `prepare_work_dir`, then
`testlib.Server.start` runs `telegram-bot-api --api-id=1 --api-hash=test --local -p .. -s .. -d .. -l log.txt -v 2`
(without `--local` if `local=False`) with
`TELEGRAM_HTTP_STAT_TOKEN` (random free ports), waits up to 30 s until the stat port answers; `stop()` sends `SIGTERM`
and waits 60 s. On clean exit `TestServer.__exit__` asserts exit code 0 and **no `[ 0]`/`[ 1]` log lines** except
substrings in `expected_errors`; on an exception the server is killed. `api()` counts answered requests of the first
bot per `(method lower-cased, code)` (`unknownMethod` -> `unknown`);
`check_request_metrics()` asserts `tgbotapi_bot_requests_total` matches exactly. `metrics()` always runs
`check_metrics_page` (one HELP/TYPE per family, counters iff `_total`, no duplicates, no token-like strings,
histogram consistency).

#### 8.10 Upstream status (at cbd8511 vs upstream/master 5df614c)

* `origin/master` (cbd8511, Bot API 10.3, TDLib bc9c263e 1.8.67) is 36 commits ahead of base e3e9dd8 and **56 commits
  behind** `upstream/master` (Bot API 10.5, TDLib `f10611ee` 1.8.71; four TDLib bumps 6de8a78, bc83dc8, 1c80014,
  df71f09). The next commit of `origin/master`, 767ced9 (README "Known limitations" plus a one-line
  `test/test_docs.py` change that allows the docker option `--env-file`), changes no code.
* Upstream touches (`git diff --numstat e3e9dd8 upstream/master`): `Client.cpp` (+1176/-276 lines incl. widgets,
  ephemeral messages, `setMySettings`; c1bba70 replaces
  `template <class OnSuccess>` callbacks with `td::Action` typedefs `OnUserChecked`, `OnChatChecked`, ...),
  `Client.h` (+104/-62), `ClientManager.{h,cpp}` (IP flood map -> `td::ExpiringFlatHashMap<string,
  FloodControlFast> flood_controls_{60 * 60}`, `IPAddress::get_ip_address`), `WebhookActor.cpp`/`telegram-bot-api.cpp`
  (`run_on_scheduler` lambdas without `td::Unit`), versions in `CMakeLists.txt`/`main` (`10.3` -> `10.5`), `td`
  submodule. TDLib bc9c263e -> f10611ee in the layers the server uses: `tdactor` (`SleepActor`, `Scheduler*`,
  `ConcurrentScheduler` move to `SimpleAction`; new `tdutils/td/utils/Action.h`), `tdnet` (`HttpConnectionBase.cpp`,
  private `HttpReader::open_temp_file` signatures, `Socks5.cpp` - internal only); `tddb/td/db/TQueue.h` and
  `BinlogKeyValue.h` unchanged (`git diff --stat bc9c263 f10611ee` in a TDLib clone that has both commits).
* `git merge-tree --write-tree origin/master upstream/master` -> tree e66873fa, **one textual conflict**:
  `telegram-bot-api/Client.cpp` `Client::fail_query_flood_limit_exceeded` (fork: `PromiseCreator::lambda` +
  `QueryFailReason::ServerFlood`; upstream: `SleepActor` with a plain lambda). `ClientManager.cpp` auto-merges
  (fork's `RejectReason::IpFloodLimit` counter survives in the new flood-control block).
* **Auto-merged but will not compile** with TDLib 1.8.71 (determined by reading `SleepActor.h`, `Action.h`,
  `Scheduler-decl.h` at f10611ee; not compiled): fork-only `ClientManager::schedule_periodic_tasks` (~L201,
  `SleepActor` + `PromiseCreator::lambda`; `Action` would wrap a `Promise`, which has no `operator()`) and the
  `malloc_trim` call in `ClientManager::run_periodic_tasks` (~L234, `run_on_scheduler(..., [](td::Unit) {...})`);
  both are still Promise-style in the merged tree (~L204/~L236 of e66873fa `ClientManager.cpp`), while every other
  `SleepActor`/`run_on_scheduler` site of the merged `Client.cpp`, `WebhookActor.cpp` and `telegram-bot-api.cpp` is
  already a plain lambda from upstream. Lines added by the fork to `Client.cpp` contain no new
  `SleepActor`/`run_on_scheduler` call sites and no `check_*` helper calls (the fork only edited the body of the
  conflicting `SleepActor` lambda; its other new `PromiseCreator::lambda`, for `WebhookActor::pause`, targets a
  `td::Promise<td::Unit>` parameter and is unaffected).
* **td-patch vs 1.8.71**: strict `git apply --check` fails on `AudiosManager.h` (class is now
  `final : public Actor` with `AudiosManager(Td *td, ActorShared<> parent)`), `MessagesManager.h`, `UserManager.h`
  (context lines). With GNU `patch` default fuzz: all hunks apply except `AudiosManager.h` (`MessagesManager.h` and
  `UserManager.h` with fuzz 1, at the right place - right after `class ... final : public Actor {`; `td_api.tl`
  hunks at offsets +1200/+2235, still after `storageStatisticsFast`/`getStorageStatisticsFast`); with `-F3`
  `AudiosManager.h` "succeeds" but puts `friend class Requests;` **into the include block** (checked on an extracted
  copy). All members read by `Requests::on_request(getMemoryObjectCounts)` still exist with the same declared types in
  1.8.71 headers (checked for all 26 containers, e.g. `WaitFreeHashMap` with `calc_size()`); `Td::audios_manager_` is
  still `unique_ptr<AudiosManager>` (plus a new `audios_manager_actor_`); `Requests::td_actor_`,
  `Td::send_result` and the `CHECK_IS_USER()` line of `getStorageStatisticsFast` are unchanged; the number of
  `messages.set/erase` sites in `MessagesManager.cpp` is the same (8) in both versions, so `loaded_message_count_`
  needs no new update sites (rough check, unverified beyond that).
* **Behaviour change after the sync**: a 1.8.71 `SleepActor` never calls its action if it is destroyed before the
  timeout (scheduler shutdown); a `PromisedQueryPtr` captured in it is then answered by `PromiseDeleter` (429,
  `retry_after` 5, reason `dropped`) instead of the old lost-promise path (`Result` error -> the lambda still ran and
  answered with its own error, e.g. `server_flood`).

### Actors, threads and lifetimes (which scheduler/thread, actor ownership ActorOwn/ActorShared/ActorId, who creates/destroys what, message passing via send_closure/promises)

| Object | Thread | Created by / owned by | Destroyed | Messaging |
|---|---|---|---|---|
| `CpuSampler` x12 | its scheduler 0..11 (0 = main thread) | `ClientManager::start_cpu_sampling`; `ActorOwn` in `cpu_samplers_` | `ClientManager` stop -> hangup -> `stop()` -> `tear_down` (`timer_delete`) | callback on own thread -> `send_closure(ClientManager::on_cpu_samples)` once a second |
| `SIGPROF` handler | any scheduler thread, async | `CpuSampler::init` (process-wide) | never uninstalled | writes `ThreadState` of the interrupted thread only |
| `BotMetrics` | scheduler 4 only (not thread-safe) | `ClientInfo` ctor (`shared_ptr`), shared by `Client`, `WebhookActor`, `BotStatActor` | last `shared_ptr` (after `ClientManager::hangup_shared` erases `ClientInfo`) -> `destroy_owner` | direct calls |
| `get_cpu_contexts()` map | scheduler 4 only | leaked static | never | `register/unregister/add_cpu_samples` |
| `HeapSampler` state | any thread | static, initialized by the first allocation | never | `pthread_mutex` for samples/owners/contexts; per-thread counters otherwise |
| `ActorContext` of a `Client` | scheduler 4 | `Client::start_up` (`shared_ptr`, inherited by child actors) | with the last actor holding it; registrations are removed in `~Client` | - |
| `SleepActor` | creator's scheduler; `need_context = false`, so its callback runs in the scheduler's default (unattributed) context | `create_actor(...).release()` | itself after the timeout; at scheduler shutdown (old API: lost promise fires the lambda with an error; 1.8.71: action destroyed uncalled) | promise/action |
| `RunOnSchedulerWorker` | target scheduler | `Scheduler::run_on_scheduler` (inherits the caller's context, so e.g. certificate work and the database copy of a hot handover started by a `Client` are attributed to that bot; `ClientManager::warm_up_threads` starts one per scheduler at the start in the unregistered context of `ClientManager`) | after running the action once | - |
| `td::ClientActor` + `Td` | scheduler 0 (Td's helpers on 1-3) | `Client::start_up`, `ActorOwn td_client_` | `Client` closing (section 4) | `request` / `TdCallback` |

### State and persistence (in-memory state, on-disk files, formats)

* All accounting state is **in memory only**; counters restart from zero with the process. Cumulative per-bot
  values survive TDLib restarts because they live in `BotMetrics`/`ClientInfo`, not in `Client`. When a bot is
  removed before authorization, its response counts and CPU samples are folded into
  `unauthorized_bot_requests_` / `unattributed_cpu_samples_` (`ClientManager::hangup_shared`).
* TDLib statistics in `BotMetrics` (`set_storage_statistics`, `set_tdlib_object_counts`) are refreshed by
  `Client::update_tdlib_statistics` once right after authorization (`Client::on_update_authorization_state`) and then
  once per `TDLIB_STATISTICS_PERIOD` (60 `PERIODIC_TASK_PERIOD` = 1 s ticks of `ClientManager::run_periodic_tasks`,
  bot `id + tick` modulo 60, so requests are spread over bots); at most one request of each kind is in flight
  (`is_storage_statistics_request_active_`, `is_memory_object_counts_request_active_`); skipped while closing, logging
  out or restarting.
* On disk the fork adds nothing at runtime. Build-time state: `<build>/td-patches-git` (bare repo) and the patched
  `td/` working tree (hidden from `git status` by `ignore = dirty`); generated `td/td/generate/auto/...`.
* Test artifacts: `restart_test.py` uses `tempfile.mkdtemp('telegram-bot-api-restart-test-')`, removed at the end;
  each server's `log.txt` is inside its work dir (gone after the run - copy it on failure if needed).

### Errors, limits and flood control

| Limit | Value (code) | Effect when exceeded |
|---|---|---|
| Heap owners | 65535 live (`MAX_OWNERS` = 65536, owner 0 = unattributed; destroyed owners are reused) | `create_owner` returns 0: the bot's memory is unattributed, bot memory limit never fires |
| Heap contexts | 49152 live (3/4 of `CONTEXT_TABLE_SIZE`) | new contexts ignored silently -> unattributed; about 2 contexts per bot |
| Exact per-thread counters | 4096 threads | further threads share one atomic |
| Sampled block size / alignment | <= 64 GiB, alignment <= 4 KiB | never sampled (still counted exactly) |
| Bootstrap buffer | 1 MiB | `abort()` "Bootstrap memory is exhausted" |
| CPU table per thread per second | 1024 slots, 64 probes | overflow -> unattributed |
| `--cpu-sampling-rate-hz` / `--memory-sampling-interval-kib` | 0..1000 / 0..1048576 (rejected otherwise, `scenario_options`) | 0 disables; disabled memory accounting also disables `--tdlib-restart-bot-memory-limit-mib` with `LOG(ERROR)` |
| `MetricsWriter` | undeclared family; wrong `add`/`add_histogram` for the type; wrong histogram count array size | `LOG_CHECK`/`CHECK` abort |
| `BotMetrics::on_update` | `update_type < 64` (`MAX_UPDATE_TYPES`) | `CHECK`; `Client::get_update_type_count` also has `static_assert(UpdateType::Size <= MAX_UPDATE_TYPES)` |
| Sampler failures | non-4K pages, `mmap` failure | message to fd 2, sampling disabled; missing allocator symbols -> `abort()` |
| `CpuSampler` failures | `CpuSampler::init` (`sigaction`) / `timer_create`/`timer_settime` | `LOG(ERROR)` (breaks `restart_test` error check); no CPU accounting at all / that thread unsampled |
| `/metrics` during shutdown | `close_flag_` | promise error 500 `Closing` -> connection closed **without** an HTTP response (`write_error`; probe) |

No flood control in this area; `/metrics` and `/` are gated only by the stat token (section 1).

### Interfaces with other components (inbound/outbound calls)

* **Inbound to the samplers**: every allocation in the process (malloc interposition); every `SIGPROF` tick;
  `BotMetrics::register_context/unregister_context` from `Client`; `HeapSampler::PartGuard` in
  `Client::add_update_impl`; `HeapSampler::set_sampling_interval` from `main`.
* **Inbound to `BotMetrics`**: `BotStatActor` (responses with method id and `QueryFailReason` from `Query`),
  `ClientManager::on_query_abandoned` (sent by `HttpConnection::hangup` when the connection closes before the answer;
  the token and method are remembered in `HttpConnection`), `Client` (input files, updates, fetched
  updates, downloads, TDLib update count, storage/object counts), `WebhookActor` (delivery results, dropped updates).
* **Outbound**: `BotMetrics::get_restartable_memory` feeds `ClientManager::check_restarts` (heaviest bot, bot
  memory limit); `get_metrics` result goes to `HttpStatConnection`; `Client::update_tdlib_statistics` calls the
  patched TDLib methods `getStorageStatisticsFast` and `getMemoryObjectCounts`.
* **Build/test interfaces**: `test_docs.py` greps `declare("tgbotapi_...")` in `BotMetrics.cpp` and
  `ClientManagerMetrics.cpp`, and quoted option names in `telegram-bot-api.cpp`; `test_docker.py` and the entrypoint
  rely on option names == lower-case env suffixes; restart tests parse stat-page keys (`tdlib_restart_count`,
  `tdlib_failed_restart_count`, `tdlib_restart_requested`, `bot_count`) and log lines (`Start graceful restart of
  TDLib instance of bot <id> with uptime <s> because of <reason>` - word positions 8 and 11 are parsed -,
  `because of bot memory limit`, `Released free memory`): changing these texts breaks `restart_test.py`.

### Changes of this fork in this area (vs upstream e3e9dd8)

All of the following are new (`git diff e3e9dd8 origin/master --stat`): `HeapSampler.{h,cpp}` (1633 lines),
`CpuSampler.{h,cpp}`, `BotMetrics.{h,cpp}`, `MetricsWriter.{h,cpp}`, `ClientManagerMetrics.cpp`, `td-patches/`,
`Dockerfile`, `docker/entrypoint.sh`, `.dockerignore`, `.github/workflows/docker.yml`, the whole `test/` tree,
`METRICS.md`, `RESTARTS.md`, `VERIFICATION.md`. Modified: `CMakeLists.txt` (+76: patch loop, new sources, librt,
heap-sampling option, test targets), `.gitmodules` (`ignore = dirty`), `README.md` (fork section, Security, Docker),
and integration points in `Client.{h,cpp}`, `ClientManager.{h,cpp}`, `ClientParameters.h` (+19), `WebhookActor`,
`Stats.h`, `Query`, `HttpConnection`, `HttpStatConnection`, `telegram-bot-api.cpp` (covered in sections 1-6); 47 files,
+9802/-40 in total. Upstream has no tests, Docker or CI image build (`git ls-tree upstream/master` has only
`telegram-bot-api/`, `td`, `CMakeLists.txt`, `README.md`, `build.html` and dotfiles).

### How to extend (concrete recipes: exactly which places to touch, in order, for typical modifications in this area)

**R1. Add a per-bot metric.**
1. `BotMetrics.h`: add state and an `on_<event>(...)` method (or a value to an existing enum before `Size` **and** its
   `*_NAMES` array in `BotMetrics.cpp`; `has_all_names` static_asserts the count).
2. `BotMetrics.cpp`: in `declare_metrics` add `writer.declare("tgbotapi_bot_<what>_<unit>[_total]", Type::..., "help")`
   with the name literal **immediately** after `declare(` (the doc test regex is `declare\("(tgbotapi_\w+)"`, and it
   scans only `BotMetrics.cpp` and `ClientManagerMetrics.cpp` - a family declared anywhere else is invisible to
   `test_docs.py`, so its `METRICS.md` entry would fail as "documented metrics, which do not exist").
   Counters must end in `_total`, nothing else may (`check_metrics_page`). In `write_metrics` emit samples with labels
   starting with `bot_label`; escape free text with `MetricsWriter::escape_label_value`; never put a token in labels
   (`check_metrics_page` rejects any `\d+:[A-Za-z0-9_-]{20,}`). A family with no samples is omitted by `finish()`, so
   a test that expects the name must first cause a sample (or always `add` a 0, as the webhook/download families do).
3. Call `metrics_->on_<event>()` from `Client`/`WebhookActor`/`BotStatActor` **on scheduler 4**; from another thread,
   `send_closure` to `Client` first.
4. `METRICS.md`: document the name (exact set equality is tested; histogram suffixes are stripped).
5. Tests: assert values in `scenario_metrics` (or a new scenario) with `metric_sum(values, name, bot=BOT_ID, ...)`.
   Remember: per-bot families are exported only for authorized bots and only for the newest token of a bot id.

**R2. Add a server-level metric.** State in `ClientManager.h` (or an atomic in `SharedData` if written off
scheduler 4, like `query_count_`); `ClientManager::declare_metrics` + `add_server_metrics` in
`ClientManagerMetrics.cpp`; `METRICS.md`; a test. Keep `get_metrics` cheap: it runs on the thread of all `Client`s.

**R3. Add a command-line option.** `telegram-bot-api.cpp` (`options.add_checked_option` / `add_option` for a flag;
validate the range in an `options.add_check([&] {...})` lambda, which returns `td::Status::Error(...)` -> usage and
exit; units suffix `-seconds/-mib/-kib/-hz` per the README rule) -> `ClientParameters` field -> consumer; README option
table; `scenario_options` for rejected values. Docker gets it automatically as `TELEGRAM_<NAME>` (a flag via `=true`;
an option whose value is literally `true`/`false` cannot be passed this way). If it is a secret, read it with
`getenv` in `main` and add it to the skip list in `docker/entrypoint.sh` and to `test_entrypoint`; if the variable
has no option of the same name, also add it to the exceptions of `test_documented_variables_exist` in
`test/test_docs.py` (it requires `TELEGRAM_<X>` in docs to match a quoted `"<x>"` in `telegram-bot-api.cpp`, except
`API_ID`, `API_HASH` and `BOT_API_*`).

**R4. Attribute CPU/memory of new work to a bot.** Actors created by `Client` (with `create_actor` or
`create_actor_on_scheduler`, on any thread) inherit its context: nothing to do - except actors with
`ActorTraits<T>::need_context == false` (`SleepActor`, `MultiPromiseActor`): work done directly in their callbacks is
unattributed; `send_closure` from there into the `Client` is fine. An actor with its own `set_context(...)` must be
registered with `metrics_->register_context(reinterpret_cast<td::uint64>(ctx.get()), part, owner)` **on scheduler 4**
and unregistered in the owner's destructor (`BotMetrics::unregister_context(ctx, owner)`), keeping the id in a list
like `Client::cpu_contexts_`. Shared structures allocated in a bot context but living beyond restarts: wrap the
allocation in `HeapSampler::PartGuard` (only effective in a registered context). A new memory part: append it to
`MemoryPart` after `Updates` (the first values are shared with `CpuPart` and `PART_NAMES`) + `PART_NAMES` +
`HeapSampler::PART_COUNT` (static_asserts tie them; `SampleInfo::part` and `AuditHeader::part` are 8 bits; the audit
tally grows by 65536 int64 per part) + `get_restartable_memory` decision + `METRICS.md`.

**R5. Use a TDLib capability that needs a source change.** Edit `td/` (add TL to `td/td/generate/scheme/td_api.tl`,
declare and implement `Requests::on_request(uint64 id, const td_api::<fn> &request)` in
`td/td/telegram/Requests.{h,cpp}` - mandatory, see 8.2; answer with `send_closure(td_actor_, &Td::send_result, id,
...)` or `CREATE_REQUEST_PROMISE()`; private manager fields need a `friend class Requests;`), then save it as
`td-patches/0008-<name>.patch` (`0006` and `0007` are the test-only patches of `handover/`, which the harness image
copies to `td-patches/`) with a description header before the first `diff --git` (`git -C td diff -- <its
files>`, as in `td-patches/README.md`; new files in `td/` appear in `git diff` only after `git -C td add -N <file>` -
standard git behaviour, not tested here), list it in the README table. Patches should change different files, because
each one is recreated from `git diff` of its files (the patches `0003`, `0004` and `0005` share files with earlier
patches and are recreated in order, see `td-patches/README.md`): `0001` already changes `td_api.tl` and
`Requests.{h,cpp}`, so a new TDLib method is added to `0001` (recreate it with the README command, adding new files to
its file list) unless the new patch changes only files no other patch touches. Then
**re-run cmake** (`file(GLOB)` has no `CONFIGURE_DEPENDS`; patches are checked only at configure; patches apply in
name order, so `0008` sees `0001`-`0005` applied). In `Client`:
declare `class TdOn<X>Callback;` in `Client.h`, define `class Client::TdOn<X>Callback final : public TdQueryCallback`
in `Client.cpp` (check `td_api::error::ID` first, then `move_object_as<td_api::<result>>`), send with
`do_send_request(make_object<td_api::<fn>>(), td::make_unique<TdOn<X>Callback>(this))`; guard periodic requests with
an "active" flag like `is_memory_object_counts_request_active_`. Keep patches read-only/minimal: every TDLib bump must
re-apply them.

**R6. Add an integration scenario.** In `test/restart/restart_test.py` write `def scenario_<name>():` using
`with TestServer('<name>', [args], update_count, second_bot=..., expected_errors=[...]) as server:`; drive it with
`server.api(...)`, `server.stats()`, `server.metrics()`, `server.request_restart()`, `wait_for(...)`, `Hook`, `Load`;
finish with `server.check_request_metrics()` if you used the first bot (add requests sent outside `server.api`, e.g.
`upload()`, to `server.calls` manually). Append `'<name>'` to `SCENARIOS` (`main` rejects names not in it and calls
`globals()['scenario_' + name]`). Use a distinct `TestServer` name per server (it is the work-dir name). Offline,
only `getMe`-like requests complete; a request that needs Telegram stays pending until its `http_timeout`
(`start_hanging_request`). Pending updates: pass `update_count` (written by `restart-test-fake-updates` before the
server starts). Run alone: `python3 test/restart/restart_test.py <build> <name>` (needs the three targets built).
Avoid logging `LOG(ERROR)` on normal paths or whitelist it via `expected_errors`. The work root is removed at the end
(`shutil.rmtree` in `main`), so copy `log.txt` in the scenario if it must survive.

**R7. Add an allocator check.** `test/heap/heap_sampler_test.cpp`: write `void test_<x>()` using `CHECK_TEST`,
`set_context`, `HeapSampler::create_owner/set_context_owner/get_owner_stats`; register it in `all_tests` in `main`;
mention it in `VERIFICATION.md` if it backs a claim. Run with glibc, audit mode and (if available) jemalloc.

**R8. Sync with upstream (step by step).**
1. `git fetch upstream && git switch -c sync/upstream-10.5 origin/master && git merge upstream/master`.
2. Resolve `Client::fail_query_flood_limit_exceeded` keeping both sides:
   ```cpp
   td::create_actor<td::SleepActor>("FailQueryFloodLimitExceededActor", 3.0, [query = std::move(query)] {
     query->set_retry_after_error(60, QueryFailReason::ServerFlood);
   }).release();
   ```
3. Port fork-only code to the 1.8.71 API: in `ClientManager::schedule_periodic_tasks` pass
   `[actor_id = actor_id(this)] { send_closure(actor_id, &ClientManager::run_periodic_tasks); }` to `SleepActor`;
   in `run_periodic_tasks` change the `malloc_trim` lambda to `[] { ... }`. Then
   `grep -nE "SleepActor|run_on_scheduler|register_at_finish|create_destructor|PromiseCreator::lambda" telegram-bot-api/*.cpp test/*/*.cpp`
   and check each against the new signatures.
4. Update TDLib: `git -C td checkout .` (revert applied patches), `git submodule update --init` (-> f10611ee).
5. Rebase the patch: `cd td && patch -p1 < ../td-patches/0001-memory-object-counts.patch` (default fuzz; expect one
   failed hunk, `AudiosManager.h.rej`, and fuzz 1 on `MessagesManager.h`/`UserManager.h`; never use `-F3`), add
   `  friend class Requests;  // for getMemoryObjectCounts` plus an empty line after
   `class AudiosManager final : public Actor {` by hand, delete `*.orig/*.rej`, regenerate the patch with the command in
   `td-patches/README.md`, `git -C td checkout .`, then configure: CMake must report `Applied ... to TDLib sources`.
   This sequence was replayed on an extracted 1.8.71 tree in a scratch git repo: the regenerated patch (19 file diffs,
   original description kept) passes strict `git apply --check` on pristine f10611ee. Not compiled.
   `0002-container-retired-slots.patch` needs no rebase: `Container.h` is identical in bc9c263e, 1.8.71 and TDLib
   master, and the patch passes strict `git apply --check` on the 1.8.71 and master copies.
6. Build all five targets; `test/run_all.sh <build>`; `docker build` + `test/test_docker.py <build> --image <img>`.
7. Check new upstream methods/updates appear under their names in `/metrics` (method and update stat names are derived
   from the `methods_` registry - plus `close`/`logout`, sorted, in `Client::init_methods` - and `UpdateType`
   automatically; `UpdateType::Size` must stay < 64: the `static_assert` in `Client::get_update_type_count` allows 64,
   but the shift in `Client::DEFAULT_ALLOWED_UPDATE_TYPES` does not compile at 64, section 6; 29 values at cbd8511 and
   31 in upstream/master), review README
   fork text, commit the merge. Optionally merge TDLib bumps one at a time (6de8a78, bc83dc8, 1c80014, df71f09) to
   localize breakage; whether the patch applies to the intermediate TDLib versions is unverified (their commits are
   not available locally).

### Pitfalls, invariants and upstream-merge hotspots

* **Nothing reachable from `do_allocate`/`do_free` may allocate with `malloc`** (no `std::string`, `LOG`, `td::vector`
  in `HeapSampler.cpp` internals; errors go through `write(2, ...)`). `free` must not change `errno`.
* `HeapSampler` assumes it is the first `malloc` in symbol lookup: CMake already leaves it out for `MEMPROF`,
  non-Linux and flags containing ` -static `; sanitizers or valgrind probably need `-DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF`
  (unverified). `LD_PRELOAD` jemalloc is supported (tested by `run_all.sh` when `libjemalloc.so.2` exists).
* +260 GiB of virtual memory per process (reserved region): `ulimit -v`/`RLIMIT_AS`-based limits and VSZ alerts break;
  RSS is unaffected.
* Context ids are raw pointers: a freed `ActorContext` address can be reused by another bot. Invariants: "last
  registration wins" in both maps, and unregistration only by the same `owner` pointer. Never dereference a context
  from a sampler. A new per-bot context that is not registered silently becomes "unattributed".
* `BotMetrics` and `get_cpu_contexts()` are scheduler-4-only; calling them from TDLib callbacks (scheduler 0) or the
  webhook certificate scheduler is a data race.
* `SIGPROF` is owned by the server: other `SIGPROF` profilers need `--cpu-sampling-rate-hz=0`. The handler uses
  `SA_RESTART`, but syscalls that are never restarted (e.g. `epoll_wait`) can see `EINTR`: TDLib's
  `td::detail::Epoll::run` tolerates it (`LOG_IF(FATAL, ready_n == -1 && errno != EINTR)`); other non-restartable
  calls are not audited (unverified). The timers count thread CPU time (`CLOCK_THREAD_CPUTIME_ID`), so a thread blocked
  in a syscall is rarely interrupted (inferred). Idle cost: 12 threads x 20 lag-probe timer wakeups/s.
* Measured idle cost on two probes: `tgbotapi_memory_sampler_overhead_bytes` 29168 / 37392, 12 / 14 live samples;
  steady-state costs (0.9% CPU per request, about 1 MB + up to 8 MiB cache) are in `METRICS.md`/`VERIFICATION.md`.
* Code run inside a `SleepActor` callback runs in the scheduler's default context (`need_context = false`), so its
  CPU and allocations are unattributed; code run via `run_on_scheduler` is attributed to the caller's context.
* `MetricsWriter::add` on an undeclared family aborts the server at scrape time; every new `add` needs a `declare`.
* `test_docs.py` fails if a metric is declared but not documented, documented but not declared (also in PromQL
  examples), or if docs mention an option/`TELEGRAM_X` that `telegram-bot-api.cpp` does not contain as a quoted string.
* `restart_test.py` fails on any `[ 0]`/`[ 1]` log line; new `LOG(ERROR)`s in normal paths break the suite.
* The entrypoint turns **every** `TELEGRAM_*` env var into an option: a stray variable from an orchestrator makes the
  server exit with usage; options whose real value is `true`/`false` cannot be passed via env.
* Nothing is built on push and CI runs no tests: run `test/run_all.sh` locally before merging to `master`. Images
  exist only for releases, made by "Run workflow" on `master` (`:<tag>`, plus `:latest` for a final release).
* Patches: applied only at configure; CMake's `git apply` is strict (good); GNU `patch -F3` can misplace hunks (seen on
  `AudiosManager.h`). `ignore = dirty` hides patched files from `git status`, but `git submodule update` still needs the
  revert first. Generated `td_api.h` lives in `td/td/generate/auto` and is rebuilt from the patched `td_api.tl`.
  `0002` changes `Container.h`, which 207 `tdcore` sources and 8 server sources include at bc9c263e: an existing
  build directory recompiles them once after the patch is applied (about 30 CPU-minutes with GCC 13, Release).
* `--dir` must already exist (`Realpath failed` otherwise) - tests and Docker create it.
* Upstream-merge hotspots: `Client.cpp` (466 lines changed by the fork: restart phases, metrics hooks, `set_fail_reason`
  calls next to upstream error paths), `Client.h`, `ClientManager.{cpp,h}` (418/137 changed lines), TDLib API shifts (`SleepActor`,
  `run_on_scheduler`, `register_at_finish`, `Action` in 1.8.71; `Scheduler-decl.h` no longer includes `Promise.h` and
  `<functional>`, so `td/actor/actor.h` no longer brings them - every fork file that uses `td::Promise` includes
  `Promise.h` directly or via `Query.h`/`ClientManager.h`, and the three users of `std::function` (`Client.h`,
  `CpuSampler.h`, `HttpServer.h`) include `<functional>` themselves; checked by grep), and the td-patch on every TDLib
  bump. The fork's `QueryFailReason` arguments next to upstream error paths are the likely manual conflict pattern
  (inferred from the single current conflict).

### Open questions

* Does the merged tree (e66873fa + the three fixes above) compile and pass `run_all.sh` with TDLib 1.8.71? Not built
  here (cmake/ninja not allowed). Direct includes of `Promise.h`/`<functional>` were checked by grep (see hotspots);
  other transitive-include losses are possible (unverified).
* `epoll_wait` `EINTR` is handled by TDLib; other `EINTR`-sensitive calls under heavy `SIGPROF` load are not audited.
* Compatibility of the malloc interposition with ASan/TSan/valgrind is not tested.
* Limits (65535 heap owners, ~24k bots by the context table) are far above current use, but nothing reports when they
  are hit; a counter of dropped contexts/owners would make it visible.

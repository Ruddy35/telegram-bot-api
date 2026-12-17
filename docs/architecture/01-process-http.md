## 1. Process bootstrap, threads and HTTP front end

### Purpose and scope

This section covers everything between the OS and `ClientManager`:

* `telegram-bot-api/telegram-bot-api.cpp` `telegram_bot_api::main`: signal handlers, option and environment parsing,
  validation, directories, logging (`CombinedLog` + `MemoryLog` + `AsyncFileLog`), the scheduler/thread layout, the
  creation order of the root actors, the main loop and shutdown.
* `telegram-bot-api/ClientParameters.h`: `ClientParameters` (immutable process configuration) and `SharedData`
  (process-wide mutable state and the scheduler id map).
* `telegram-bot-api/HttpServer.h`, `HttpConnection.{h,cpp}`, `HttpStatConnection.{h,cpp}`, `Watchdog.{h,cpp}`.
* The TDLib pieces they stand on, at the level needed to change them safely: `td/tdnet/td/net/{TcpListener,
  HttpInboundConnection, HttpConnectionBase, HttpReader, HttpQuery, HttpFile, HttpHeaderCreator}`,
  `td/tdactor/td/actor/ConcurrentScheduler.*`, `td/tdutils/td/utils/port/ServerSocketFd.cpp`, `AsyncFileLog.cpp`
  (paths relative to the `td/` submodule, TDLib bc9c263 + fork td-patches). `td-patches/0001-memory-object-counts.patch`
  touches `td/telegram/*` and `td_api.tl` only, and `0002-container-retired-slots.patch` only
  `tdutils/td/utils/Container.h`, so tdnet, tdactor and the rest of tdutils are stock TDLib bc9c263.

Out of scope (other sections): what `ClientManager::send` does after token checks, `Client`, `WebhookActor`,
metrics/samplers, restarts. Fork docs: README.md "Changes of this fork" / "Security" / "Docker", METRICS.md,
RESTARTS.md, VERIFICATION.md, td-patches/README.md.

Facts marked "(probe)" were confirmed by black-box runs of a Release build of cbd8511.

### Files and key types

| File | Types / functions | Role |
|---|---|---|
| telegram-bot-api/telegram-bot-api.cpp | `main`, `print_log`, `*_signal_handler`, static `memory_log` (`td::MemoryLog<1 << 20>`) | Process entry, options, init, scheduler/actor bootstrap, main loop, shutdown |
| telegram-bot-api/ClientParameters.h | `ClientParameters`, `SharedData` (+ static `get_*_scheduler_id()`, `get_thread_count()`) | Configuration passed as `shared_ptr<const ClientParameters>`; shared mutable state; scheduler map |
| telegram-bot-api/HttpServer.h | `HttpServer : td::TcpListener::Callback` | One per listening port; owns `TcpListener`, creates `HttpInboundConnection` + callback actor per accepted socket |
| telegram-bot-api/HttpConnection.{h,cpp} | `HttpConnection : td::HttpInboundConnection::Callback` | API port: URL -> `Query` -> `ClientManager::send`, writes the JSON answer |
| telegram-bot-api/HttpStatConnection.{h,cpp} | `HttpStatConnection` | Stat port: Bearer-token gate, `/metrics` -> `ClientManager::get_metrics`, anything else -> `ClientManager::get_stats` |
| telegram-bot-api/Watchdog.{h,cpp} | `Watchdog : td::Actor` | Detects a thread that stopped kicking it; logs and sends `SIGRTMIN+2` to that thread |
| telegram-bot-api/Query.{h,cpp} (boundary) | `Query`, `PromiseDeleter`, `PromisedQueryPtr`, `JsonQueryError` | Request object created by `HttpConnection`; answer is delivered through the deleter's promise |
| telegram-bot-api/Stats.{h,cpp} (boundary) | `ServerCpuStat::update` | Process CPU stats, updated once a second from the main loop on the statistics thread |
| td/tdnet/td/net/TcpListener.* | `TcpListener` | `ServerSocketFd::open` + accept loop, calls `Callback::accept(SocketFd)` |
| td/tdnet/td/net/HttpInboundConnection.*, HttpConnectionBase.* | `HttpInboundConnection`, `detail::HttpConnectionBase` | Per-socket actor: read/parse loop, slow-scheduler migration, idle timeout, response writing |
| td/tdnet/td/net/HttpReader.* | `HttpReader` | Incremental HTTP/1.x request parser; urlencoded/JSON/multipart; files to temp dir; all request limits |
| td/tdnet/td/net/HttpQuery.*, HttpFile.* | `HttpQuery`, `HttpFile` | Parsed request (slices into `container_` buffers); `HttpFile` deletes its temp file in its destructor |
| td/tdnet/td/net/HttpHeaderCreator.h | `HttpHeaderCreator` | Response header builder (4096-byte limit) |
| td/tdactor/td/actor/ConcurrentScheduler.* | `ConcurrentScheduler` | Creates N+1 schedulers, threads, `run_main`, `finish` |

### How it works

#### Startup (`main`, in order)

1. `SET_VERBOSITY_LEVEL(FATAL)`, `td::ExitGuard`, `ThreadIdGuard` (main thread gets td thread id 1).
2. Signals (td `SignalType` -> POSIX mapping from `td/tdutils/td/utils/port/signals.cpp`):

   | Signal(s) | Handler | Effect (handled in the main loop unless noted) |
   |---|---|---|
   | SIGUSR1, SIGUSR2 | `after_log_rotation_signal_handler` | `log_interface->after_rotation()` (reopen log file for external logrotate) |
   | SIGHUP, SIGPIPE | ignored | |
   | SIGINT, SIGTERM, SIGQUIT | `quit_signal_handler` | graceful shutdown; a second one -> `std::_Exit(0)` |
   | SIGABRT, SIGXCPU, SIGXFSZ, SIGTRAP, SIGALRM, SIGVTALRM, SIGPROF, SIGTSTP, SIGTTIN, SIGTTOU | `fail_signal_handler` (in the handler) | dump memory log + stack trace (`use_gdb = true`), `_Exit(EXIT_FAILURE)` |
   | SIGILL, SIGFPE, SIGBUS, SIGSEGV, SIGSYS | `sigsegv_signal_handler` (extended, prints fault address) | same as above |
   | SIGRTMIN+0 | `change_verbosity_level_signal_handler` | toggle file-log verbosity between `-v` and 100 |
   | SIGRTMIN+1 | `dump_log_signal_handler` | `print_log()` (1 MiB memory log) + `ClientManager::dump_statistics` |
   | SIGRTMIN+2 | `dump_stacktrace_signal_handler` (in the receiving thread) | prints `LOG_TAG` + stack trace of that thread, then `dump_statistics` from the main loop |

   SIGPROF is later re-bound by `CpuSampler::init` (`sigaction`, telegram-bot-api/CpuSampler.cpp) when CPU sampling is
   enabled; that override relies on running after `main` installed the fail handler.
3. `td::init_openssl_threads()`, `start_time`, `make_shared<SharedData>()`, `make_unique<ClientParameters>()`,
   `version_ = "10.3"`, `net_query_stats_ = td::create_net_query_stats()` (one `NetQueryStats` shared by all TDLib
   instances; main keeps a reference to detect leaks at exit).
4. Environment defaults, read *before* option parsing so options override them: `TELEGRAM_API_ID`,
   `TELEGRAM_API_HASH`, `TELEGRAM_HTTP_STAT_TOKEN` (fork). (`TELEGRAM_BOT_API_MEMORY_AUDIT` is read by `HeapSampler`,
   test-only.) The Docker entrypoint `docker/entrypoint.sh` maps every other `TELEGRAM_<NAME>` to `--<name>` and
   deliberately skips these three plus `TELEGRAM_BOT_API_*`.
5. `td::OptionParser`: options are registered with lambdas writing into locals or directly into `*parameters`
   (`add_option` = no validation, `add_checked_option` = parse/validate callback, returns `Status`). After parsing,
   `add_check` lambdas run in registration order; the first error aborts (`OptionParser::run_impl`). `--help`/`--version`
   are honoured even if a check failed (they are tested before `r_non_options.is_error()`), but option parsing stops
   at the first unrecognized/invalid option (`TRY_STATUS(option->arg_callback(...))`), so `--bad --help` prints the
   error, not the help. Errors print the message and the full usage, exit code 1. `expected_non_option_count = 0`
   ("Unexpected non-option parameters specified"). Ports are not validated here: `--http-port=0` or `70000` is accepted
   and only fails later in `ServerSocketFd::open` (see "Listener robustness").
6. Checks (in order): api-id/api-hash present; fork limits (message unload delay 60..86400 or 0, restart params >= 0,
   drain timeout 1..3600, memory limit <= 2^40 MiB, CPU rate 0..1000, memory sampling 0..2^20 KiB, bot memory limit
   0..2^30 MiB); stat token (trimmed in the check itself; empty OK; else >= 16 chars, bytes 0x21..0x7E only);
   `-v >= 0`; `--memory-verbosity >= 0`. Validation is exercised by `test/restart/restart_test.py scenario_options`.
7. Logging objects: `td::CombinedLog log` with first = `default_log_interface` (stderr), second = `memory_log`;
   `td::log_interface = &log`. A `td::AsyncFileLog file_log` is declared but initialised only with `--log`.
8. `init_status` lambda (any error -> message + usage, exit 1):
   * CPU affinity: `--main-thread-affinity` (default = `--cpu-affinity`) applied to the main thread; if only the main
     mask is given, `cpu_affinity` becomes the initial mask so worker threads keep all CPUs. Worker threads get
     `cpu_affinity` in `ConcurrentScheduler::start`.
   * `--max-connections` -> `td::set_resource_limit(NoFile, n)` only (there is no connection-count limit elsewhere):
     soft limit = n, the hard limit is raised to n if lower (needs privileges). It runs *before* `change_user`, so a
     server started as root can raise the hard limit and then drop privileges.
   * `--username/--groupname` -> `td::change_user` (before directory checks, so they run as the new user).
   * Working dir: `td::realpath` (the directory must already exist; probe: a missing `--dir` fails with
     "Invalid working directory specified: Realpath failed"), trailing slash, `mkpath(0750)`, then a `mkstemp`
     write test and a `mkdtemp(dir, "1:a")` test; if a directory with `:` can't be created,
     `allow_colon_in_filenames_ = false` (then `Client` uses `~` instead of `:` in per-bot dir names) and `"1~a"` is
     tried.
   * Files dir (`--files-dir`, default = working dir): same procedure.
   * `--temp-dir`: relative paths are resolved against the files dir; `td::set_temporary_dir` creates it (`mkpath`)
     and realpaths it. Without it `td::get_temporary_dir()` = `$TMPDIR` or `P_tmpdir`. A `mkstemp` test follows. This
     process-global temp dir is where `HttpReader` stores uploads.
   * `--log`: relative paths are resolved against the files dir; `file_log.init(path, --log-max-file-size)`
     (default 2e9 bytes) and `log.set_first(&file_log)`. `AsyncFileLog` starts its own writer thread and, by default,
     `dup2`s the log fd over stderr (`redirect_stderr = true`), so crash dumps, `print_log()` and stack traces land in
     the log file (probe: the SIGRTMIN+1 dump appeared in the `--log` file, nothing on the original stderr). Rotation:
     when the size exceeds the threshold the writer renames `<path>` to `<path>.old` and reopens.
9. Finalisation into `parameters`: directories; restart/sampling values converted to seconds/bytes (`<< 20`, `<< 10`);
   `default_max_webhook_connections_` defaults to 100 (`--local`) or 40; `VERBOSITY_NAME(dns_resolver) = WARNING`.
10. Verbosity model: global level = `max(--memory-verbosity (default 3), current file level)`; the file/stderr sink is
    filtered at the file level (`-v`, default 0 = only FATAL and PLAIN), the memory sink at `--memory-verbosity`.
    So by default INFO (3) messages are *produced* (cost!) and kept only in the 1 MiB ring buffer.
11. `HeapSampler::set_sampling_interval` must run before any scheduler thread exists (comment in code); if sampling is
    unavailable, memory accounting and `--tdlib-restart-bot-memory-limit-mib` are disabled with a LOG(ERROR).
12. Actors, in creation order (all `create_actor_unsafe` before `sched.start()`):
    1. `td::ConcurrentScheduler sched(SharedData::get_thread_count() - 1 = 11, cpu_affinity)`.
    2. `GetHostByNameActor` on scheduler 0 with `options.scheduler_id = 8` (its resolver actors run on 8); id stored
       in `parameters->get_host_by_name_actor_id_` (used by `WebhookActor`). Ownership released.
    3. `ClientManager` on scheduler 4, receives `std::move(parameters)` (unique_ptr -> `shared_ptr<const
       ClientParameters>`; `parameters` is null in `main` afterwards) and the `--filter` `TokenRange`. Released; only
       the `ActorId` is kept.
    4. `HttpServer "HttpServer"` on scheduler 4 for `--http-ip-address:--http-port` (default 0.0.0.0:8081) with a
       creator lambda producing `HttpConnection(client_manager, shared_data)`.
    5. If `--http-stat-port != 0`: if the token is empty, `LOG(PLAIN)` warning (printed at any verbosity); then
       `HttpServer "HttpStatsServer"` on scheduler 4 for `--http-stat-ip-address` (default 0.0.0.0, independent of
       `--http-ip-address`) with a creator producing `HttpStatConnection(client_manager, token)` (the trimmed token
       is captured by value in the lambda).
    6. `Watchdog "Watchdog"` on scheduler 5 watching the main thread, timeout 0.25 s; `ActorOwn` kept in
       `watchdog_id`.
13. `sched.start()` spawns threads for schedulers 1..11. On scheduler 4 the queued `start_up`s run in creation order:
    `ClientManager::start_up` synchronously replays `tqueue.binlog` and opens `webhooks_db.binlog` (see the
    ClientManager section) *before* `HttpServer::start_up` opens the listener (probe log: "Loaded 0 TQueue events"
    precedes "Create TCP listener"). A large TQueue therefore delays the API port opening.

#### Main loop (main thread = scheduler 0)

```
while (true) {
  sched.run_main(min(next_cron_time, next_watchdog_kick_time) - now);  // runs scheduler 0: all TDLib Td actors
  SIGUSR1/2      -> log_interface->after_rotation()
  SIGTERM/INT/QUIT -> first: watchdog_id.reset(); ClientManager::close(promise{can_quit = true}); second: _Exit(0)
  can_quit       -> break
  SIGRTMIN+0     -> toggle -v between default and 100
  shared_data->next_verbosity_level_ != -1 (set by stat page ?v=) -> set_verbosity_level
  SIGRTMIN+1     -> print_log(); request dump_statistics
  every 1 s      -> run_on_scheduler(11, ServerCpuStat::update)
  uptime >= 600 s-> Watchdog::kick; next kick in 0.025 s
  SIGRTMIN+1/+2 or every 300 s -> ClientManager::dump_statistics
}
```

`last_dump_time` starts at `start_time - 1000`, so `dump_statistics` is also requested on the very first loop
iteration. The stat page `?v=N` reaches the main loop only for `N > 0` without `tag` (`ClientManager::get_stats`);
`?v=0` is ignored, and `?v=N&tag=T` instead calls `td::ClientActor::execute(setLogTagVerbosityLevel(T, N))` for the
TDLib log tag. `set_verbosity_level(N)` replaces the file/stderr level, so SIGRTMIN+0 afterwards goes back to `-v`.

`next_watchdog_kick_time` starts at `start_time` and is only advanced after 600 s, so for the first 10 minutes the
`run_main` timeout is negative and `Scheduler::run_poll` clamps it to its 1 ms minimum: the main thread wakes about
1000 times per second (probe, idle server: ~910 voluntary context switches/s and ~2.4% of a core for the main thread
before 600 s; 41/s and ~0% after 600 s). Afterwards the loop wakes at least every 25 ms (`WATCHDOG_TIMEOUT / 10`).
Every `send_closure` from the main loop is wrapped in `sched.get_main_guard()` because the main thread is outside
scheduler context between `run_main` calls.

#### Shutdown

1. First quit signal: LOG(WARNING) "Stopping engine with uptime ...", `close_flag = true`, main `Watchdog` destroyed,
   `ClientManager::close(promise)`.
2. `ClientManager::close`: sets `close_flag_` (from now on `send` drops queries -> 429 "retry after 5", reject reason
   `closing`; `get_stats` answers 200 "Closing"; `get_metrics` fails -> `HttpStatConnection::on_result` calls
   `write_error`, which closes the socket without any HTTP response), resets its
   own watchdog, `dump_statistics()`, `Client::close` for every client; when the last client hangs up, `close_db`
   closes TQueue and webhook binlogs (flushed on scheduler 9), then `finish_close` fulfils the promise and stops.
3. The promise lambda (runs on scheduler 4) sets `can_quit`; the main loop breaks, logs "FINISH ENGINE", then (fork)
   keeps running scheduler 0 for up to 1 s until `net_query_stats.use_count() == 1`, else LOG(ERROR) "NetQueryStats
   have leaked"; `sched.finish()` sets `is_finished_`, wakes and joins all threads and destroys all schedulers (and
   with them every remaining actor: `HttpServer`s, listeners, open connections, `GetHostByNameActor`).
4. The listening sockets stay open during the whole drain; requests arriving meanwhile get 429 from
   `ClientManager::send`/`PromiseDeleter`. Docker uses `--stop-timeout 60` for this reason (README "Docker").
5. Probe: SIGTERM on an idle server exits with code 0 in 7-15 ms; on a server where one (unauthorized) bot had been
   created and already removed it took ~1.2 s after "FINISH ENGINE" with no "leaked" error (cause not investigated).

#### API request path

```
TcpListener (sched 4) --accept(SocketFd)--> HttpServer::accept (sched 4)
   create_actor<HttpInboundConnection>(fd, max_post=0, max_files=50, idle=500, creator_(), slow_sched=6)   [released]
   creator_() -> create_actor<HttpConnection>(client_manager, shared_data)   (sched 4, held as ActorShared by the
                                                                              inbound connection)
HttpInboundConnection::loop: flush_read (<= 1100 KiB per iteration, yield if more)
   HttpReader::read_next(query, can_be_slow = false on sched 4)
     needs a temp file? -> Status "SLOW" -> migrate(6), stays on 6 for the rest of the connection
     complete           -> state Write, live_event (idle timer 500 s), on_query
   on_query -> send_closure(callback, &Callback::handle, query, ActorOwn<HttpInboundConnection>(actor_id(this)))
HttpConnection::handle (sched 4)
   parse url_path_  -> 404 / or Query(container_, token, is_test_dc, method, args, headers, files, shared_data, peer)
   PromisedQueryPtr(query, PromiseDeleter(lambda -> HttpConnection::on_query_finished))
   send_closure(client_manager, &ClientManager::send, query)
ClientManager::send (sched 4) -> token checks / flood -> Client::send ... -> answer_query/fail_query -> query.reset()
   PromiseDeleter: if not answered -> set_retry_after_error(5, Dropped); promise.set_value(unique_ptr<Query>)
HttpConnection::on_query_finished -> send_response(code, answer, retry_after)
   headers: status line, "Connection: keep-alive", "Content-Type: application/json", [Retry-After], Content-Length
   send_closure(connection_, write_next_noflush, header); (..., body); send_closure(move(connection_), write_ok)
HttpInboundConnection::write_ok -> new HttpQuery, state Read, idle timer re-armed -> next request on the same socket
```

URL grammar (`HttpConnection::handle`; `url_path_` is already percent-decoded by `HttpReader::parse_url`, query
string arguments go to `args_`):

| Path | Result (probe) |
|---|---|
| not starting with `/` (absolute URI in request line) | 404 "Not Found: absolute URI is specified in the Request-Line" |
| not starting with `/bot` (`/`, `/file/bot<token>/...`, `/metrics`, ...) | 404 "Not Found" |
| `/bot<token>` (no `/` after the token) | 404 "Not Found" (`read_till('/')` fails) |
| `/bot<token>/<method>` | `Query(token, is_test_dc = false, method)` |
| `/bot<token>/test/<method>` | `Query(token, is_test_dc = true, method)`; `ClientManager` keys the bot as `<token>/test` |
| `/bot<token>/test` or `/bot<token>/test<anything>` (e.g. `/testgetMe`) | 404 "Not Found": `try_skip("/test")` succeeds, then `skip('/')` fails (probe); a method name starting with `test` is unreachable |
| request line `HTTP/1.1 200 OK` (parsed by `HttpReader::parse_head` as a *response*, `type_ = Response`, empty `url_path_`) | 404 "...absolute URI..." (probe); on the stat port such a "request" would reach `get_stats` after the token check (from code) |
| `/bot<token>/` or `/bot<token>/?method=getMe` | empty method; `Query` ctor takes `arg("method")` |
| `/bot%30:x/getMe` | decoded before parsing -> token `0:x` |

`Query` lowercases the method in place, so routing is case-insensitive. `/file/bot<token>/<path>` is *not* served by
this server: in non-local mode `getFile` returns `file_path` relative to `<files-dir>/<token>[:T]/`
(`Client::json_store_file`, Client.cpp ~L18389 at cbd8511), so downloads need an external web server mapping
`/file/bot<token>/` to that directory (conventional setup, unverified here); in `--local` mode `file_path` is absolute.

Error answers produced *before* `ClientManager` (404 above) are JSON `JsonQueryError` with no metrics. Parser-level
errors (`HttpReader`/`HttpConnectionBase`) are status-line-only responses with `Content-Length: 0`, no JSON, and the
connection is closed (`close_after_write_`).

#### Stat request path

Same `HttpServer`/`HttpInboundConnection` machinery (same limits, same slow scheduler) with `HttpStatConnection`:

1. `is_authorized`: empty configured token -> deny; header `authorization` (names are lowercased by `HttpReader`,
   values trimmed) must be `bearer` (case-insensitive) + at least one SP + exactly the token, compared in constant
   time for equal length. A TAB after the scheme is rejected (probe), extra SPs are accepted.
2. Denied: 403 text/plain if no token is configured; else 401 with `WWW-Authenticate: Bearer`.
3. `url_path_ == "/metrics"` (exact; `/metrics/` gets the text page, probe) -> `ClientManager::get_metrics(promise,
   args)`, content type `text/plain; version=0.0.4; charset=utf-8`; any other path (`/`, `/foo`) ->
   `ClientManager::get_stats(promise, args)`, `text/plain`. Arguments: `id`, `restart`, `v`, `tag` for the page,
   `bot` for `/metrics` (handled in ClientManager.cpp / ClientManagerMetrics.cpp).
4. Error from the promise (only `get_metrics` while closing) -> `write_error(500 "Internal Server Error: closing")`:
   `HttpConnectionBase::write_error` only logs a WARNING and closes the socket; no HTTP response is written (probe at
   synthesis: `/metrics` during a SIGTERM drain got an empty reply, `/` got `Closing`).
5. Any HTTP method accepted by `HttpReader` (GET/POST) is served; bodies are parsed and uploads written to temp files
   *before* authorization is checked.

#### Watchdog

`Watchdog(thread_id, timeout)`; `kick()` re-arms `set_timeout_in(timeout)`. If a kick (or the timeout itself, which
calls `kick()`) comes `>= timeout` after the previous one and the global verbosity is `>= ERROR`, it logs
"<name> timeout expired after X seconds" and `pthread_kill(thread, SIGRTMIN+2)`; the stuck thread prints its
`LOG_TAG` and its stack trace with `signal_safe_write` (directly to fd 2, i.e. the `--log` file when it is used).
`LOG_TAG` is the *ActorContext tag* of the running actor (`Scheduler::on_context_updated`), not the actor name:
`Client::start_up` sets it to `<bot_token_id_>.<instance_number_>` (the bot user id, the token part before `:`, and the
number of its TDLib instance from `BotMetrics::add_instance`, [RESTARTS.md](../../RESTARTS.md#log-messages)); for
actors without a tagged context it is empty and nothing is printed. Bot tokens appear in normal log lines through the
actor *name* (`[!Client/<token>]`, `LOG_TAG2`), not through this dump. TDLib's actors inherit the tag:
`ActorInfo::set_context` copies the current tag into the `Global` context of `Td` (`Td.cpp`, `set_context`). With the
default `-v 0` the `LOG(ERROR)` "timeout expired" line goes only to the memory log (global level 3 >= ERROR, file
sink filtered at 0), so the file shows just the tag and the stack trace. While the thread stays stuck this repeats
every 0.25 s. Instances: `Watchdog` (main thread, kicked by the main loop after 600 s) and
`ManagerWatchdog` (created in `ClientManager::start_up`, watches scheduler 4, kicked from
`ClientManager::timeout_expired` every 25 ms after its first timeout at 600 s). Both run on scheduler 5.

### Actors, threads and lifetimes

Scheduler map (`SharedData::get_*`, `ConcurrentScheduler(11)` -> schedulers 0..11 + extra scheduler 12):

| Id | Thread | What runs there |
|---|---|---|
| 0 | main thread (`run_main`) | main loop; **all TDLib instances** (`Client::start_up` creates `td::ClientActor` with `create_actor_on_scheduler(..., 0, ...)`, Client.cpp ~L8979); `GetHostByNameActor` front; `CpuSampler` 0 |
| 1 | worker | TDLib database scheduler (`Global::database_scheduler_id_ = 0 + 1`). For the Bot API it hosts **the main MTProto sessions of every instance**: `NetQueryDispatcher` creates `SessionMultiProxy "...:main"` (and its `SessionProxy`/`Session` actors) and `DcAuthManager` on `G()->get_main_session_scheduler_id()`, which is the database scheduler when `use_sqlite_pmc()` is false. It is false for bots: `Client` leaves `use_file_database_`/`use_chat_info_database_` unset in `setTdlibParameters` (commented out, Client.cpp ~L9792) and `USE_MESSAGE_DATABASE = false`, so `TdDb::check_parameters` enables no SQLite. No TdDb work runs here (see 3). METRICS.md calls scheduler 1 "their databases", which does not match this code path |
| 2 | worker | TDLib GC scheduler (`0 + 2`) = `SharedData::get_file_gc_scheduler_id()`: `destroy_on_scheduler` of big objects (Query buffers, HttpFile temp-file unlink, Client caches, `FileManager` maps), `FileGcWorker`/`FileStatsWorker` of TDLib `StorageManager` (the manager itself is on 0), DNS resolver actors of TDLib's `ConnectionCreator` `GetHostByNameActor`s, fork `malloc_trim` (ClientManager.cpp `run_periodic_tasks`), Client's `rmrf` of a logged-out bot's dirs |
| 3 | worker | TDLib slow-net scheduler (`0 + 3`): `FileDownloadManager`, `FileUploadManager`, `FileLoadManager`, `FileGenerateManager`, upload/download `SessionMultiProxy`s, `Session::HandshakeActor`s; and, because `use_sqlite_pmc` is false, `TdDb::open`/`TdDb::close` (Td.cpp `use_sqlite_pmc ? database : slow_net`), i.e. loading of each instance's `td.binlog` and its `ConcurrentBinlog` `BinlogActor` (created with scheduler -1 inside `TdDb::open_impl` running there) |
| 4 | worker | `SharedData::get_client_scheduler_id()`: `ClientManager`, all `Client`s, `WebhookActor`s, `BotStatActor`s, both `HttpServer`s, `TcpListener`s, every `HttpConnection`/`HttpStatConnection`, and `HttpInboundConnection`s until they migrate |
| 5 | worker | `get_watchdog_scheduler_id()`: `Watchdog`, `ManagerWatchdog` |
| 6 | worker | `get_slow_incoming_http_scheduler_id()`: inbound connections whose request needs a temp file (probe: "Slow HTTP connection: migrate to 6") |
| 7 | worker | `get_slow_outgoing_http_scheduler_id()`: webhook `HttpOutboundConnection`s that migrated: `WebhookActor::create_connection` creates them on 4 (`create_actor`, max_post 0, max_files 50, idle 60 s, slow scheduler 7); like inbound ones they migrate only when the webhook *response* body must go to a temp file (same `HttpConnectionBase` logic) |
| 8 | worker | `get_dns_resolver_scheduler_id()`: `NativeDnsResolver` actors of the Bot API's `GetHostByNameActor` |
| 9 | worker | `get_binlog_scheduler_id()`: `ConcurrentBinlog` of `tqueue.binlog` and `webhooks_db.binlog` |
| 10 | worker | `get_webhook_certificate_scheduler_id()`: certificate file work via `run_on_scheduler` (Client.cpp, WebhookActor.cpp) |
| 11 | worker | `get_statistics_thread_id()`: `ServerCpuStat::update` once a second |
| 12 | none | ConcurrentScheduler's extra scheduler for `send_closure` from unrelated threads (`get_send_guard`); not used by the Bot API code |

Fork additions on every scheduler 0..11: one `CpuSampler` actor each (ClientManagerMetrics.cpp
`start_cpu_sampling`, loop over `SharedData::get_thread_count()`), only when `--cpu-sampling-rate-hz > 0` (default
100) and `CpuSampler::init` succeeds. OS threads (probe): 12 = main + 11 workers; 13 with `--log` (+ the
`AsyncFileLog` writer). The `[t N]` field in log lines is a td thread id from `ThreadIdManager::register_thread`,
assigned inside each new thread (`ThreadPthread::run_thread` creates a `ThreadIdGuard`): main = 1, then in the order
threads happen to start, so worker ids race and do not map to fixed scheduler ids (probes: scheduler 4 was t6 in one
run and t5 in another; 11 -> t13, 2 -> t3).

Important consequence: the Bot API logic (scheduler 4) and TDLib (scheduler 0) are two different threads; every call
between `Client` and its TDLib instance crosses threads through mailboxes. HTTP accept and in-memory request parsing
share thread 4 with all `Client`s. Regular MTProto traffic (encryption, socket I/O of the main sessions) of all
instances shares thread 1, file transfers and `td.binlog` I/O share thread 3 (from code, see the rows above).

Ownership and lifetimes in this area:

| Actor | Created by / where | Owner handle | Dies when |
|---|---|---|---|
| `GetHostByNameActor` | `main`, sched 0 | none (`release()`) | `sched.finish()` |
| `ClientManager` | `main`, sched 4 | none; `ActorId` in `main` and in creator lambdas | `finish_close()` -> `stop()` |
| `HttpServer` x2 | `main`, sched 4 | none | `sched.finish()` |
| `TcpListener` | `HttpServer::start_up` | `ActorOwn listener_`; listener holds `ActorShared<HttpServer>` token 1 | socket close flag (e.g. accept EMFILE/ENFILE/ECONNABORTED) -> `stop()` -> `HttpServer::hangup_shared` -> re-create |
| `HttpInboundConnection` | `HttpServer::accept`, sched 4 (may migrate to 6) | none (`release()`); `HttpConnection` holds a temporary `ActorOwn` while a request is in flight | peer close, read/parse error, idle timeout, `write_error`, or `hangup` from a reset `ActorOwn` |
| `HttpConnection`/`HttpStatConnection` | creator lambda inside `accept`, sched 4 | `ActorShared<Callback>` (token 0) inside the inbound connection | inbound connection dies -> `hangup()` -> `stop()` |
| `Watchdog` | `main`, sched 5 | `ActorOwn watchdog_id` in `main` | quit signal (`reset()`) |
| `ManagerWatchdog` | `ClientManager::start_up` | `ActorOwn watchdog_id_` | `ClientManager::close` |

Message passing details:

* `HttpInboundConnection::on_query` passes a fresh `ActorOwn<HttpInboundConnection>(actor_id(this))` with every
  request. `HttpConnection` must give it back by `send_closure(std::move(connection_), ...)` or `connection_.release()`
  (`ActorRef(ActorOwn&&)` releases without a hangup). Resetting/destroying a non-empty `connection_` sends hangup and
  closes the socket; `HttpInboundConnection::hangup` does `callback_.release(); stop()`, so the `HttpConnection` is
  *not* told and would stay alive forever unless it stops itself. The normal death path is the other direction: the
  inbound connection stops (peer close, error, idle timeout), its `ActorShared<Callback> callback_` (token 0) is
  destroyed and the callback actor gets `hangup()` (`Scheduler::do_event`: token 0 -> `hangup`, else `hangup_shared`).
* One `HttpConnection` actor per TCP connection, reused for every keep-alive request (`CHECK(connection_.empty())`
  in `handle`). Requests on one connection are strictly sequential: `HttpConnectionBase::loop` reads only in state
  `Read`, so pipelined requests wait in the socket/input buffer (probe: two pipelined requests got two ordered
  answers).
* `HttpConnection::hangup` (fork): if the inbound connection died while `token_` is set (request sent to
  `ClientManager`, no answer yet), it sends `ClientManager::on_query_abandoned(token_, method_)`. The in-flight `Query`
  is still completed later; its promise then targets a dead actor and the closure (with the `Query`) is destroyed by
  the scheduler.
* `on_query_finished` uses `LOG_CHECK(r_query.is_ok())`: the promise must always be fulfilled with a value
  (`PromiseDeleter` guarantees this); a lost promise (`td::LambdaPromise` destroyed unfulfilled sends an error) would
  abort the process.

### State and persistence

`ClientParameters` (set once in `main`, then read-only through `shared_ptr<const ClientParameters>`):

| Field | Source | Read by |
|---|---|---|
| `working_directory_` | `--dir` (realpath, trailing `/`) | `ClientManager::start_up` (binlogs), `Client` (`dir_` = `<wd><token>[:T]/`, `:T` for the test DC) |
| `files_directory_` | `--files-dir` or wd | `Client` (`files_dir_`, relative `file_path`) |
| `allow_colon_in_filenames_` | mkdtemp `1:a` test | `Client` (replace `:` with `~` in per-bot dir names) |
| `local_mode_` | `--local` | `Client` (limits, file paths, flood checks), `ClientManager` (global flood control off), `WebhookActor` |
| `api_id_`, `api_hash_` | options / `TELEGRAM_API_ID`, `TELEGRAM_API_HASH` | `Client` (TDLib parameters) |
| `version_` | hard-coded "10.3" | `Client` (`application_version_`), `--version` |
| `default_max_webhook_connections_` | `--max-webhook-connections` or 40/100 | `Client`, `ClientManager::get_stats` |
| `webhook_proxy_ip_address_` | `--proxy` | `WebhookActor` |
| `message_unload_delay_` (fork) | `--message-unload-delay-seconds` | `Client` (TDLib option) |
| `tdlib_restart_*_`, `malloc_trim_` (fork) | `--tdlib-restart-*`, `--malloc-trim` | `ClientManager` (RESTARTS.md) |
| `cpu_sampling_rate_`, `memory_sampling_interval_` (fork) | `--cpu-sampling-rate-hz`, `--memory-sampling-interval-kib` | `ClientManagerMetrics.cpp`, `ClientManager` |
| `start_time_` | `Time::now()` at start | stats/metrics uptime |
| `get_host_by_name_actor_id_` | `main` | `WebhookActor` |
| `shared_data_` | `main` | everyone below |
| `net_query_stats_` | `td::create_net_query_stats()` | `Client` (TDLib `ClientActor::Options`), stats/metrics |

`SharedData` (one instance, `shared_ptr` held by `main`, `ClientParameters`, `HttpConnection`s, every `Query`):

| Field | Thread-safety | Writers / readers |
|---|---|---|
| `query_count_` | atomic | `Query` ctor/dtor; `active_requests` on the stat page, metrics |
| `query_list_size_`, `query_list_` | counter atomic, list **single-thread (sched 4)** | `Query` ctor (not for `getupdates`) / `ListNode` dtor; `ClientManager::dump_statistics` walks the list |
| `next_verbosity_level_` | atomic | written by `ClientManager::get_stats` (`?v=`), consumed by the main loop |
| `webhook_db_`, `tqueue_` | single-thread (sched 4); I/O offloaded to sched 9 | created in `ClientManager::start_up`; used by `ClientManager`, `Client`, `WebhookActor` |
| `unix_time_difference_`, `get_unix_time()` | sched 4 | max of all `Client`s' values; TQueue GC and update timestamps |
| `event_buffer_[1000]` | sched 4 scratch | `Client`, `WebhookActor` TQueue reads |

On-disk artefacts of this area: probe files in `--dir`/`--files-dir` (created and removed at start); temp dir uploads
`<temp>/tdlib-server-tmpXXXXXX/<cleaned filename>` (file mode 0640; filename passes `clean_filename`, e.g. `my file:.txt`
-> `my file.txt`, probe), deleted with the directory by `HttpFile::~HttpFile` when the `Query` buffers are destroyed on
scheduler 2 (probe log "Unlink temporary file/directory" from `RunOnSchedulerWorker`); the log file and `<log>.old`.
`tqueue.binlog` and `webhooks_db.binlog` (mode 0600, probe) belong to `ClientManager`. Temp files of a crashed process
are not cleaned up at the next start (no code does it; unverified at runtime).

### Errors, limits and flood control

HTTP limits (constants; per request unless stated):

| Limit | Value | Where | Result |
|---|---|---|---|
| Header block | 256 KiB (`MAX_TOTAL_HEADERS_LENGTH`, also total multipart part headers) | `HttpReader::split_header`, `parse_multipart_form_data` | 431, close. **Not a hard bound for the request head**: `split_header` checks the size only when the buffered input does not yet contain `\r\n\r\n`; a head that arrives complete before a parse attempt passes (probe: 0.3, 0.9 and 1.2 MB heads sent in one write were accepted and reached `ClientManager`; 0.3 MB with the terminator sent 0.3 s later -> 431; 3 MB and 10 MB -> reset). The effective limit is timing-dependent |
| Request methods | `GET`, `POST` only; a request line starting with `HTTP` is accepted as a "response" (see URL table) | `HttpReader::parse_head` | 501, close (probe: PUT) |
| HTTP version | `HTTP/1.1`, `HTTP/1.0` | `parse_http_version` | 505, close (probe: HTTP/2.0) |
| `Content-Length` | `>= 2^32 - 1` | `do_read_next` | 413, close (probe) |
| `Transfer-Encoding` | absent or `chunked` (wins over `Content-Length`); any other value, even `identity` | `do_read_next` | 501, close (probes: gzip, identity) |
| `Content-Encoding` | none, `gzip`, `deflate` (decoded size <= 2^32-1) | `do_read_next` | 415 (probe: br) |
| urlencoded/JSON body + query string + multipart non-file fields | 1 MiB total (`MAX_TOTAL_PARAMETERS_LENGTH`) | `parse_parameters`, `ReadArgs` | 413 |
| JSON body syntax errors | logged at INFO, request continues with the arguments parsed so far | `ReadArgs` | not an error (probe: body `[1,2]` reached `ClientManager`) |
| JSON body shape | content type *contains* `application/json` (substring match on the lowercased type; `multipart/form-data` is tested first, then urlencoded/JSON): a top-level object becomes args, string values are JSON-decoded, other values are kept as raw JSON text (`do_json_skip`, depth 100); a top-level JSON string becomes the arg `content` | `parse_json_parameters` | |
| Files per request | 50 (`HttpServer::MAX_FILE_COUNT`) | `parse_multipart_form_data` | 413 |
| File size | 4000 MiB (`HttpReader::MAX_FILE_SIZE`) | `save_file_part` | 413 |
| In-memory body of other content types | 0 bytes (`MAX_IN_MEMORY_POST_SIZE`) | `ReadContent` | any non-empty body becomes a temp file with field name `file` (probe), incl. a POST without `Content-Type` (default `application/octet-stream`); forces migration to scheduler 6 |
| multipart boundary | 1..70 chars | `do_read_next` | 400 |
| Idle timeout | 500 s (`HttpServer::IDLE_TIMEOUT`) | `HttpConnectionBase::live_event` | connection closed |
| Response header | 4096 bytes (`HttpHeaderCreator::MAX_HEADER`) | `send_response` | `write_error`, connection closed without answer (but see the `LOG(DEBUG) << r_header.ok()` pitfall) |
| Listen backlog | 8192; `SO_REUSEPORT`, `SO_REUSEADDR`, `SO_KEEPALIVE`, `SO_LINGER {0,0}`, `TCP_NODELAY`; no `IPV6_V6ONLY` on POSIX (set only on Windows) | `ServerSocketFd::open` | |
| Concurrent connections | no limit except `RLIMIT_NOFILE`; each idle keep-alive socket holds an fd and two actors for up to 500 s | | |

Idle-timeout semantics: `live_event()` is called only on connection start, when a request is complete, on
`write_ok`, after migration and on a parse error - not per received byte. So a request must be fully received within
500 s of the previous event, and an answer must be written within 500 s of the request being complete;
`timeout_expired` always `stop()`s (this also kills a request still waiting for its answer, which the fork counts as
abandoned). (From code; not probed.)

Keep-alive: the server always answers `Connection: keep-alive` and never closes after a response;
`HttpQuery::keep_alive_` (`HTTP/1.0`, `Connection: close`) is parsed but ignored by `HttpConnectionBase` (probe: both
kept the socket open). Clients must close themselves.

Listener robustness: `TcpListener::start_up` retries `ServerSocketFd::open` every 5 s on failure, logging only at
ERROR level (invisible at the default `-v 0`); the process does not exit. Because of `SO_REUSEPORT`, a second server
started on the same port by the same user does **not** fail - both listen and the kernel splits connections
(probe: two `LISTEN` sockets on one port). An invalid port (`<= 0` or `>= 65536`, not checked by the option parser)
fails the same way ("Invalid server port"), so the process runs without that listener. `accept` errors other than
EAGAIN/EWOULDBLOCK (EINTR is retried by `skip_eintr`; EBADF/EFAULT/EINVAL/ENOTSOCK/EOPNOTSUPP are `LOG(FATAL)`) -
explicitly EMFILE/ENFILE/ECONNABORTED and, after a `LOG(ERROR)`, any other errno - mark the listening socket closed
-> `TcpListener` stops -> `HttpServer::hangup_shared` (LOG(ERROR) "TCP listener was closed") -> re-created by
`HttpServer::start_up` under `FloodControlFast` limits 1 per second and 10 per minute (`set_timeout_at(wakeup_at)`
otherwise); while it is closed the port refuses connections (from code, `ServerSocketFd.cpp` `accept`; not probed).

Query-level rejections in `ClientManager::send` (details in the ClientManager section): server closing -> dropped ->
429 `retry_after` 5; token starting with `0`, longer than 80, containing `/` or no `:` -> 401 "Unauthorized: invalid
token specified"; non-numeric bot id or bot id outside `--filter` -> 421 "Misdirected Request: forbidden token
specified"; bot id `<= 0` or `>= 2^54` -> 401; creation of a *new* `Client` is flood-limited per peer IP (20/min,
600/hour) and, after the first 600 s and only without `--local`, globally (1000/min, 10000/hour) -> 429 with
`Retry-After`. Peer IP is the socket address unless it is invalid or `IPAddress::is_reserved()` (private, loopback,
CGNAT, test ranges, and **every IPv6 address** - "TODO proper check"), then the `X-Real-IP` header
(`Query::get_peer_ip_address`): behind a local reverse proxy without `X-Real-IP` the per-IP limit is off, and a client
connecting directly over IPv6 chooses its own "IP" via `X-Real-IP`. Because `ServerSocketFd::open` does not set
`IPV6_V6ONLY` on POSIX and `IPAddress` has no IPv4-mapped handling, `--http-ip-address=::` on a dual-stack host would
make every IPv4 client appear as `::ffff:a.b.c.d` (IPv6 -> "reserved"), i.e. trusted `X-Real-IP` for everyone (from
code; depends on `net.ipv6.bindv6only`; unverified at runtime). A token for an unknown bot with method `close` gets
400 "the bot has already been closed" before flood control.

Option validation errors: see step 6 above; all exit with code 1 after printing the usage.

### Interfaces with other components

Inbound: CLI options and environment (`main`), POSIX signals, TCP connections on the API and stat ports.

Outbound (all `send_closure` to the `ClientManager` `ActorId` on scheduler 4):

| Caller | Call | Purpose |
|---|---|---|
| `HttpConnection::handle` | `ClientManager::send(PromisedQueryPtr)` | every API request |
| `HttpConnection::hangup` (fork) | `ClientManager::on_query_abandoned(token, method)` | `tgbotapi_bot_abandoned_requests_total` |
| `HttpStatConnection::handle` | `ClientManager::get_stats(Promise<BufferSlice>, args)` / `get_metrics(...)` (fork) | stat page, Prometheus |
| main loop | `ClientManager::close(Promise<Unit>)`, `ClientManager::dump_statistics()` | shutdown, periodic/signal dumps |
| main loop | `Scheduler::run_on_scheduler(11, ServerCpuStat::update)` | CPU stats |
| main | `HeapSampler::set_sampling_interval` (fork) | memory accounting |

The answer comes back through the `Query`'s `PromiseDeleter` promise; `Query::answer()`, `http_status_code()`,
`retry_after()` are the only fields `HttpConnection` reads. `ClientParameters`/`SharedData` are the configuration
interface to `ClientManager`, `Client` and `WebhookActor`.

### Changes of this fork in this area

Against upstream e3e9dd8 (`git diff e3e9dd8 origin/master -- <file>`; commits 7d8dd01, 13f57f4, c042330, 751351d,
fe023bc, ff63804, 18ac9b5, 657b7f4, 9476baa, 400ff69):

* telegram-bot-api.cpp: new options `--message-unload-delay-seconds`, `--tdlib-restart-{interval,memory-limit-mib,
  bot-memory-limit-mib,min-uptime-seconds,drain-timeout-seconds,cooldown-seconds}`, `--malloc-trim`,
  `--cpu-sampling-rate-hz`, `--memory-sampling-interval-kib`, `--http-stat-token` (+ `TELEGRAM_HTTP_STAT_TOKEN`), their
  checks and unit conversion; `HeapSampler::set_sampling_interval` before thread creation; the stat-port warning
  `LOG(PLAIN)` when the token is empty; the token passed into the `HttpStatConnection` creator; up to 1 s wait for
  `NetQueryStats` references at exit.
* ClientParameters.h: fields `message_unload_delay_`, `tdlib_restart_*_`, `malloc_trim_`, `cpu_sampling_rate_`,
  `memory_sampling_interval_` (with defaults used as option defaults). `SharedData` is unchanged.
* HttpConnection: `token_`/`method_` and `hangup()` reporting abandoned requests; `token_` cleared in `send_response`.
* HttpStatConnection: constructor takes the access token; `is_authorized` (Bearer, constant-time compare), 401/403
  answers with `WWW-Authenticate`; `/metrics` routing; generic `send_response(code, content_type, ...)`.
* Unchanged vs upstream: HttpServer.h, Watchdog.*. CMakeLists.txt adds sources (`BotMetrics`, `ClientManagerMetrics`,
  `CpuSampler`, `HeapSampler`, `MetricsWriter`), `rt`/`dl` linking, `TELEGRAM_BOT_API_HEAP_SAMPLING`, td-patches
  application and test executables.
* Tests: `test/restart/restart_test.py` `scenario_options`, `scenario_stat_access` (run via `test/run_all.sh`), and
  `test/test_docker.py` for the entrypoint.

### How to extend

**Add a command-line option (optionally with an env fallback).**
1. `ClientParameters.h`: add a field with a default and a unit-suffixed comment (fork convention: option names end with
   `-seconds`, `-mib`, `-kib`, `-hz`; README "Changes of this fork").
2. telegram-bot-api.cpp: for an env fallback, read `std::getenv` *before* `options.add_*` like `TELEGRAM_HTTP_STAT_TOKEN`;
   register with `add_checked_option(..., td::OptionParser::parse_integer(local))` (use a local when the value needs
   conversion, as the restart options do) or `add_option` for flags/strings; put range checks into an `add_check`
   lambda; convert and store into `parameters->...` after `init_status` (before `create_actor_unsafe<ClientManager>`,
   which moves `parameters`).
3. Read it via `parameters_->field` in `ClientManager`/`Client`/`WebhookActor`.
4. Non-secret options need no Docker change: `docker/entrypoint.sh` maps any `TELEGRAM_FOO_BAR=v` to `--foo-bar=v`
   (`true` -> flag, `false`/empty -> omitted). If the value is a secret, read it with `getenv` in `main` and add its
   env name to the entrypoint skip list. An env name mentioned in the docs must match an option
   (`test/test_docs.py` `test_documented_variables_exist`) or be `TELEGRAM_API_ID/HASH` or `TELEGRAM_BOT_API_*`;
   every `--option` mentioned in README/RESTARTS/METRICS/VERIFICATION/td-patches docs must exist as a string literal
   in telegram-bot-api.cpp (`test_documented_options_exist`). Document it in README's option table ("Changes of this
   fork"); add negative cases to `scenario_options`.
5. If the help text shows a default taken from `ClientParameters`, initialise the local from `parameters->...` before
   registering the option (as `tdlib_restart_min_uptime` does), so `--help` and the real default agree.

**Add an endpoint to the stat port.** In `HttpStatConnection::handle` after `is_authorized`, branch on
`http_query->url_path_` (exact match), add a `ClientManager` method taking `td::Promise<td::BufferSlice>` and the args,
pick the content type in `on_result` (it currently keys on `is_metrics_query_`; generalise to a member holding the
content type). Keep the auth check first; never echo the token. An error result currently goes to
`write_error`, which closes the socket without any HTTP response: for a new endpoint that can fail, map the error to
`send_response(code, "text/plain", ...)` instead. Add cases to `scenario_stat_access` `paths`.

**Add a route on the API port (e.g. a health check or `/file/bot...`).** In `HttpConnection::handle` before
`try_skip("/bot")`, match `url_path_` and answer with `send_response(code, content, 0)` or `send_http_error`
(`connection_` is already set at that point; `send_response` always sends `Content-Type: application/json`, so a
non-JSON route needs a content-type parameter); anything that needs bot state must go through `ClientManager`
(scheduler 4). Do not block: file serving would need an actor on a separate scheduler streaming with `write_next`
(there is no streaming response helper today, and `write_next` gives no "flushed" feedback, so pacing a large file
without buffering it all in `write_buffer_` needs a new mechanism - unverified design).

**Pass more request metadata into the bot logic.** `Query` already receives all headers
(`Query::get_header`, lowercase names). Add accessors there; do not copy slices out of `container_` lifetime.

**Add a dedicated thread/scheduler.** Add `get_<name>_scheduler_id()` returning the next id in `SharedData`, bump
`get_thread_count()` (it sizes `ConcurrentScheduler` and the per-thread `CpuSampler`s/`threads_` stats), create actors
with `create_actor_on_scheduler(name, id, ...)` or `run_on_scheduler`. Do not renumber 1..3: TDLib derives its
database/GC/slow-net schedulers as `0 + 1..3` from the scheduler where `td::ClientActor` is created (0)
(`Global::Global`, capped at `sched_count() - 1`), and `get_file_gc_scheduler_id()` intentionally equals TDLib's GC
scheduler (2). Update the thread list in METRICS.md (`scheduler` label) as well.

**Change HTTP limits.** Per-port knobs are the `HttpServer` constants (`MAX_IN_MEMORY_POST_SIZE`, `MAX_FILE_COUNT`,
`IDLE_TIMEOUT`); to make them per-port, add constructor parameters and pass them from `main`. Parser-wide limits
(`MAX_TOTAL_PARAMETERS_LENGTH`, `MAX_FILE_SIZE`, ...) live in TDLib `HttpReader.h` and require a td-patch
(td-patches/README.md; a new `000N-*.patch` is applied by CMake in name order). Raising
`MAX_IN_MEMORY_POST_SIZE` above 0 alone would silently *lose* small raw bodies: they then stay in
`HttpQuery::content_`, which `HttpConnection::handle` does not pass to `Query` (only `container_`, `args_`,
`headers_`, `files_`); today such bodies arrive as the uploaded file `file`.

**Add a periodic job.** Bot-API work belongs in `ClientManager::run_periodic_tasks` (1 s, scheduler 4); process-level
work that must run even when scheduler 4 is stuck can go into the main loop's cron block (wrap any `send_closure` in
`sched.get_main_guard()`; keep it cheap - it runs on the TDLib thread).

**Add a signal-triggered action.** Declare a `static std::atomic_flag need_x;`, call `need_x.test_and_set()` at the
start of `main` next to the others (a static flag starts *clear*, which means "requested": without this the action
fires on the first loop iteration), install a handler that only does `need_x.clear()` (async-signal-safe), and handle
`if (!need_x.test_and_set())` in the main loop, wrapping any `send_closure` in `sched.get_main_guard()`. Free
real-time slots start at `SIGRTMIN+3` (`td::set_real_time_signal_handler(3, ...)`; nothing else in the Bot API or
TDLib uses RT signals). Avoid SIGPROF (owned by `CpuSampler`) and SIGUSR1/2 (log rotation).

### Pitfalls, invariants and upstream-merge hotspots

* `parameters` is moved into `ClientManager`; any `parameters->` use in `main` after that line dereferences null.
* `SharedData::query_list_`, `event_buffer_`, `webhook_db_`, `tqueue_`, `unix_time_difference_` are single-threaded
  (scheduler 4). `Query` objects must be created and destroyed on scheduler 4 (the ctor links into `query_list_`).
  Moving `HttpConnection`, `ClientManager` or `Client` to another scheduler breaks this silently.
* `Query` keeps `MutableSlice`s into `container_` buffers moved from `HttpQuery`; method lowercasing is in place. Never
  rebuild `container_` or copy the `HttpQuery` before constructing the `Query`.
* `HttpConnection::connection_` must be handed back with `std::move` into `send_closure` or `release()`; a plain reset
  closes the client's socket and leaks the `HttpConnection` actor (the inbound side releases its callback without a
  hangup). `on_query_finished` must receive a value (`LOG_CHECK`).
* `HttpConnection::send_response` logs `LOG(DEBUG) << "Response headers: " << r_header.ok()` *before* checking
  `r_header.is_error()`. DEBUG is not compiled out (`STRIP_LOG` = DEBUG) and is evaluated whenever the global level is
  >= 4 (`-v 4+` or `--memory-verbosity 4+`), so if a modification makes the header exceed 4096 bytes, `Result::ok()`
  hits `LOG_CHECK` and the process aborts instead of reaching `write_error`. `HttpStatConnection::send_response` has
  no such line.
* HTTP parsing of small requests runs on scheduler 4, the same thread as all `Client`s; heavy parsing work (e.g. large
  JSON bodies up to 1 MiB) delays every bot. Requests with files migrate to scheduler 6 permanently for that socket.
* Uploads (and their temp files) are fully received before the token is checked, on both ports.
* Default logging still formats INFO messages for the memory log (`--memory-verbosity` 3); `Query` logs full
  arguments at INFO, and every log line of a bot carries its token in the actor name `[!Client/<token>]`, which also
  reaches crash dumps through the memory log (README "Security"); the watchdog stack-trace header itself prints only
  the context tag (bot id and instance number).
* Port conflicts are silent (`SO_REUSEPORT`; bind errors only at `-v >= 1`), and so are invalid ports: the listener
  retries every 5 s forever and the process never exits because of it.
* The 256 KiB request-head limit is timing-dependent (see the limits table); code that indexes or copies headers must
  not assume the head is <= 256 KiB.
* `X-Real-IP` is trusted for every IPv6 or private peer; if the API port is reachable over IPv6 or from untrusted
  private networks, per-IP flood control of bot creation can be bypassed. A proxy must overwrite the header.
* The main loop spins at ~1 kHz for the first 600 s (negative `run_main` timeout); both watchdogs are inactive for
  the first 600 s.
* `--dir`/`--files-dir` must exist; `--temp-dir` is created.
* Merge hotspots with upstream/master (Bot API 10.5): `parameters->version_` (upstream "10.5") and
  `project(... VERSION ...)` in CMakeLists.txt; upstream's TDLib update (bc9c263 -> f10611e, 1.8.71) changed
  `run_on_scheduler` callers from `[](td::Unit) {...}` to `[] {...}` (upstream telegram-bot-api.cpp main loop,
  Client.cpp and WebhookActor.cpp callers; in bc9c263 the signature is `run_on_scheduler(int32, Promise<Unit>)`) -
  the fork's only own caller, ClientManager.cpp `run_periodic_tasks` (malloc_trim), must follow (new TDLib signature
  itself unverified here). Upstream changed nothing else in the files of this section (`git diff e3e9dd8
  upstream/master`: only these two lines of telegram-bot-api.cpp). The option block of `main` is a textual conflict
  zone if upstream adds options; td-patches must still apply to the new TDLib.

### Open questions

* Why shutdown took ~1.2 s after a bot had existed (NetQueryStats wait loop, thread joins or static destructors).
* Whether the ~1 kHz main-loop spin during the first 600 s is intended upstream behaviour (it predates the fork); a
  fix would initialise `next_watchdog_kick_time` to `start_time + 600`.
* (Answered) `[t N]` ids are not stable: they are assigned in thread start order by `ThreadIdManager` (see the
  scheduler map); map a `[t N]` to a scheduler through log lines of known actors instead.
* METRICS.md describes `scheduler="1"` as "their databases"; per the code above it carries the main MTProto sessions
  and `TdDb` runs on 3 for bots. Not confirmed by a per-thread CPU measurement with real bots (no Telegram access in the
  probe environment); if confirmed, METRICS.md should be corrected.
* Behaviour of a request that takes longer than 500 s to upload (e.g. 2000 MB in `--local` over a slow link) was
  derived from code only; a probe would need > 8 minutes.
* Exact signature of `Scheduler::run_on_scheduler` in TDLib 1.8.71 (only the caller change in upstream is visible).

I checked how the RAM spill plugs into the fork. **The reports survived, nothing on the fork side blocks it, and Stage 0 can be implemented now.** Stages 1–3 can be written now, but Stage 3 needs new tests before it is merged, and it needs Stage-0 data from production before it is turned on there.

**Paths.** TDLib code is cited as `src-pr3/td/...` (full path `$SCRATCH/src-pr3/td/...`). Server code, tests and docs are cited from the repository `/home/user/telegram-bot-api` (branch claude/tender-ride-pnu1zf, HEAD 7afd9d2), without a prefix: `Client.cpp:9784` means `telegram-bot-api/Client.cpp`.

I did not use src-pr3 for server files, because they are not clean:
* `src-pr3/telegram-bot-api/{Client.cpp,Client.h,BotMetrics.cpp,BotMetrics.h}` already contain the Stage-0 server draft (`s0-patchgen/server.diff`, mtime Dec 5 00:00). The task text says it is not applied.
* So their line numbers after line 6869 are 52–57 higher than in master. For example, setOption "message_unload_delay" is at `Client.cpp:9784` in master and at :9841 in src-pr3.
* `build-pr3` is in a mixed state: its `Client.cpp.o` (Dec 5) contains the draft's fileRegistry symbols, and `ninja -n telegram-bot-api` lists 290 pending steps.
* TDLib line numbers in src-pr3 match the reports.

**Terms.** E is my evidence directory, `$SCRATCH/spillspec/fork-integration/`. "(est.)" marks an estimate.

## 0. Short answer

### 0.1 Did the reports survive?
Yes, all of them:
* **Spill design:** `spill/results/design.md`, the two critiques `crit_tdlib.md` and `crit_perf.md`, and the five research labels `research_*.md`.
* **The multi-core work that changed the design:** `arch/results/design.md` (§3 S1–S7, §4), `disk.md`, `crit_ops.md`, `crit_perf.md`; also `baseline.md`, `multiprocess.md`, `multithread.md`.
* **Raw evidence:**
  * the prototype `spill/feasibility/proto` (`run_300k_final.txt`);
  * the codec `spill/compression/compact.h` with its runs;
  * memory runs including `default.txt` and `trimlock.txt`;
  * latency A/B runs;
  * the index benchmark;
  * the latency label's stall injector.
* **The unmerged Stage-0 draft:** `s0-patchgen/`.

### 0.2 Do they contain everything needed?
For the fork side, not quite. They gave the direction in one or two sentences per topic:
* patch 0003;
* setOption;
* the `getMemoryObjectCounts` poll;
* a `thread_local` budget;
* a delay-0 test;
* the latency gate.

This report turns that into exact touch points, each checked in the code (§1–§7, and code_sites in the structured output). I found 22 integration defects or gaps. None is a blocker; all have fixes, and 6 need a decision from you.

### 0.3 Is the Stage-0 draft a usable basis?
Yes. It is the instrumentation Stage 3 needs, and it works. I verified it end to end:
* With the patch split proposed in §1, real CMake applies it.
* It builds: 628 steps, no new warnings.
* container-test passes.
* Its metrics reach `/metrics`.
* It survives a graceful restart and the server exits cleanly.
* **`restart_test.py` passes all 18 scenarios.**

It must not be merged as it is: `test_docs.py` fails on 3 undocumented metrics, so `run_all.sh` fails. Nine smaller fixes for the draft and one rule for Stage 3 are in §3.4.

### 0.4 Can it be implemented now?
* **Stage 0:** yes, after the fixes.
* **Stages 1–3:** the integration is specified and the code can be written now.
* **Stage 3 cannot be validated with today's offline tests.**
  * Offline bots have 0 file nodes: `file_node` = 0 before and after a restart, measured in E6.
  * Bot API `getFile` always calls `downloadFile` (`Client.cpp:17452-17455`). Offline, the download stays pending, so the node stays busy and cannot be spilled.
  * Before merging Stage 3, two new tests are needed:
    * an offline driver that links tdcore and uses `restart-test-fake-auth`;
    * a lag benchmark with several TDLib instances on one thread.
* **Production:** turning Stage 3 on still waits for at least 7 days of Stage-0 data (T, cold share), as the design's go/no-go rule says.

### 0.5 Experiments I ran
* **E1 – patch split** (`E/patchsplit`).
  * I built a new 0001 (18 files) and a new 0003 (FileManager.{h,cpp}) from pristine TDLib bc9c263 plus the draft.
  * I replayed CMake's logic exactly:
    * run 1 applied 0001, 0002 and 0003;
    * run 2 skipped all three;
    * the README's regeneration recipe reproduced each of the 3 patches byte for byte;
    * manual GNU `patch -p1` also applied all three.
  * Negative case: if 0001 keeps its FileManager.h hunk while 0003 also edits FileManager.h, regenerating 0001 pulls 0003's lines into it.
* **E2 – real CMake** (`E/s0-configure*.log`). Configure logged "Applied …0001/0002/0003". A second cmake run applied nothing.
* **E3 – TDLib 1.8.71** (`E/up171`). 0003 applies strictly (`git apply --check`) to FileManager.{h,cpp} of f10611ee, fetched from GitHub. `class FileNode` and `get_file_node_raw` are unchanged between bc9c263 and f10611ee.
* **E4 – two rollout traps** (`E/patchsplit/upgrade`, `E/patchsplit/newfile`).
  * A checkout that still has the old 0001 applied fails configure: "td_api.tl: patch does not apply".
  * A file created by a patch survives `git -C td checkout .`. The next configure then fails with "already exists in working directory".
* **E5 – docs test** (`E/docscheck`). `test_docs.py` run against the draft's `BotMetrics.cpp` fails. Undocumented: `tgbotapi_bot_idle_file_nodes`, `tgbotapi_bot_idle_file_node_accesses_total`, `tgbotapi_bot_file_registry_bytes`.
* **E6 – full build and run of the draft** (`E/s0tree`, `E/s0build`).
  * Build: `flock -w 7200 …/arch/bench.lock cmake --build s0build --target telegram-bot-api restart-test-fake-auth restart-test-fake-updates container-test heap-sampler-test -j 4`.
  * Build result: 10 min 21 s wall, 37 min 51 s user; the only warnings are the 9 known ones in `heap_sampler_test.cpp`.
  * container-test: ALL CHECKS PASSED.
  * `E/s0_metrics_check.py`:
    * the new families appear;
    * the types `file_node_slot` and `generate_file_location` are present;
    * a graceful restart succeeds;
    * exit code 0, no logged errors.
  * `restart_test.py`: ALL SCENARIOS PASSED (18/18), logs in `E/s0-restart.log`.
  * Not run on the draft: heap-sampler-test (the draft does not touch it) and `latency_ab.py`.

## 1. td-patches layout

### 1.1 How CMake applies and checks patches
* **Apply** (`CMakeLists.txt:5-42`):
  * It globs `td-patches/*.patch` and sorts the names.
  * For each patch, inside td/, it runs `git --git-dir=<build>/td-patches-git --work-tree=. apply --whitespace=nowarn --reverse --check <patch>`.
    * If that succeeds, the patch is already applied and is skipped.
    * Otherwise it applies the patch forward. A failure there is `FATAL_ERROR "Failed to apply …"`.
  * The empty bare git dir in the build dir (`:17-26`) makes this work whether td is a submodule, a plain directory or a Docker copy.
* **Check** (`CMakeLists.txt:44-60`):
  * This is the only content check.
  * It looks for 5 strings of 0002 in `Container.h`.
  * It also runs when patches were applied by hand with `-DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF`.
* **Regeneration** (td-patches/README.md, "Updating TDLib", step 3):
  * A patch is rebuilt from `git -C td diff -- <the files listed in the patch>`.
  * That is why patches must change different files.
  * Hunks that do not overlap would still apply, but regeneration would mix the patches (E1, negative case).

### 1.2 Who owns what today
* **0001** owns 19 files:
  * `td_api.tl`;
  * 14 manager headers;
  * `MessagesManager.cpp`;
  * `Requests.{h,cpp}`;
  * `files/FileManager.h`, but only for the `friend class Requests` hunk (patch lines 336-345, `FileManager.h:397-399`).
* **0002** owns `tdutils/td/utils/Container.h`.
* Outside FileManager.{h,cpp}, only `Requests.cpp:3004-3007` (0001) reads FileManager internals. I checked this with grep over `td/td`.

### 1.3 Proposed split

| Patch | Owns | Change |
|---|---|---|
| `0001-memory-object-counts` | `td_api.tl`, 14 manager headers, `MessagesManager.cpp`, `Requests.{h,cpp}` (18 files) | Drop the FileManager.h hunk. `Requests.cpp` takes the file counts from `FileManager::get_memory_object_counts()` and adds `getFileRegistryStatistics` (TL types in `td_api.tl`). This is exactly `p0001-new-parts.diff`. The two FileManager methods are in its public part (after `init_actor`, `FileManager.h:483`), so no `friend` is needed |
| `0002-container-retired-slots` | `Container.h` | unchanged |
| `0003-file-registry` (new) | `td/telegram/files/FileManager.h` and `FileManager.cpp`; also `FileLocation.h` or `PhotoSizeSource.cpp` if Stages 1–2 need them (no patch owns them today) | Stage 0 (stamping, epochs, statistics), Stage 1, Stage 2 and Stage 3 |

Rules for the split:
* **One patch for all stages.** All stages change the same files, so they share one patch file. The stages are separate commits of the fork.
* **No new files in 0003.** E4 showed that a created file survives the README's revert step `git -C td checkout .` and breaks the next configure. If you want new headers anyway, change step 1 to `git -C td checkout . && git -C td clean -f -- <the new files>`. Avoid new .cpp files: they need `td/CMakeLists.txt`, which has an explicit source list that changes at every TDLib update.
* **Dependency in one direction only, from 0001 to 0003.**
  * FileManager should return plain types: `vector<pair<const char*, int64>>`, or a struct of name/value pairs.
  * `Requests.cpp` (0001) converts them to td_api objects.
  * The draft's FileManager.h returns `td_api::object_ptr<td_api::fileRegistryStatistics>` instead, which also makes 0003 depend on 0001's TL schema.
  * Document that 0001 does not compile without 0003.
* **No new CMake content check.** A missing 0003 fails loudly when `Requests.cpp` is compiled.
* **Existing checkouts.** After pulling the new patches, run `git -C td checkout .` (plus the clean step if new files are used) and then CMake. Docker builds start from a fresh `COPY .` and are not affected.

## 2. Configuration

### 2.1 How server options reach TDLib
1. **Server.** `Client.cpp:9769-9786` sends setOption while TDLib waits for its parameters, before setTdlibParameters (`:9788-9801`). The persistent `message_unload_delay` is reset with `optionValueEmpty` when its flag is absent (`:9776-9786`).
2. **TDLib queues them.** Before initialization, setOption is a preauthentication request and goes into `pending_preauthentication_requests_` (`Td.cpp:208-224`, `350-355`).
3. **TDLib applies them before FileManager exists.**
   * `init_options_and_network` creates OptionManager (`Td.cpp:1046-1047`).
   * The OptionManager constructor loads persisted options from the config pmc in td.binlog (`OptionManager.cpp:62-77`).
   * Right after that, the queued getOption/setOption requests are processed (`Td.cpp:865-873`).
   * Then AuthManager is created (`:924`), then FileManager (`:928` → `1138-1141`: constructor, `register_actor`, `init_actor`).
   * **Result: on every start and every graceful restart, FileManager's constructor and `init_actor` already see the server's values.**
4. **Allowed names.**
   * Unknown names are accepted only with the prefix x or X (`OptionManager.cpp:1081-1102`), for bots and users alike, with any value type and no range check.
   * Any other unknown name gets 400 "Option can't be set" (`:1106-1108`). `TdOnOkCallback` logs that as ERROR (`Client.cpp:6796-6805`), and `restart_test` fails on logged errors, so a misspelled name would be caught.
   * The server already uses an x option: `xallowed_update_types` (`Client.cpp:18784`, `10197-10205`).
   * Patching `OptionManager.cpp` for proper named options would add a file to 0003 for no benefit.
5. **Persistence.**
   * `set_option` writes the value to the config pmc (`OptionManager.cpp:388-399`) and skips the write when the value is unchanged (`:396`).
   * **The server must send every spill option on every start, either the value or `optionValueEmpty`.** Otherwise, removing the flag would leave spilling on.
6. **Update to the server.** x options also produce `updateOption` to the Client (`OptionManager.cpp:406-415`). The Client ignores names it does not know (`Client.cpp:10167-10215`; before authorization they are filtered at `9866-9878`).
7. **Reading the options in FileManager.**
   * Use `G()->get_option_integer` / `get_option_boolean` (`Global.cpp:312-314`, `Global.h:169-171`) → `OptionManager::get_option_integer` (`OptionManager.cpp:364-375`).
   * `get_option` returns a std::string by value from TsSeqKeyValue, under a lock (`:418-420`), so each read allocates.
   * So read them in `init_actor` and once per access epoch (one minute), and cache them in members. Never read them per access or per tick.
   * OptionManager is destroyed after FileManager (`Td.cpp:540` vs `586-587`). Do not read options in `~FileManager`.
8. **Gate.** Before each sweep, check `!file_db_ && !context_->keep_exact_remote_location()` (`FileManager.cpp:1311-1313`, `Td.cpp:1126-1128`). `is_bot` (`AuthManager.h:31-33`) can change at the first login, so check it every time, not once at start.

### 2.2 Proposed options

| Server flag | ClientParameters field | TDLib option | Values |
|---|---|---|---|
| `--tdlib-file-spill-delay-seconds` | `file_spill_delay_` | `xfile_spill_delay` (integer; empty means off) | 0 = off; otherwise 600–2592000 (the bounds are an estimate) |
| `--tdlib-file-spill-min-nodes` | `file_spill_min_nodes_` | `xfile_spill_min_nodes` (empty means 20000) | 0 to 10^9 |
| `--tdlib-file-spill-stress` (tests only) | `file_spill_stress_` | `xfile_spill_stress` (boolean) | Spill every eligible node on every tick, regardless of age and of min-nodes. Requires a delay > 0. This is separate from "off", as crit_perf §5 asked |

* **Verify-on-spill is always on**, with no flag. The design's `--tdlib-file-spill-verify` would only add a way to switch off the guard against defect D1.
* **The work budget is a constant per thread** (§5.1), with no flag. A flag would need a unit outside the README's list (`-seconds`, `-mib`, `-kib`, `-hz`; `README.md:128-131`). Add one only if the lag benchmark shows that tuning is needed.
* **No disk-tier flags.** The disk tier was rejected (arch §4).
* **Touch points:**
  * `ClientParameters.h:121-122`;
  * `telegram-bot-api.cpp:271-275` (two integer options and one flag) and `:384-388` (ranges; stress requires a delay);
  * `Client.cpp:9776-9786` (three setOption calls, each with the value or empty).
* **Docker.** `docker/entrypoint.sh:16-33` maps `TELEGRAM_TDLIB_FILE_SPILL_*` to the flags automatically.
* **Changing values.** Flags are parsed once, so changing a value needs a server restart. Running instances keep their cold nodes, which keep working.
* **Canary.** The flags apply to the whole process, so they cannot target one bot. Use a canary shard (arch S7), or add a bot filter flag (a decision for you).

## 3. Metrics

### 3.1 How the statistics flow today
1. `ClientManager::run_periodic_tasks` runs every second (`ClientManager.cpp:209-243`; `ClientManager.h:180`).
2. Each bot is polled once per 60 runs, with bots spread by id (`:216-228`; `ClientManager.h:136`), and also once at authorization (`Client.cpp:9830`).
3. `Client::update_tdlib_statistics` (`:8825-8839`) does nothing when the bot is not authorized, is closing or is restarting. Otherwise it sends `getStorageStatisticsFast` and `getMemoryObjectCounts`.
4. `TdOnGetMemoryObjectCountsCallback` (`:6847-6866`) passes the counts to `BotMetrics::set_tdlib_object_counts` (`BotMetrics.cpp:129-131`).
5. They are exported as `tgbotapi_bot_tdlib_objects{type}` (declared at `:242`, written at `323-327`).

Where things live:
* BotMetrics belongs to ClientInfo (`ClientManager.h:77`, `91`) and is passed to every new Client (`ClientManager.cpp:190-193`).
* It may be used only on the client scheduler (`BotMetrics.h:32-33`).
* A graceful restart creates a new Client (`ClientManager.cpp:481`).

### 3.2 Counter bugs in 0001 (verified in the code)
* **`file_node` counts slots, not nodes.** It is `file_nodes_.size()` (`Requests.cpp:3005`).
  * Slot 0 is reserved (`FileManager.cpp:1317`, `4768-4772`).
  * Slots of merged nodes stay empty (`:2442`).
  * Reference workload: 806,064 slots for 700,056 nodes.
* **`remote_file_location` is always 0 for bots.** It is `remote_location_info_.size()` (`:3006`).
  * That container is used only when `keep_exact_remote_location()` is true (`FileManager.cpp:1762-1773`, `1965-1968`, `4172-4175`), which is never the case for bots.
  * Bots use `remote_location_to_file_id_` (`:1776`, `1981`).
* **`file_id` includes reserved and recycled ids.** It is `file_id_info_.size()` (`:3004`), which includes the reserved id 0 (`:1316`) and ids recycled through `empty_file_ids_` (`:1649`, `4757-4760`).
* **Generate locations are not exported at all.**

### 3.3 Keeping TDLib counters across graceful restarts
* **The promise.** METRICS.md:33-34 says a bot's metrics are not reset by graceful restarts.
* **The problem.** TDLib counters start at 0 in every new instance.
* **The pattern the draft uses:**
  * The Client remembers the last value of each TDLib counter. This member belongs to the Client, so it starts empty with the new instance.
  * It adds only the positive difference to a map in BotMetrics, which outlives instances.
  * Gauges are simply replaced at every poll.
* **Gap.** Up to 60 s of the old instance's counts are lost.
* **Fix.** Send the statistics request right before `td_api::close` in `Client::check_restart` (`Client.cpp:8768-8773`) and in `Client::close` (`8634-8645`). TDLib answers the request synchronously, before it closes.

### 3.4 Review of the Stage-0 draft

**What it does:**
* **Access stamps.**
  * It adds a uint32 `last_access_` in FileNode's tail padding (after `FileManager.h:197-198`); sizeof stays 464 bytes, measured earlier in `s0-size`.
  * It stamps it at the 5 node creation sites (`FileManager.cpp:1664`, `1708`, `1795`, `1850`, `1938`).
  * It also stamps it in `get_file_node_raw` (`2682-2694`) through `on_file_node_access`.
* **Unstamped lookup.** It adds `find_file_node`, a copy of the old lookup that does not stamp, used by `FileNodePtr::operator bool` (`575-577`) and by the `register_remote` path for already known files (`1777`).
* **Epoch timer.** A 60 s timer starts from `init_actor` through a new `timeout_expired`. FileManager had no timers before; the `loop()` at `FileManager.cpp:3453` belongs to `ForceUploadActor`.
* **Idle-access counters** for 1 h, 6 h, 1 d and 7 d.
* **Corrected counts** in `get_memory_object_counts()`.
* **`getFileRegistryStatistics`.** It samples up to 4096 slots directly, without stamping, to estimate idle shares and memory sizes.
* **Server side.** A callback that accumulates differences and exports 3 metric families.

**Checked:**
* **The live-node count is exact.** Every `next_file_node_id()` (`1663`, `1707`, `1794`, `1849`, `1937`) is followed by a node assignment, and `:2442` is the only place that empties a slot. So "slots − 1 − deleted" is exact.
* **The timer can be armed from `init_actor`.** `set_timeout_at` works there (`Actor.h:63-65` → `Scheduler.cpp:502`), because FileManager is registered on the same scheduler (`Td.cpp:1139`).
* **The timer is charged to the bot.** It runs in Td's Global context (`ActorInfo.h:40-41`), so its CPU time and memory count for the bot.
* **E6:** 18/18 restart scenarios pass.

**Required changes:**

| # | Problem | Fix |
|---|---|---|
| S0-1 | `test_docs.py` fails on 3 undocumented metrics (E5), so `run_all.sh` fails | Add METRICS.md rows |
| S0-2 | `file_id` still counts ids parked in `empty_file_ids_` | Subtract `empty_file_ids_.size()` |
| S0-3 | FileManager.h returns a td_api type, so 0003 depends on 0001's schema | Return a plain struct |
| S0-4 | The TL type has fixed fields. Stage 3 needs about 10 more, which means a second schema change. Every change of `td_api.tl` rebuilds almost all of tdcore (628 steps, 38 CPU-minutes in E6) | Design the TL once for Stages 0–3 (§3.5) |
| S0-5 | The last ≤ 60 s of counts are lost at a restart | Poll once more before close (§3.3) |
| S0-6 | `tgbotapi_bot_idle_file_node_accesses_total` appears only after the first non-zero difference; it was absent in E6 | Export 0 for every threshold from the start |
| S0-7 | `file_node` changes meaning from slots to live nodes: −13% on the reference workload, which silently shifts dashboards | Decide; note it in METRICS.md; keep `file_node_slot` |
| S0-8 | No test asserts the new metrics | In restart_test `resources`, assert the new types and `file_node ≤ file_node_slot` |
| S0-9 | The memory estimates assume glibc chunk sizes (`get_allocation_size`) | Call them estimates in METRICS.md |
| S0-10 (Stage 3) | `find_file_node` returns `file_nodes_[id].get()`. With tagged slots, the known-file path (`1777`) and `operator bool` would dereference a cold locator | The known-file path reads the FromServer bit from the locator; `operator bool` returns true for cold slots without restoring |

**Verdict:** a usable basis.

### 3.5 Metrics for Stage 3
TL types, in 0001, after `td_api.tl:9807`:
```
fileRegistryValue name:string value:int53 = FileRegistryValue;
fileRegistryStatistics gauges:vector<fileRegistryValue> counters:vector<fileRegistryValue> = FileRegistryStatistics;
getFileRegistryStatistics = FileRegistryStatistics;
```
The names are a contract between 0003 and `Client.cpp`. The server ignores names it does not know, so new values never need a schema change.

| Metric | Type | Across restarts |
|---|---|---|
| `tgbotapi_bot_tdlib_objects{type}` with `file_node`, `file_node_slot`, `file_node_cold`, `remote_file_location`, `local_file_location`, `generate_file_location`, `file_id` | gauge | per instance |
| `tgbotapi_bot_idle_file_nodes{idle_ge}` | gauge (sampled estimate) | per instance |
| `tgbotapi_bot_file_registry_bytes{part}` with `nodes`, `file_references`, `node_slots`, `file_ids`, `location_indexes`, `cold_records`, `cold_dead`, `cold_free` | gauge (estimate) | per instance |
| `tgbotapi_bot_idle_file_node_accesses_total{idle_ge}` | counter | accumulated |
| `tgbotapi_bot_file_node_spills_total`, `tgbotapi_bot_file_node_restores_total`, `tgbotapi_bot_file_node_restore_seconds_total` | counters | accumulated |
| `tgbotapi_bot_file_spill_work_seconds_total`: sweep, verify and compaction time on the TDLib thread | counter | accumulated |
| `tgbotapi_bot_file_spill_verify_failures_total` | counter | accumulated |
| `tgbotapi_bot_file_node_restore_max_burst_seconds`: longest burst of restores less than 100 µs apart, during the last minute | gauge | per instance |

Alerts:
* any increase of verify failures;
* a burst above 0.5 ms;
* a regression of `tgbotapi_scheduler_max_lag_seconds{scheduler="0"}` (METRICS.md:168-169).

## 4. Memory accounting

### 4.1 How HeapSampler charges the spill
* **How charging works.**
  * Each allocation is sampled with p = 1 − exp(−(n+16)/interval) and charged with weight chunk/p to the owner of the current actor context (`HeapSampler.h:15-27`).
  * A free is charged to the owner recorded at allocation, whatever thread frees it (`HeapSampler.cpp:700-722`).
* **Why the spill lands on the right bot.**
  * FileManager inherits Td's Global context (`ActorInfo.h:40-41`; registered at `Td.cpp:1139`).
  * The Client registers that context for the bot, part `tdlib` (`Client.cpp:8964-8988`).
* **Consequences:**
  * Slabs allocated in `FileManager::timeout_expired` are charged to the bot's `tdlib` part.
  * Nodes restored in any Td actor are charged there too.
  * Nodes freed by the sweep reduce it immediately.
  * Destruction on scheduler 2 (`FileManager.cpp:1334-1337`) is still charged correctly.

### 4.2 Constraints on the implementation
* **(a) Never over-align slabs.** Allocations aligned to more than 4 KiB are never sampled (`HeapSampler.cpp:1015`), so they would stay unattributed.
* **(b) Never sweep in a helper actor with `need_context=false`,** such as SleepActor (docs/architecture/08-fork-infra.md:65-74). Restores inside such events would be unattributed. There is no drift, because frees go to the allocating owner.
* **(c) The slab size decides where the cold store lives.**
  * Sampled blocks live in HeapSampler's own region (`HeapSampler.cpp:43-48`).
  * At the default 64 KiB interval: p = 0.632 for a 64 KiB slab, 0.061 for a 4 KiB block (arithmetic).
  * So about 63% of 64 KiB slabs would be HeapSampler page runs rather than glibc chunks.
  * This does not affect correctness. 4 KiB blocks are still preferable, because on glibc they also reuse the 480-byte holes of freed nodes better (crit_perf §1.4, est.).
* **(d) The per-bot figure is an estimate, not exact.** σ ≈ √(interval·memory) (METRICS.md:212-214).

### 4.3 The two restart limits
* **`--tdlib-restart-bot-memory-limit-mib`:**
  * It compares `get_restartable_memory()` = client + tdlib parts (`BotMetrics.cpp:194-198`; `ClientManager.cpp:381-391`).
  * Spilling lowers that directly, so this limit keeps working and becomes the main one.
* **`--tdlib-restart-memory-limit-mib`:**
  * It compares process RSS (`td::mem_stat().resident_size_`, `ClientManager.cpp:371-380`) and restarts the bot with the most accounted heap.
  * On glibc, freed node memory stays in the arena:
    * freeing 392 MiB of nodes moved RSS by +0.0 MiB;
    * `malloc_trim` returned 2.3 MiB in 282 ms (`spill/memory/runs/default.txt:64-69`);
    * the memory is reused instead: 35k new nodes added only 0.8 MiB of RSS (`:71`).
  * So the RSS trigger keeps firing while restarts free little RSS. The cooldown (10 s) and the minimum uptime (3600 s) bound how often.
  * This problem exists today (RESTARTS.md:135-136); spilling makes it worse.

### 4.4 Allocator
* **The Docker image uses glibc only.** The runtime image is debian:bookworm-slim without jemalloc (`Dockerfile:20-25`).
* **HeapSampler works with jemalloc.** VERIFICATION.md:16-18; `run_all.sh:27-35` runs heap-sampler-test with it; `libjemalloc.so.2` is installed on this machine.
* **jemalloc's default settings do not return memory at once.**
  * With the default configuration, the spill returned 0 MiB immediately.
  * With `MALLOC_CONF=background_thread:true`, memory came back within 5–10 s, even when the process was idle (`spill/critique-performance-ops/decay_out.txt`, `je_*.txt`).
  * crit_ops D21: memory-limit restarts may overshoot under jemalloc, so run the `policy`, `policy_limits` and `memory` scenarios with `LD_PRELOAD`.
* **Adding jemalloc to Docker** (optional, a decision for you):
  * install `libjemalloc2`;
  * set `LD_PRELOAD` in the entrypoint (the path depends on the architecture: `/usr/lib/<triplet>-linux-gnu/`);
  * set `MALLOC_CONF=background_thread:true`;
  * gate it with a `TELEGRAM_BOT_API_*` variable, which `test_docs.py:48-55` exempts from its option check.
* **malloc_trim.**
  * Today it runs only after restarts with `--malloc-trim`, on the file GC scheduler (`ClientManager.cpp:232-240`, `492-495`).
  * It stalls allocations on other threads: 137 ms at 700k nodes, 380 ms at 2M (`spill/memory/runs/trimlock.txt`).
  * **Never call it from the sweep.** Leave `--malloc-trim` as it is. Under jemalloc it has no effect.
* **Recommendation.**
  * On glibc, use the per-bot limit as the main limit and set the RSS limit higher as a safety net.
  * Try jemalloc with `background_thread` on the Stage-3 canary (arch S7).

### 4.5 T versus restart cadence
* Nothing is spilled until T after an instance starts.
* So spilling never runs in two cases:
  * when `--tdlib-restart-interval-seconds` is shorter than T;
  * when memory restarts happen after the minimum uptime (3600 s) but before T.
* Use `tgbotapi_bot_instance_uptime_seconds` together with the Stage-0 idle data when you choose T.

## 5. Thread budget, graceful restarts and close paths

### 5.1 One budget per TDLib thread (S1)
All Td instances run on scheduler 0 (`Client.cpp:8977-8980`; docs/architecture/README.md:103). Each FileManager is created, ticks, hangs up and is destroyed on that thread (`Td.cpp:1138-1141`, `721`, `540`). Proposed code, in `FileManager.cpp` (anonymous namespace after line 52):
```cpp
// spilling of all TDLib instances on one thread shares one budget; TD_THREAD_LOCAL is __thread on GCC and Clang
// (tdutils/td/utils/port/thread_local.h), so only trivial types can be used
constexpr double SPILL_WINDOW = 0.025;    // seconds (est.)
constexpr double SPILL_BUDGET = 0.00025;  // seconds of work per window and thread, 1% of it (est.)
TD_THREAD_LOCAL double spill_window_start;
TD_THREAD_LOCAL double spill_window_used;
TD_THREAD_LOCAL int32 spill_backlog_count;  // FileManagers of the thread with pending spill work
```

On each tick:
1. If the window has expired, start a new one.
2. `share = SPILL_BUDGET / max(1, spill_backlog_count)`.
3. `allowed = min(share, SPILL_BUDGET − used)`.
4. Work, reading `Time::now()` every 16 or so nodes, so an instance overshoots by at most about 30 µs (est.).
5. `used += elapsed`.
6. Re-arm after SPILL_WINDOW while work is pending; otherwise at the next epoch.

Bookkeeping:
* A change of `has_backlog_` increments or decrements the shared count.
* `hangup` clears it (`FileManager.cpp:5386`, before `stop()` at `:5430`); `~FileManager` (`:1334`) checks that it is cleared.
* The work counted includes scanning, encoding with verification, and compaction.
* Instances below min-nodes never have pending work and keep only the 60 s epoch timer.
  * Timer cost: crit_perf measured 1.1–1.7% of a core for 100–1000 actors with 100 ms timers.
  * 60 s timers cost about 600 times less (est.).

Why 0.25 ms every 25 ms instead of 1 ms every 100 ms:
* The share is the same, 1%.
* Harm follows how long one event blocks, not the share (crit_perf §2.4).
* 1 ms × 10 per second measured PASS on p99 and INCONCLUSIVE on p99.9 (`spill/latency/ab/net1ms_r10.txt`).
* The final numbers come from test T2.

If TDLib instances are ever split over several threads (arch option C), each thread gets its own variables automatically.

### 5.2 Graceful restarts and close paths
**All close paths go through Td::close:**
* a graceful restart (`Client.cpp:8768-8773`);
* `Client::close` for close, logOut and inactive bots (`:8634-8645`);
* server shutdown;
* a close started by TDLib itself.

**Order:**
1. FileManager's actor is reset (`Td.cpp:721`).
2. `hangup` (`FileManager.cpp:5386-5431`) cancels queries, sets `is_closed_`, and `stop()` cancels the timer.
3. Later the FileManager object is destroyed (`Td.cpp:540`).
4. `~FileManager` moves the containers to the GC scheduler with `destroy_on_scheduler` (`:1334-1337`).
5. OptionManager is destroyed (`Td.cpp:586-587`).

**Requirements:**
* **(a)** The tagged slot type's destructor frees only hot nodes (D4). The cold store goes into the same `destroy_on_scheduler` call.
* **(b)** Between `hangup` and destruction, other managers may still read nodes. Restores are synchronous and need no actor, so they still work.
* **(c)** The sweep returns at once when `is_closed_ || G()->close_flag()`.
* **(d)** `hangup` releases the instance's share of the budget.
* **(e)** During draining the network is off; restores are not affected.
* **(f)** A restarted instance starts with an empty registry, so nothing is migrated. Fewer allocations are freed at teardown, which should make closing faster (est., not measured).

**Rollback:** remove the flag and restart the server, or restart a canary shard.

## 6. Tests and gates
These existing tests must pass unchanged, with spilling off and on:
* container-test (`run_all.sh:22`);
* heap-sampler-test with glibc and jemalloc (`:24-35`);
* `test_tools.py` and `test_docs.py` (`:39-40`);
* `restart_test.py` (`:43`);
* `test_docker.py` (`:46`).

| # | Test | Content |
|---|---|---|
| T1 | New target `file-spill-test` (EXCLUDE_FROM_ALL, links tdcore; pattern of `spill/feasibility/proto/driver.cpp`) | One offline Td on `ConcurrentScheduler(0,0)` with a database made by `restart-test-fake-auth`. It registers 700k or more remote files via `getRemoteFile`: all 10 PhotoSizeSource kinds, documents, sticker-set thumbnails, web files, profile photos; plus local, `#url#` and `#file_id#` generate nodes and merges. Stress option on. It compares `to_string(td_api::file)` before spilling and after restoring; that string contains persistent ids, i.e. serialized locations with access_hash and file_reference. It checks the counts from `getFileRegistryStatistics`, then closes the instance with cold nodes (D4). It also prints valid file ids for T6. CMake target after `CMakeLists.txt:176`; a 30k-node mode in `run_all.sh` |
| T2 | Lag benchmark (a mode of T1), run under the bench lock | 10 Td instances with 300k–700k nodes each on one thread, all spilling a backlog. A probe actor with a 5 ms timer measures lag. Gate: p99 +0.5 ms and p99.9 +1 ms against spilling off, the same allowances as `latency_ab.py:61-68` |
| T3 | `restart_test` with spilling on | An environment variable read in `testlib.Server` (`testlib.py:160-176`) appends `--tdlib-file-spill-delay-seconds=600 --tdlib-file-spill-stress` to all 18 scenarios |
| T4 | `restart_test` `options` (`restart_test.py:497-511`) | Reject a negative delay, a delay below the minimum, a negative min-nodes, and stress without a delay |
| T5 | `restart_test` `resources` (`:742-783`) | The new types exist; `file_node ≤ file_node_slot`; counters do not decrease across the restart |
| T6 | New scenario `file_spill` (`SCENARIOS`, `:874-876`) | Create nodes with sendDocument by file id (`http_timeout=1`), using the ids from T1. Check `file_node_cold > 0` after a poll. Restart gracefully with cold nodes; the server must exit cleanly |
| T7 | `latency_ab.py` | `--config=off=BIN --config=stress=BIN,--tdlib-file-spill-delay-seconds=600,--tdlib-file-spill-stress`, 40 rounds. Per-configuration arguments are supported (`:425-430`). It checks only overhead, because the registries are tiny |
| T8 | `test_docker.py` | The entrypoint maps `TELEGRAM_TDLIB_FILE_SPILL_DELAY_SECONDS` to the flag (`:56-74`) |
| T9 | `verify_memory_accuracy.py offline` with stress on | Per-bot memory still adds up |
| T10 | `policy`, `policy_limits` and `memory` under jemalloc | crit_ops D21 |
| T11 | Canary shard in production | `spill_verify_failures_total == 0`; scheduler-0 lag does not regress |

## 7. Docs to update
* **td-patches/README.md:**
  * the 0003 row;
  * the 0001 row without FileManager, plus `getFileRegistryStatistics`;
  * the paragraph on behaviour (0003 changes behaviour only when `xfile_spill_delay` is set);
  * the revert step (with or without new files);
  * the 0003 rebase steps: FileNode fields versus the codec, `static_assert(sizeof(FileNode) == 464)`, run `file-spill-test`;
  * "after pulling changed patches, revert td and run CMake again".
* **README.md:98-131:** a bullet in "Changes of this fork" and three option rows.
* **RESTARTS.md:**
  * `:10-25`: the file nodes row (spilled after idle time, never deleted);
  * `:62-90`: options, and how to choose T against restarts;
  * `:127-138`: limitations on glibc RSS and jemalloc;
  * `:140-160`: tests.
* **METRICS.md:**
  * `:104-120`: types and the meaning of `file_node`;
  * the new families;
  * `:29-36`: how TDLib counters are accumulated;
  * `:199-214`: the cold store is charged to `tdlib`.
* **VERIFICATION.md:**
  * the claims table at `:11-22`;
  * the restart scenario table at `:31-47`;
  * a new section after `:323-380` for T1, T2 and T7.
* **docs/architecture/README.md:**
  * `:101-105`: scheduler 0 runs the sweeps, scheduler 2 destroys cold stores;
  * `:530`: patches.
* **docs/architecture/08-fork-infra.md:**
  * `:35`: 0001 now has 14 friend classes in 18 files; add 0003;
  * `:325-336`: 1.8.71 notes, including E3;
  * `:401-403`: the outbound call `getFileRegistryStatistics`;
  * `:512-522`: the rebase recipe.
* **docs/architecture/04-client-core.md:478-484:** `getFileRegistryStatistics` and the final poll before close.
* **Dockerfile:19-20** and README Docker section: only if jemalloc is adopted.

## 8. Risks and unknowns
* **Patches 0001 and 0003 depend on each other at compile time,** so they must be rebased together. 0003 applies strictly to 1.8.71 (E3); 0001 already needs manual work there (08-fork-infra.md:325-336).
* **Persistent x options:** a server that does not reset them would leave spilling on.
* **The current offline tests cannot build large idle registries.** Correctness rests on T1, verify-on-spill and a canary.
* **glibc does not return freed memory, the image has no jemalloc, and jemalloc's decay can make memory restarts overshoot.**
* **T may be longer than the restart cadence,** which gives zero benefit.
* **The budget numbers are estimates** until T2 runs. Harm depends on how long one event blocks, not on the share.
* **Every TL change rebuilds almost all of tdcore,** so the TL types should be designed once.
* **The FileNode codec must follow upstream field changes.** The static_assert catches size changes only, not changes of meaning.
* **Dashboards shift** when `file_node` changes meaning.
* **The flags apply to the whole process,** so there is no per-bot canary.
* **HeapSampler pitfalls:** over-aligned allocations and actors with `need_context=false` (§4.2).
* **The local baselines are contaminated:** `src-pr3` and `build-pr3` contain the server draft, so anyone using them as master gets the draft.

Not measured or not verified:
* production T, R(T), cold share and file_reference length;
* the change in teardown time;
* the jemalloc restart interplay;
* `latency_ab` and heap-sampler-test on the draft;
* Stage-3 code, which does not exist yet; its per-tick numbers are estimates.
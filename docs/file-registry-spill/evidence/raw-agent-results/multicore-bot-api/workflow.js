export const meta = {
  name: 'multicore-bot-api',
  description: 'Evaluate multi-core architectures for telegram-bot-api (process sharding with --filter + router, in-process TDLib thread groups) and whether disk spill becomes viable',
  phases: [
    { title: 'Research', detail: 'baseline saturation, multi-process + router, in-process thread groups, disk spill under isolation' },
    { title: 'Design', detail: 'compare options, recommend, staged plan, interaction with the FileNode spill work' },
    { title: 'Critique', detail: 'correctness/operations and performance claims' },
  ],
}

const S = '$SCRATCH'
const R = '/home/user/telegram-bot-api'

const CONTEXT = `
CONTEXT (shared by all agents of this workflow)

Project: a fork of telegram-bot-api (Telegram Bot API server, C++, built on TDLib). Repository: ${R} (branch
claude/tender-ride-pnu1zf, equal to master). DO NOT modify, commit or push anything in ${R}. For any code change, copy
the needed sources into your own evidence directory under ${S}/arch/<your label>/ and build there.

Architecture documentation written earlier for this fork (accurate, with code references): ${R}/docs/architecture/README.md
(section "Threads and schedulers" is the thread map) and ${R}/docs/architecture/01-08*.md (08-fork-infra.md covers the
fork's own subsystems: HeapSampler, CpuSampler, metrics, graceful TDLib restarts, Watchdog). Fork docs: ${R}/README.md,
${R}/RESTARTS.md, ${R}/METRICS.md, ${R}/VERIFICATION.md. TDLib sources (the exact patched version the fork builds):
${S}/src-pr3/td (td/telegram, tdactor, tdnet, tdutils, mtproto ...). Server sources of the same tree: ${S}/src-pr3/telegram-bot-api.

Builds (Release, current master): ${S}/build-pr3 (ninja tree; binaries telegram-bot-api, restart-test-fake-auth,
restart-test-fake-updates, heap-sampler-test, container-test; static TDLib libs under td/; compile_commands.json).
${S}/exp/build_variants.sh shows how to recompile a few server translation units with the compile_commands flags and
relink a variant binary against the build-pr3 static libraries in a minute instead of a full rebuild (gen_compile.py is next
to it). Rebuilding TDLib objects is also possible with the same flags.

Test harness: ${R}/test/testlib.py (Server context manager, prepare_work_dir(build_dir, work, bots) which creates
OFFLINE bots with restart-test-fake-auth: TDLib starts and answers requests from local state without Telegram, e.g.
getChatMember/getFile answered by TDLib, getMe/getWebhookInfo answered by the Bot API layer; testlib.BOTS has 2 bots,
more can be made with other ids/tokens - find out how fake-auth works), ${R}/test/verify/latency_ab.py (paired A/B
latency/stall/CPU comparison of server binaries or options; read its docstring), ${R}/test/run_all.sh (all tests).
Stall injector: ${S}/spill/latency/bench/stall.c / stall.so (LD_PRELOAD; blocks the MAIN thread = scheduler 0 by
STALL_MODE=sleep|pread, STALL_US, STALL_RATE, STALL_BURST; wrappers in ${S}/spill/latency/wrappers/).

Established facts (verified in code earlier; re-check what you rely on):
 * All TDLib instances (td::ClientActor -> Td) run on scheduler 0 = the main thread: Client.cpp:8979-8980
   create_actor_on_scheduler<td::ClientActor>("TdClientActor", 0, ...).
 * TDLib derives each instance's database / GC / slow-net schedulers as min(own scheduler + 1/2/3, sched_count - 1)
   (td/telegram/Global.cpp:30-34). The server's fixed scheduler ids are in telegram-bot-api/ClientParameters.h
   (SharedData::get_*_scheduler_id, get_thread_count() = 12). Scheduler 4 runs ClientManager, ALL Client actors,
   WebhookActors, BotStatActors, the HTTP servers and connections, and owns single-threaded shared structures
   (SharedData::tqueue_, webhook_db_, query_list_, event_buffer_, BotMetrics, the CPU context map).
 * TDLib's own multi-client API (td/telegram/Client.cpp:429-453, MultiImplPool) spreads Td instances over
   clamp(hardware_concurrency, 8, 20) * 5 / 4 MultiImpl groups, each with its own ConcurrentScheduler: evidence that
   Td instances on different threads are a supported TDLib configuration.
 * The server already has "--filter <remainder>/<modulo>" (telegram-bot-api.cpp:254-266): only bots with
   bot_user_id % modulo == remainder are served; other tokens get 421 "Misdirected Request: forbidden token specified"
   (ClientManager.cpp:87-89); webhooks restored from webhooks_db.binlog are filtered too (ClientManager.cpp:749).
 * Previous evaluation (spilling cold TDLib FileNodes): every FileNode restore is synchronous on the Td's thread; one
   request can need 240-400 restores (getStickerSet, getCustomEmojiStickers). Latency gate of the fork: p99 +0.5 ms,
   p99.9 +1 ms. Measured with the stall injector on the real server: 1 ms x 10/s passes; 10 ms x 1/s and 2 ms x 20/s
   fail; 400-read bursts (cold sticker set, NVMe-like) fail (p99.9 +29 ms). Disk tails under writes p99.99 33 ms; one
   synchronous read stalled >= 1.7 s on this VM. Compact cold records in RAM: ~35 B/record, restore ~1 us, so a disk
   tier would only save ~22 MiB per 665k cold records. A read error is fatal (CHECK in FileNodePtr::get). Evidence:
   ${S}/spill/ (results/design.md is the spill design, results/crit_*.md its critiques, latency/, io/ raw data).

Machine: 4 vCPU Firecracker VM, 15 GiB RAM, virtio disk (probably host-cached, so absolute disk latencies are
optimistic). Other agents of this workflow run at the same time on the same 4 vCPUs.
BENCH LOCK RULE (mandatory): run EVERY CPU-heavy build and EVERY measurement (load tests, latency runs, timing
benchmarks) under the shared lock:  flock -w 7200 ${S}/arch/bench.lock <command>
Keep each locked section under 15 minutes and never hold the lock while reading code or thinking. Code reading, small
greps and quick functional checks don't need it. Say in your report which numbers were measured under the lock.
Clean up: stop every server you start, free ports with testlib.free_port(), delete multi-GiB scratch files when done.

The subagent harness refuses report files (REPORT.md etc.). Write scripts and raw outputs into your evidence directory
${S}/arch/<your label>/, and return the full report in the returned structured fields. Cite code as path:line, mark
estimates "(est.)", give the exact command for every measured number. Write in English, in plain short sentences.
`

const RESEARCH_SCHEMA = {
  type: 'object',
  properties: {
    full_report: { type: 'string', description: 'complete markdown report with evidence and commands' },
    key_findings: { type: 'array', items: { type: 'string' } },
    numbers: { type: 'array', items: { type: 'object', properties: { what: { type: 'string' }, value: { type: 'string' }, how: { type: 'string' } }, required: ['what', 'value', 'how'] } },
    risks_or_objections: { type: 'array', items: { type: 'string' } },
    recommendations: { type: 'array', items: { type: 'string' } },
  },
  required: ['full_report', 'key_findings', 'numbers', 'risks_or_objections', 'recommendations'],
}

const RESEARCH = [
  {
    key: 'baseline',
    prompt: `${CONTEXT}
YOUR LABEL: baseline. Evidence directory: ${S}/arch/baseline/

QUESTION: How far does ONE server process scale today, and which thread saturates first?

Do:
1. Find how to create many offline bots (e.g. 8, 16, 32 with distinct ids) with restart-test-fake-auth and testlib.
2. Write a load generator (Python asyncio/threads or a small C++/wrk-style tool; it must not be the bottleneck - check
   its own CPU) that drives a fixed request rate spread over all bots with keep-alive connections. Method mixes:
   (a) Bot-API-only (getMe), (b) TDLib-bound offline (getChatMember, getFile, getChat, anything that TDLib answers
   locally), (c) getUpdates returning many pending updates (restart-test-fake-updates can pre-fill updates; this
   stresses JSON serialization on scheduler 4), (d) a realistic mix.
3. Under the bench lock, step the rate up until throughput stops growing or latency explodes. Read per-thread CPU from
   /proc/<pid>/task/*/stat (map thread names to schedulers) and/or the fork's /metrics (tgbotapi_thread_cpu_seconds_total,
   tgbotapi_scheduler_lag_seconds). Report for each mix: max sustainable requests/s, which scheduler is at ~100% of one
   core at that point, CPU microseconds per request per scheduler (0 = TDLib, 4 = Client/HTTP/JSON, others), p50/p99.
   With 4 vCPUs, pin the server and the load generator to disjoint cores (taskset) and state the pinning; per-thread
   saturation (one thread at 100% of a core) is what transfers to a big production machine.
4. Explain the limit structurally: per request, which work is on scheduler 0 vs 4 vs others (cite code). Estimate the
   ceiling of one process on a many-core machine (est.) and how many cores one process can use at most.
5. Note what the offline setup cannot reproduce (real MTProto traffic, network waits, updates from Telegram) and how
   production can measure the same thing with existing metrics.`,
  },
  {
    key: 'multiprocess',
    prompt: `${CONTEXT}
YOUR LABEL: multiprocess. Evidence directory: ${S}/arch/multiprocess/

QUESTION: Running K server processes, each with --filter <r>/<K>, behind a router that sends every bot to its process.
How exactly, what breaks, what does it cost, how well does it scale?

Do:
1. Code: everything that is per process (working dir, files dir, temp dir, tqueue.binlog, webhooks_db.binlog, per-bot
   TDLib dirs, HTTP port, stat port, local mode file serving under /file/bot<token>/..., logs, the fork's restart
   logic, memory limits, HeapSampler, metrics). Can K processes share one --dir? (Check file locks, binlog names, bot
   directory naming.) What happens to a bot's state (TDLib dir, pending updates in tqueue, webhook settings) when K
   changes (resharding)? Is there a safe procedure (logOut/close, moving dirs, draining)? What does a misrouted request
   get (421) and how do clients react?
2. Router: design the routing by bot id = the digits before ':' in /bot<id>:<hash>/... and /file/bot<id>:<hash>/...
   Note that nginx cannot compute id % K directly; find workable options: regex on the last decimal digit(s)
   (id % 10 = last digit, id % 5 and id % 2 follow from it; last two digits give 4, 20, 25, 50, 100), nginx njs, HAProxy
   (Lua or converters), Envoy, or a tiny custom proxy. Consider TLS termination, HTTP keep-alive, large uploads
   (multipart, temp files), long polling getUpdates timeouts, the stat/metrics ports, health checks.
3. Measure (bench lock): idle cost of one extra process (RSS, threads, idle CPU incl. the 1 kHz spin of the first 600 s
   noted in the docs), and aggregate throughput with K = 1, 2, 3 processes (each pinned to its own core if possible) on
   offline bots split by id, TDLib-bound load. Build or reuse a load generator (write your own; another agent writes one
   too, you can't share it).
4. If nginx (or haproxy) can be installed (apt-get install -y nginx is usually allowed), build and TEST a working
   config end to end: two processes with --filter 0/2 and 1/2, requests of bots with even and odd ids through nginx
   reach the right process; a direct misrouted request gets 421. Save the config and a docker-compose sketch.
5. Failure isolation: kill -9 one process: are the other shard's bots unaffected? Restart behaviour.
6. Operations: Prometheus scraping K metric endpoints, the fork's per-process memory limit flags, logs, upgrades
   (rolling restart per shard), capacity planning (bots per shard, hot bots), uneven load (one huge bot = one shard).`,
  },
  {
    key: 'multithread',
    prompt: `${CONTEXT}
YOUR LABEL: multithread. Evidence directory: ${S}/arch/multithread/

QUESTION: Can the server itself run TDLib instances on several threads (M "TDLib groups") inside one process, and what
about the second single thread, scheduler 4 (all Client actors, HTTP, JSON)? What would it take, what would it give?

Do:
1. TDLib side: how MultiImpl/MultiImplPool lay out schedulers (td/telegram/Client.cpp, MultiImpl::ADDITIONAL_THREAD_COUNT);
   Global.cpp:30-34 derivation of database/gc/slow-net schedulers; ConcurrentScheduler's extra scheduler for foreign
   threads (sched_count - 1) and the clamp. Find process-global mutable state in TDLib that Td instances on different
   threads would share (grep static non-const variables, singletons, NetQueryStats, OpenSSL init, log interface, Random,
   Time) and judge whether it is thread-safe (MultiImplPool already runs Td instances on many threads - use that as the
   reference, note anything the Bot API server does differently, e.g. a shared NetQueryStats passed in options).
2. Server side: what assumes "all Td on scheduler 0": ClientParameters.h ids, Client.cpp, ClientManager.cpp, main loop
   in telegram-bot-api.cpp (sched.get_main_guard), the fork's Watchdog (main thread), CpuSampler/thread metrics
   (scheduler labels), scheduler-lag metrics, HeapSampler attribution, graceful restarts (RESTARTS.md), malloc_trim on
   scheduler 2, docs. List each with path:line and the needed change.
3. Prototype under the bench lock: in a copy of the server sources (and TDLib only if needed), add M TDLib groups. One
   layout that needs no TDLib patch: append groups of 4 schedulers (td, db, gc, slow-net) after the existing ones and
   create each Td on its group's first scheduler so Global's +1..+3 lands on its own group; mind the extra foreign
   scheduler at the end. Assign bots to groups (by bot id or least loaded). Relink a variant binary (see
   exp/build_variants.sh). Check correctness: run test/run_all.sh with the variant if feasible (or the restart and
   latency tests at least) - report exactly what passed.
4. Measure (bench lock): throughput of TDLib-bound offline load with M = 1, 2, 3 groups and enough bots, per-thread
   CPU; and isolation: inject a stall in ONE group's Td thread (the stall injector targets the main thread; adapt it,
   e.g. a variant that blocks a named thread or the thread of a chosen scheduler) and show whether bots in other groups
   are affected.
5. Scheduler 4: list what lives there and the single-threaded shared structures; say what sharding Client actors over
   several client schedulers would require (TQueue, webhook db, query list, BotMetrics, HTTP servers, ClientManager
   routing), with an effort estimate; whether scheduler 4 or 0 saturates first (coordinate by reasoning, the baseline
   agent measures it separately).
6. Memory: glibc per-thread arenas (more threads -> more arenas -> fragmentation/RSS), effect on malloc_trim and on
   the fork's memory accounting; jemalloc as an option.
7. Effort and upstream-merge risk of each change (lines, files, td-patch or server-only).`,
  },
  {
    key: 'disk',
    prompt: `${CONTEXT}
YOUR LABEL: disk. Evidence directory: ${S}/arch/disk/

QUESTION: If each bot (or a small group of bots) gets its own TDLib thread or its own process, does spilling cold FileNodes
to DISK become acceptable? For which disks, with what design changes, and is it worth it?

Do:
1. Read ${S}/spill/results/design.md and the two critiques (crit_tdlib.md, crit_perf.md) and the latency/io evidence.
   The old verdict rested on "a disk read on scheduler 0 freezes every bot". Re-derive the latency budget when a stall
   only freezes the bots on the same thread/process: what latency does the stalled bot itself see, and how does that
   compare with the latency it already has (requests that go to Telegram take tens to hundreds of ms - estimate with
   sources; offline we cannot measure them)?
2. Measure (bench lock): a single-bot server (or two servers each with one bot) with the stall injector modelling
   restores from NVMe (~45-80 us), SATA SSD (~77-500 us), network disks (0.5-2 ms) and HDD (~10-12 ms), as single reads
   at several rates and as 400-read bursts. Report the stalled bot's own request latency (p50/p99/p99.9 of TDLib-bound
   and Bot-API-only requests) and, with two processes, that the other bot is unaffected. Reuse latency_ab.py or write
   a simpler harness.
3. Per architecture (status quo: all bots one thread; K processes with --filter; M thread groups; one bot per
   thread/process) and per disk type (NVMe, SATA SSD, cloud io2/gp3, HDD): is a synchronous disk tier acceptable,
   does it need async prefetch, what is the blast radius of a read error (fatal CHECK -> which bots die).
4. Payoff: the disk tier only removes the compact record bytes (~35 B/record measured on synthetic data; ~22 MiB per
   665k records). Compute for 1M / 10M / 100M files per bot what stays in RAM with and without the disk tier
   (residue per cold file ~76-78 B incl. index), and at what scale the disk tier becomes worth its risks. Also compare
   with what graceful restarts already release.
5. Give a clear decision table and the minimal safe disk-tier design under isolation (page cache accounting in cgroups,
   O_TMPFILE, FADV_RANDOM, 4 KiB blocks, batched writes off-thread, CRC, ENOSPC vs td.binlog, read error handling).`,
  },
]

phase('Research')
const research = await parallel(RESEARCH.map(r => () =>
  agent(r.prompt, { label: `research:${r.key}`, phase: 'Research', schema: RESEARCH_SCHEMA })
    .then(res => ({ key: r.key, res }))))
const got = research.filter(x => x && x.res)
log(`research done: ${got.map(x => x.key).join(', ')}; missing: ${RESEARCH.filter(r => !got.find(x => x.key === r.key)).map(r => r.key).join(', ') || 'none'}`)

const researchText = got.map(x => `===== RESEARCH: ${x.key} =====\n${x.res.full_report}\n\nKEY FINDINGS:\n- ${x.res.key_findings.join('\n- ')}\n\nRISKS:\n- ${x.res.risks_or_objections.join('\n- ')}\n\nRECOMMENDATIONS:\n- ${x.res.recommendations.join('\n- ')}`).join('\n\n')

const DESIGN_SCHEMA = {
  type: 'object',
  properties: {
    full_report: { type: 'string' },
    recommendation_summary: { type: 'array', items: { type: 'string' } },
    open_questions: { type: 'array', items: { type: 'string' } },
  },
  required: ['full_report', 'recommendation_summary', 'open_questions'],
}

phase('Design')
const design = await agent(`${CONTEXT}
YOUR LABEL: design. Evidence directory: ${S}/arch/design/

The user runs many bots in one telegram-bot-api process and considers the architecture a bad fit for many-core
machines: all TDLib instances share one thread and all Bot API logic shares another. They ask: (1) run each bot (or
groups of bots) in separate server processes behind a router, using the existing flag, or (2) change the server to
parallelize with a scheduler instead of single threads - how to approach it, what possibilities it opens, and (3)
whether writing cold FileNodes to disk becomes possible after that. They also plan to start implementing the FileNode
spill (compact cold records in RAM, stages 0-3 of ${S}/spill/results/design.md) now.

Research results (four agents, with measurements):
${researchText}

Write the design. Required content:
1. Where the limits really are today (measured): which thread saturates first for which load, the ceiling of one
   process, what part of production load the offline tests can't model.
2. Options, compared in one table on: throughput scaling, isolation (CPU stalls, crashes, memory), memory overhead,
   operational complexity (router, resharding, metrics, upgrades), code changes and upstream-merge risk, effect on the
   fork's features (graceful restarts, memory limits, HeapSampler, metrics), effect on the disk-spill question:
   A) status quo; B) K processes with --filter + router; C) M TDLib thread groups in one process (Td sharding only);
   D) C plus sharding Client actors / scheduler 4; E) one process per bot; any better variant you can justify.
3. A recommendation with a staged plan (what first, what later, what never), concrete enough to implement: router
   config, process layout, code changes with file:line, tests to add, metrics, rollout and rollback. Say how it should be
   ordered relative to the FileNode spill work (stages 0-3), and whether either changes the other's design.
4. The disk answer per architecture and disk type, with the payoff numbers, and the minimal safe disk-tier design if it
   is ever enabled.
5. Open questions that need production data, and the exact metrics/queries to get them.
Base every claim on the research numbers or code; mark estimates (est.). Don't invent measurements.`,
  { label: 'design', phase: 'Design', schema: DESIGN_SCHEMA })

const CRIT_SCHEMA = {
  type: 'object',
  properties: {
    full_report: { type: 'string' },
    defects: { type: 'array', items: { type: 'object', properties: { claim: { type: 'string' }, problem: { type: 'string' }, evidence: { type: 'string' }, fix: { type: 'string' } }, required: ['claim', 'problem', 'evidence', 'fix'] } },
    verified: { type: 'array', items: { type: 'string' } },
  },
  required: ['full_report', 'defects', 'verified'],
}

const designText = design ? design.full_report : '(design agent failed; critique the research results directly)'
const LENSES = [
  { key: 'correctness-ops', text: 'correctness and operations: TDLib/server thread-safety of the proposed changes, state of bots during resharding (TDLib dirs, tqueue, webhooks, local files), router edge cases (tokens, /file/ paths, uploads, long polling, TLS, health checks), failure modes and blast radius, fork features (graceful restarts, memory limits, metrics semantics), rollout/rollback. Try to break each claim against the code; reproduce cheaply where you can (bench lock for anything heavy).' },
  { key: 'performance', text: 'performance claims: re-check the throughput, scaling, overhead and latency numbers (do the arithmetic, look at the raw outputs in the research evidence directories under ' + S + '/arch/, re-run the cheapest decisive measurement under the bench lock), check that the load generator was not the bottleneck and that pinning on a 4 vCPU VM was handled honestly, and check the disk-spill verdicts and payoff numbers.' },
]

phase('Critique')
const critiques = await parallel(LENSES.map(l => () =>
  agent(`${CONTEXT}
YOUR LABEL: critique-${l.key}. Evidence directory: ${S}/arch/critique-${l.key}/

Critique the design below through the lens of ${l.text}
List every defect with evidence and a concrete fix, and list what you verified as correct.

===== DESIGN =====
${designText}

===== RESEARCH (for reference) =====
${researchText}`,
    { label: `critique:${l.key}`, phase: 'Critique', schema: CRIT_SCHEMA })
    .then(res => ({ key: l.key, res }))))

return {
  research: got,
  design,
  critiques: critiques.filter(Boolean),
}

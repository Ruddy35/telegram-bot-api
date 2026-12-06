export const meta = {
  name: 'spill-readiness',
  description: 'Recover the FileNode RAM-spill reports, consolidate them into one implementation spec, verify readiness against the code',
  phases: [
    { title: 'Extract', detail: '4 independent analyses: Stage 3 core, Stages 1-2 indexes, fork integration, evidence and unknowns' },
    { title: 'Synthesize', detail: 'one consolidated implementation spec with a defect register and readiness verdict' },
    { title: 'Verify', detail: '3 critics: TDLib correctness, implementability, performance/ops' },
    { title: 'Revise', detail: 'verify each defect against the code and produce the final spec' },
  ],
}

const S = '$SCRATCH'

const CONTEXT = `BACKGROUND
The user runs a fork of telegram-bot-api (repo /home/user/telegram-bot-api, branch claude/tender-ride-pnu1zf; README.md, RESTARTS.md, METRICS.md, VERIFICATION.md, td-patches/README.md and docs/architecture/ describe the fork: graceful restarts of TDLib instances, memory limits that restart bots, HeapSampler memory accounting, CPU sampling, many metrics). Many bots share one server process; all TDLib instances run on scheduler 0. TDLib's FileManager keeps every file node forever; the user's bots accumulate about 800 MB of file registry, and the user believes about 95% of it is never used again (file ids would be re-requested from Telegram after a restart anyway).
Earlier research (Dec 4) evaluated "spill cold FileNodes" and recommended: Stage 0 metrics and counter fixes; Stage 1 FileIdInfo inline plus remote map key without file_reference_; Stage 2 FpIndex fingerprint index instead of the three std::maps; Stage 3 a cold tier of compact records IN RAM (restore of about 1 us inside FileManager::get_file_node_raw); Stage 4 disk tier, later REJECTED by the multi-core architecture work. The user now asks: did the reports survive, do they contain everything needed to implement the RAM spill on top of the already modified fork without critical problems, and can it be implemented now.

SOURCES (all paths absolute; read what your task needs)
- Full source tree = current fork master + TDLib bc9c263 with td-patches 0001 and 0002 applied: ${S}/src-pr3 (TDLib sources in ${S}/src-pr3/td). Line numbers in the reports refer to this tree; FileManager is ${S}/src-pr3/td/td/telegram/files/FileManager.{h,cpp}. The repository checkout itself has no td sources.
- Release build of that tree: ${S}/build-pr3 (compile_commands.json, static libs, telegram-bot-api, restart-test-fake-auth, restart-test-fake-updates). It is being rebuilt right now; before using anything in ${S}/build-pr3, wait until ${S}/build-restore.log has a line starting with "exit" (for example: until grep -q '^exit' ${S}/build-restore.log; do sleep 10; done).
- Main design: ${S}/spill/results/design.md. Critiques of it: ${S}/spill/results/crit_tdlib.md (TDLib correctness, defects D1-D7 and others) and ${S}/spill/results/crit_perf.md (performance and operations). Research labels: ${S}/spill/results/research_{feasibility,memory,compression,io,latency}.md (structured outputs restored as Markdown).
- Multi-core architecture work that changed the spill design: ${S}/arch/results/design.md (section 3 "Changes to the spill design caused by this work", S1-S7, and section 4, the disk verdict), ${S}/arch/results/disk.md, and its critiques ${S}/arch/results/crit_ops.md and ${S}/arch/results/crit_perf.md (defect 19 is about the spill cost).
- Evidence: ${S}/spill/feasibility/proto/ (prototype.diff, spill_proto.inc, make_patched.py, driver.cpp, run_300k_final.txt: a working prototype that spilled and restored 300k nodes and merged 150k inside a real offline TDLib instance), ${S}/spill/feasibility/ (callers_outside_files.txt, churn diffs, sizes, bench), ${S}/spill/compression/ (compact.h = C1/C2 record codec, rec.h, gen.cpp, bench2.cpp, runs/), ${S}/spill/memory/ (fm_mem.cpp, runs/), ${S}/spill/design/idx_bench.cpp (FpIndex benchmark and results), ${S}/spill/latency/, ${S}/spill/io/.
- An unmerged Stage-0 draft written later (last_access_ stamping in FileNode tail padding, access epochs, idle-access counters, sampled idle and size statistics, new TL method getFileRegistryStatistics, server metrics): ${S}/s0-patchgen/p0003.diff, ${S}/s0-patchgen/p0001-new-parts.diff and ${S}/s0-patchgen/server.diff. They are diffs against the ${S}/src-pr3 baseline and are NOT applied there. sizeof(FileNode) stayed 464 B with the draft.

RULES
- Do not modify ${S}/src-pr3, ${S}/build-pr3 or /home/user/telegram-bot-api. For experiments use your own directory ${S}/spillspec/<your label>/ (copy files there; compile single files with the flags from ${S}/build-pr3/compile_commands.json and link against the ${S}/build-pr3 libraries if needed). Wrap CPU-heavy measurements in: flock -w 7200 ${S}/arch/bench.lock <command>.
- Verify claims against the code yourself and cite file:line in ${S}/src-pr3. Mark estimates "(est.)". Say what you could not verify.
- You cannot write report files; return everything in the structured output. Write in English.`

const EXTRACT_SCHEMA = {
  type: 'object',
  properties: {
    full_report: { type: 'string', description: 'complete implementation-grade analysis in Markdown' },
    code_sites: { type: 'array', items: { type: 'object', properties: { file: { type: 'string' }, line: { type: 'string' }, what: { type: 'string' } }, required: ['file', 'line', 'what'] } },
    defects: { type: 'array', description: 'every defect or risk found or inherited from the critiques, with its resolution', items: { type: 'object', properties: { id: { type: 'string' }, severity: { type: 'string', enum: ['critical', 'major', 'minor'] }, problem: { type: 'string' }, resolution: { type: 'string' }, status: { type: 'string', enum: ['resolved', 'partially-resolved', 'open'] }, evidence: { type: 'string' } }, required: ['id', 'severity', 'problem', 'resolution', 'status', 'evidence'] } },
    open_questions: { type: 'array', items: { type: 'object', properties: { question: { type: 'string' }, needs: { type: 'string', enum: ['production-data', 'experiment', 'decision', 'code-reading'] }, blocks_implementation: { type: 'boolean' }, how_to_settle: { type: 'string' } }, required: ['question', 'needs', 'blocks_implementation', 'how_to_settle'] } },
    readiness: { type: 'string', description: 'verdict for your area: can it be implemented now, and what is missing' },
  },
  required: ['full_report', 'code_sites', 'defects', 'open_questions', 'readiness'],
}

const TASKS = [
  {
    key: 'core-stage3',
    prompt: `YOUR TASK (label core-stage3): produce the implementation-grade specification of Stage 3, the cold RAM tier, and check it against the code.
Cover:
(1) Every member of class FileNode (FileManager.h) and how it is handled: stored in the record, required to be zero or empty by eligibility, or rebuilt. Check compact.h C2 (and the prototype's record in spill_proto.inc) against the current member list; a member that does not round-trip is a correctness bug. Include all location variants: web, photo with every PhotoSizeSource type, common, generate, local Full, and check what eligibility excludes (partial local, partial remote, encryption keys, active queries).
(2) The tagged file_nodes_ slot encoding and every code site that reads or writes file_nodes_ or keeps a FileNode* across calls: get_file_node_raw, FileNodePtr::operator bool, the register_remote hit path, merge, the creation sites, the destructor, hangup, tear_down and any iteration over nodes.
(3) Restore-path invariants: a restore never evicts; raw pointers inside one synchronous call stay valid.
(4) The sweep (timer, the budget per TDLib thread from arch S1, order, minimum node count, backlog), compaction (slot re-pointing, liveness), slab storage and HeapSampler attribution.
(5) Verify-on-spill: it must compare serialized forms, not operator== (defect D1).
(6) Error handling.
(7) Every defect in crit_tdlib.md and the Stage-3 items of crit_perf.md: state each, decide the resolution, and verify the resolution against the code.
(8) Whether the prototype is a usable starting point and what it lacks for production.
List remaining unknowns and anything that could cause a crash, a wrong file, a lost file_id or a memory leak.`,
  },
  {
    key: 'index-stages-1-2',
    prompt: `YOUR TASK (label index-stages-1-2): produce the implementation-grade specification of Stage 1 (FileIdInfo inline in pointer-stable chunks; remote map key without file_reference_) and Stage 2 (FpIndex replacing remote_location_to_file_id_, local_location_to_file_id_ and generate_location_to_file_id_), checked against the code.
Verify:
- every place that keeps a FileIdInfo* or a reference into file_id_info_ across a push_back;
- that the comparison of FullRemoteFileLocation (operator< and operator==) ignores file_reference_, and which fields it compares for each variant (web, photo with every PhotoSizeSource type, common), so that a fingerprint of exactly those fields gives identical map semantics;
- every call site of the three maps: insert, find, erase, iteration, operator[] creating default entries, and the register_location lambda that keeps a FileId* across merge;
- what happens on merges and node deletion, users vs bots (keep_exact_remote_location), destruction on the GC scheduler;
- collision probability and handling (exactness), and the memory and speed numbers from idx_bench.
Decide whether Stages 1-2 are required before Stage 3 or optional, and how they interact with Stage 3 (cold nodes, the FromServer bit). Resolve the related defects from crit_tdlib.md and crit_perf.md. List unknowns and risks.`,
  },
  {
    key: 'fork-integration',
    prompt: `YOUR TASK (label fork-integration): specify how the RAM spill integrates with the fork, and check each point in the code.
(1) td-patches layout: the td-patches/README.md rule that patches change different files; 0001 currently owns FileManager.h through "friend class Requests". Propose the exact split (for example a new 0003 owning td/telegram/files/FileManager.{h,cpp}) and describe how CMake applies and checks patches.
(2) Configuration: how server options reach TDLib (the setOption calls in Client.cpp around message_unload_delay, line ~9784); how TDLib stores options and how FileManager could read them (G()->get_option_integer, OptionManager); whether unknown option names are accepted for bots; when options are applied relative to the FileManager start.
(3) Metrics: the getMemoryObjectCounts flow (Client.cpp, BotMetrics), the counter bugs in 0001, accumulation of TDLib-side counters across graceful restarts (the METRICS.md promise). Review the Stage-0 draft in ${S}/s0-patchgen for bugs and say whether it can be the basis.
(4) Memory accounting: HeapSampler attribution of slab allocations; the interplay with --tdlib-restart-memory-limit-mib and --tdlib-restart-bot-memory-limit-mib (ClientManager.cpp); glibc vs jemalloc RSS return (which allocator the Dockerfile uses); malloc_trim.
(5) Multi-bot thread budget (one sweep budget per TDLib thread, thread_local), graceful restarts (RESTARTS.md) and close paths.
(6) Tests and gates to add or run: restart_test scenarios, the latency_ab.py gate (VERIFICATION.md), an offline driver with restart-test-fake-auth / fake-updates, container-test, the docker test, and a delay-0 stress option.
(7) Docs to update.
Give the exact file:line for every touch point, and list risks and unknowns.`,
  },
  {
    key: 'evidence-unknowns',
    prompt: `YOUR TASK (label evidence-unknowns): audit the evidence base and the open questions.
(1) For each number the go/no-go and the budgets depend on, find the evidence file, check that it says what the reports claim, and classify it as measured, estimated, or needing production data. Cover: 618 vs 818 B per node and the unexplained ~194 MiB in crit_perf.md; 35.2 B per C2 record; restore p50/p99; spill CPU; registry 606 -> ~72 MiB; R(T); sweep cost; jemalloc and glibc RSS behaviour.
(2) Check that the prototype (${S}/spill/feasibility/proto) targets the same TDLib version as ${S}/src-pr3 (bc9c263), and whether prototype.diff still applies to the current ${S}/src-pr3/td/td/telegram/files/FileManager.cpp (patch --dry-run on a copy). If feasible within about 30 minutes, rebuild and rerun the 300k driver on a copy to confirm it still reports 0 mismatches. Use the bench lock and do not touch ${S}/build-pr3; copy what you need.
(3) Say which open questions block implementation and which only block tuning or rollout, and what production data (exact metrics or queries) or experiments would settle each.
(4) List the minimal set of evidence files worth preserving permanently (small sources, diffs and result tables, not GB-sized data), with their sizes.
(5) Report anything in the reports that the code or other reports contradict.`,
  },
]

phase('Extract')
const extracts = await parallel(TASKS.map(t => () =>
  agent(`${CONTEXT}\n\n${t.prompt}`, { label: t.key, phase: 'Extract', schema: EXTRACT_SCHEMA })
    .then(r => (r ? { key: t.key, ...r } : null))))
const ok = extracts.filter(Boolean)
log(`extract: ${ok.length}/${TASKS.length} analyses returned`)

const extractText = ok.map(e => `===== ANALYSIS ${e.key} =====\n${e.full_report}\n\n--- defects (${e.key}) ---\n${JSON.stringify(e.defects, null, 1)}\n\n--- open questions (${e.key}) ---\n${JSON.stringify(e.open_questions, null, 1)}\n\n--- readiness (${e.key}) ---\n${e.readiness}`).join('\n\n')

const SPEC_SCHEMA = {
  type: 'object',
  properties: {
    spec_markdown: { type: 'string' },
    readiness: { type: 'array', items: { type: 'object', properties: { stage: { type: 'string' }, verdict: { type: 'string', enum: ['ready', 'ready-with-caveats', 'blocked'] }, reason: { type: 'string' } }, required: ['stage', 'verdict', 'reason'] } },
    blocking_issues: { type: 'array', items: { type: 'string' } },
  },
  required: ['spec_markdown', 'readiness', 'blocking_issues'],
}

phase('Synthesize')
const spec = await agent(`${CONTEXT}

YOUR TASK (label synthesis): write ONE consolidated, self-contained implementation specification for the FileNode RAM spill (Stages 0-3; the disk tier is rejected and only summarized), based on the four independent analyses below, the original reports and the code. An engineer, or an agent in a later session that has only the repository and this document, must be able to implement it on top of the fork without critical problems. Where the analyses disagree, check the code and decide. Do not copy absolute scratchpad paths as if they were permanent: the evidence will be preserved in the repository under docs/file-registry-spill/evidence/ (the analyses list which files); refer to files there by name.

Required structure (Markdown):
1. Summary: the goal, the result in numbers (measured vs estimated), what is decided, and the readiness verdict.
2. Background: where the memory goes (measured table), why RAM and not disk (short; cite the arch verdict), and what stays unknown until production data exists.
3. Architecture overview.
4. Stage 0, metrics and counter fixes: the final specification, including what to keep or fix from the unmerged Stage-0 draft.
5. Stage 1 and 6. Stage 2: specification, code sites, tests; whether they are required before Stage 3.
7. Stage 3, the cold RAM tier, in full detail: data structures, the slot encoding, the record format (C2: fields, a field-by-field table for FileNode), eligibility, the sweep and budget per thread, compaction, the restore path, merge interactions, verify-on-spill, error handling, every touched code site with file:line (td bc9c263 + patches), and the invariants.
8. Fork integration: patch layout, configuration options and their plumbing, metrics and their accumulation across restarts, HeapSampler and memory limits, allocator and RSS, graceful restarts, multi-bot threads.
9. Tests and acceptance gates per stage (exact commands where known).
10. Rollout plan, canary and rollback.
11. Defect register: every defect from the original critiques and the four analyses, with id, severity, resolution and status.
12. Open questions: blocking vs non-blocking, and how to settle each.
13. Readiness verdict per stage, and the order of work.
14. Evidence index: the files to keep and what each proves.
Be precise and complete; length is not limited.

${extractText}`, { label: 'synthesis', phase: 'Synthesize', schema: SPEC_SCHEMA })

if (!spec) { return { extracts: ok, spec: null } }

const CRIT_SCHEMA = {
  type: 'object',
  properties: {
    defects: { type: 'array', items: { type: 'object', properties: { severity: { type: 'string', enum: ['critical', 'major', 'minor'] }, section: { type: 'string' }, claim: { type: 'string' }, problem: { type: 'string' }, evidence: { type: 'string' }, fix: { type: 'string' } }, required: ['severity', 'section', 'claim', 'problem', 'evidence', 'fix'] } },
    verified: { type: 'array', items: { type: 'string' } },
    verdict: { type: 'string' },
  },
  required: ['defects', 'verified', 'verdict'],
}

const LENSES = [
  { key: 'critic-tdlib-correctness', lens: 'TDLib correctness: find anything in the specification that would crash the process, return a wrong file or location, lose or change a file_id, corrupt merges, break uploads, downloads, generation, file reference repair, or leak memory. Trace the real code paths in FileManager.cpp and its callers (for example FileView, get_file_object, merge, register_*, delete_file_reference, on_file_reference changes, upload and download callbacks, hangup and close). Check every listed code site and look for unlisted ones.' },
  { key: 'critic-implementability', lens: 'Implementability and completeness: could an engineer implement every stage from this document alone, without critical problems? Find missing details, ambiguous rules, wrong or stale file:line references, unspecified data formats, missing tests or gates, steps that would not build or apply as patches (td-patches rules, CMake checks), and contradictions between sections.' },
  { key: 'critic-performance-ops', lens: 'Performance and operations in the fork: latency on scheduler 0 shared by all bots, the sweep budget per thread, CPU and memory overheads, RSS on glibc vs jemalloc, HeapSampler attribution and memory-limit restarts, graceful restarts, metrics semantics across restarts, configuration defaults, rollout and rollback safety.' },
]

phase('Verify')
const critiques = await parallel(LENSES.map(l => () =>
  agent(`${CONTEXT}

YOUR TASK (label ${l.key}): adversarially review the consolidated implementation specification below. Lens: ${l.lens}
Verify each claim you challenge against the code and the evidence. Report only real problems, ranked by severity: critical (would cause a crash, wrong data, a lost file_id, a leak, an unbuildable patch, or blocks implementation), major (a significant gap or a wrong rule an implementer would likely follow), minor. For each, give the exact fix. Also list the important claims you checked and found correct.

===== SPECIFICATION =====
${spec.spec_markdown}

===== READINESS AS CLAIMED =====
${JSON.stringify(spec.readiness, null, 1)}
Blocking issues as claimed: ${JSON.stringify(spec.blocking_issues)}`, { label: l.key, phase: 'Verify', schema: CRIT_SCHEMA })
    .then(r => (r ? { key: l.key, ...r } : null))))
const crits = critiques.filter(Boolean)
const counts = crits.map(c => `${c.key}: ${c.defects.filter(d => d.severity === 'critical').length} critical, ${c.defects.filter(d => d.severity === 'major').length} major, ${c.defects.filter(d => d.severity === 'minor').length} minor`)
log(`verify: ${counts.join('; ')}`)

const FINAL_SCHEMA = {
  type: 'object',
  properties: {
    spec_markdown: { type: 'string' },
    changelog: { type: 'array', items: { type: 'object', properties: { defect: { type: 'string' }, decision: { type: 'string', enum: ['fixed', 'rejected-after-verification', 'recorded-as-open'] }, note: { type: 'string' } }, required: ['defect', 'decision', 'note'] } },
    readiness: { type: 'array', items: { type: 'object', properties: { stage: { type: 'string' }, verdict: { type: 'string', enum: ['ready', 'ready-with-caveats', 'blocked'] }, reason: { type: 'string' } }, required: ['stage', 'verdict', 'reason'] } },
    blocking_issues: { type: 'array', items: { type: 'string' } },
    summary: { type: 'string', description: 'a short plain-language summary of the final verdict for the user' },
  },
  required: ['spec_markdown', 'changelog', 'readiness', 'blocking_issues', 'summary'],
}

phase('Revise')
const final = await agent(`${CONTEXT}

YOUR TASK (label revise): produce the final version of the consolidated implementation specification. Three critics reviewed it; their defects are below. For EVERY defect: verify it against the code and the evidence yourself; if it is real, fix the specification; if it is wrong, reject it with the reason; if it cannot be settled now, record it in the open questions. Keep the structure and everything that was correct; return the COMPLETE revised document (not a diff), the changelog with one entry per defect, the final readiness verdict per stage and the blocking issues.

===== SPECIFICATION =====
${spec.spec_markdown}

===== DEFECTS FROM THE CRITICS =====
${crits.map(c => `--- ${c.key} (verdict: ${c.verdict}) ---\n${JSON.stringify(c.defects, null, 1)}\nChecked and correct: ${JSON.stringify(c.verified)}`).join('\n\n')}`, { label: 'revise', phase: 'Revise', schema: FINAL_SCHEMA })

return { extracts: ok, spec, critiques: crits, final }

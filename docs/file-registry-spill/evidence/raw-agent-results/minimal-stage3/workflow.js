export const meta = {
  name: 'minimal-stage3',
  description: 'Estimate savings of the FileNode RAM spill without index compression and design the minimal safe implementation',
  phases: [
    { title: 'Measure and design', detail: 'measured Stage-3-only savings; two minimal designs with scratch codec prototypes' },
    { title: 'Synthesize', detail: 'one recommendation with savings table and line counts' },
    { title: 'Verify', detail: 'TDLib-correctness and numbers/effort critics' },
    { title: 'Revise', detail: 'fix every confirmed finding' },
  ],
}

const S = '$SCRATCH'
const SPEC = '/home/user/telegram-bot-api/docs/file-registry-spill/README.md'
const EV = '/home/user/telegram-bot-api/docs/file-registry-spill/evidence'

const CONTEXT = `
## Context (read carefully)
The fork (telegram-bot-api with TDLib bc9c263 plus td-patches 0001 and 0002) keeps every TDLib FileNode in RAM forever. On the reference workload (700,056 live nodes) the file registry is 606 MiB; production reports about 800 MiB. A consolidated implementation specification exists: ${SPEC} (read §1.3, §1.4, §2, §3, §5.4, §6.7, §7 entirely, §8, §9, §11 defect register, §13). Its evidence is under ${EV} (index: spec §14). The spec plans Stage 0 (metrics) -> 1a (inline FileIdInfo) -> 2 (FpIndex: compress the location->FileId indexes) -> 3 (cold RAM tier: idle nodes become compact records, codec "C2+" in 4 KiB slotted blocks with compaction, verify-on-spill oracle, per-thread budget, ~900-1,250 production lines + ~1,250 lines of tests/drivers + ~150 server lines).

THE USER NOW WANTS: implement the data compression (Stage 3, cold RAM tier) right away, WITHOUT index compression (no Stage 2), and asks two questions:
 (Q1) Without index compression, what savings can be expected?
 (Q2) What is the minimal code that achieves it (without critical problems: no data loss, no crashes, no process-wide stalls)?
Nothing is to be implemented in the repository. This is analysis plus scratch experiments only.

## Trees and tools
* Code to read (baseline = td bc9c263 + 0001 + 0002, server = repo state): ${S}/src-pr3 (TDLib under ${S}/src-pr3/td, server under ${S}/src-pr3/telegram-bot-api). READ-ONLY.
* Built static libraries of that tree: ${S}/build-pr3 (libtdcore.a etc.). READ-ONLY. Compile flags for harnesses: \`source ${S}/spill/memory/flags.sh\` gives $CXXFLAGS and $LIBS (see how ${S}/spillspec/core-stage3/rt.cpp and ${S}/spillspec/evidence-unknowns/proto/build_and_run.sh build). Replacing one object in a COPY of libtdcore.a is the proven way to link a modified FileManager.cpp (build_and_run.sh).
* Existing harnesses you may copy: memory model ${S}/spill/memory/fm_mem.cpp (real FileNode objects, measured registry breakdown, runs/default.txt); compression ${S}/spill/compression/ (gen.cpp synthetic records, rec.h, compact.h C1/C2 codec, tdser.cpp TDLib TL size, bench2.cpp, runs/*.md; regenerate .bin data with gen if missing); real-FileNode round-trip harness ${S}/spillspec/core-stage3/rt.cpp (+ proto_record.inc, bench_verify.inc; 22 crafted nodes incl. the C2 loss cases, rt_out.txt); feasibility prototype ${S}/spill/feasibility/proto/ (prototype.diff, spill_proto.inc = TL record of a whole node, driver.cpp = 300k-file offline Td driver with merges).
* Measured record sizes already known (research_compression.md in ${EV}/reports/spill/): TDLib TL of a node 155.3 B/rec; "varints and flags only" 95.2 B; C1 standalone compact 56.3 B (79.7 without its canonical remote_name trick, which the spec rejects in v1, D-17); C2 in 4 KiB blocks 35.2 B (63.4 if spill order is shuffled); spec estimates C2+ 37-49 B. glibc chunk size for a malloc(n) is max(32, (n+8+15) & ~15).
* Rules: write files ONLY under ${S}/minspill/<your-label>/ (create it). Never modify ${'/home/user/telegram-bot-api'}, src-pr3, build-pr3 or other existing scratch directories (copy what you need). Timing runs: \`flock ${S}/arch/bench.lock taskset -c 2 <cmd>\`. \`#define private public\` is allowed in scratch harnesses only (to emulate FileManager's friend access to FileNode); never propose it for production. Do not rebuild all of TDLib; compile only the files you need. Keep large data out (delete generated .bin files over 50 MB when done). Mark every number as measured (name the file) or (est.).
* Return your full report in the structured output (subagents cannot write report files outside the scratch dir; code and run logs go to your scratch dir).
`

const REPORT = {
  type: 'object',
  properties: {
    report: { type: 'string', description: 'full markdown report, English, with evidence paths' },
    key_numbers: { type: 'array', items: { type: 'object', properties: { what: { type: 'string' }, value: { type: 'string' }, kind: { type: 'string', description: 'measured (file) or est.' } }, required: ['what', 'value', 'kind'] } },
    open_issues: { type: 'array', items: { type: 'string' } },
    verdict: { type: 'string', description: 'one paragraph' },
  },
  required: ['report', 'key_numbers', 'open_issues', 'verdict'],
}

const TASKS = [
  {
    key: 'savings-measured',
    prompt: `${CONTEXT}
## Your task (label savings-measured): answer Q1 with measurements.
1. Build a copy of fm_mem.cpp (or a new harness reusing its node construction) that reproduces the reference workload (fm_mem --download=0.30 --upload=0.05, 700,056 live nodes; check your baseline against runs/default.txt) and then EMULATES Stage 3 alone (no Stage 1a, no Stage 2): for cold shares 80%, 90%, 95% (choose cold nodes by the spec's eligibility rules as far as the synthetic population allows; report the ineligible share), free each cold node object and its owned heap (strings, file_ids_ vector) and keep a per-node record allocation instead. Record variants: (a) one malloc per record of the measured sizes 155 B (TL), 95 B (varints+flags), 56/80 B (C1 with/without canonical name), 43 B (C2+ midpoint) -- use realistic per-node size DISTRIBUTIONS if you can derive them from the node content (e.g. actually serialize each node with td::serialize of its locations, or apply a size model per node kind) rather than a constant; (b) 4 KiB blocks packed contiguously (no per-record malloc) at 35-49 B/rec. Keep the slot vector (8 B per slot), FileIdInfo and all three location maps resident. Measure heap in use (mallinfo2 or the harness's method) and RSS after the emulation, with glibc, and note what malloc_trim does. Also measure the transient peak while records are allocated before nodes are freed in batches.
2. Produce the savings tables: registry MiB and saving MiB/% for each variant and cold share; the per-cold-file residual (what stays: slot, FileIdInfo, remote/local/generate map entries incl. file_reference key copies, record + malloc overhead); with and without Stage 1a (-21.9 MiB measured; note that 1a is the FileId table, not a location index, and costs ~? lines -- check spec §5 and the draft ${S}/spillspec/index-stages-1-2/stages-1-2.diff for its size). Compare with the full plan (1a+2+3 ≈ 72-110 MiB) and the spec's Stage-3-alone estimate (≈236 MiB) -- confirm or correct it.
3. Scale to production (800 MiB, unknown 194 MiB, spec §2.2 and crit_perf §1.3 scenarios in ${EV}/reports/spill/crit_perf.md): give the range of expected registry after Stage 3 alone and what decides it.
4. RSS realisation on glibc vs jemalloc (spec §8.5, evidence memory/runs, critique-measurements/je_*.txt, decay_out.txt): will the process RSS actually drop, or only stop growing, and what is needed (malloc_trim cost: trimlock 137-380 ms stalls) -- be concrete.
Return the tables in the report.`,
  },
  {
    key: 'design-tl-minimal',
    prompt: `${CONTEXT}
## Your task (label design-tl-minimal): design the SMALLEST SAFE Stage 3 and prove its codec in scratch.
Design angle: minimal code, reuse TDLib's own serializers. Candidate: the record IS an exact per-member dump ("record = oracle string"): each eligible FileNode member serialized with TDLib's own store() of its public forms (FullRemoteFileLocation/FullLocalFileLocation/FullGenerateFileLocation via td::serialize or log_event helpers, plus explicit fields: size, expected_size, remote_name, url, owner_dialog_id, ordered file_ids_ with the main id, the flags and download state, full_source, is_full_alive, main_file_id_priority_, last_successful_force_reupload_time_, last_access_). Stored as one malloc'ed buffer per cold node whose pointer lives in a tagged slot (bit0 = 1) replacing unique_ptr<FileNode> in file_nodes_. No blocks, no compaction, no cross-record deltas. Verify-on-spill = decode into a temporary FileNode, re-dump it, compare bytes with the record (explain precisely why this is a sound losslessness check when the dump is exact and why idempotence of a lossy encoder is not a hole here -- or show that it is), plus decoded-node-id/status/length checks.
Must resolve against the code (cite file:line in src-pr3):
* the "#" invalid file-reference marker that FullRemoteFileLocation::parse clears (FileLocation.hpp ~215) and the photo/document constructors' check_file_reference (FileLocation.h ~244): can restore re-create "#" through a public API (e.g. delete_file_reference), or must such nodes be ineligible? Which is less code?
* photo-source crash paths (PhotoSizeSource::get_file_type UNREACHABLE for Legacy/FullLegacy; store(Legacy) UNREACHABLE; parse rejects Legacy/StickerSetThumbnail; FileType class checks) -- what does TDLib's own TL path do for each, and what minimal eligibility rule avoids every crash;
* every FileNode member (FM.h:141-198) -> stored / required-default (eligibility) / rebuilt; private members of FullRemoteFileLocation and FileEncryptionKey are not accessible to FileManager -- confirm the public forms suffice;
* the single restore point (get_file_node_raw / FileNodePtr::get_unsafe), raw pointer lifetime, eviction only from timeout_expired, merge/try_forget/close paths, ~FileManager and destroy_on_scheduler with per-record buffers (slot destructor frees the record), HeapSampler accounting, multi-bot per-thread budget (all bots share scheduler 0), the bot gate (!file_db_ && !keep_exact_remote_location), last_access_ epoch stamp (Stage-0 draft ${EV}/stage0-draft/p0003.diff), FromServer handling (spec's cold-slot hit path: needed or droppable by restoring instead?), options (one server flag -> setOption, reset on every start), minimal metrics (can cold counts ride on 0001's existing object-count statistics without a td_api.tl change? check Requests.cpp around 3000 and the server's tdlib_objects metric).
Scratch proof (under ${S}/minspill/design-tl-minimal/): implement the codec + verify as standalone code against real td::FileNode (copy rt.cpp's harness approach), round-trip all 22 crafted nodes of rt.cpp plus typical bot nodes; report which pass, which are made ineligible, record size per case, and the size distribution on a population resembling the reference workload (reuse fm_mem/rt node builders; or serialize gen.cpp records the way tdser.cpp does), plus encode, decode+construct and verify times (bench lock). Count the lines of your codec+verify code.
Output: component list with line estimates (FM.h, FM.cpp, server, tests), what the full spec has that you drop and why it is safe to drop (map to spec §11 defect ids that become N/A), what you must keep, risks, and expected record size -> memory (per-record malloc overhead included).`,
  },
  {
    key: 'design-compact-minimal',
    prompt: `${CONTEXT}
## Your task (label design-compact-minimal): design the minimal Stage 3 that still compresses well, and cost the alternatives.
Design angle: keep most of the compression with the least code. Evaluate three codec/storage options on the same minimal skeleton (tagged slot, restore only in get_file_node_raw, eviction only in timeout_expired, per-thread budget, eligibility, verify-on-spill with an exact oracle, slot destructor frees the record, bot gate):
 (1) standalone compact record per node (C1-like: varints, flags, small set of remote kinds for common/thumbnail/dialog-photo/photo-other sources, TL fallback kind for the rest, no cross-record references, no canonical remote_name) in one malloc'ed buffer per node -- no blocks, no compaction;
 (2) the same standalone records packed into append-only 4 KiB (or larger) arenas with a 4-byte locator, dead bytes reclaimed only by a simple whole-arena rewrite, or never (quantify the waste if never: restores of cold nodes leave holes; bound it with the restore rate model from the spec);
 (3) the spec's full C2+ in slotted blocks with compaction, but with every non-essential item removed (no stress mode beyond a test hook, no census, no FromServer fast path if not needed, minimal metrics): what is its minimum line count?
For each: record size on real node content (measure: write the standalone codec of option 1 in scratch under ${S}/minspill/design-compact-minimal/, derived from ${S}/spill/compression/compact.h and the C2+ grammar of spec §7.5 minus cross-record refs; round-trip the 22 crafted nodes of ${S}/spillspec/core-stage3/rt.cpp on real td::FileNode and the synthetic population of gen.cpp; report B/rec mean and distribution, malloc chunk overhead, encode/decode times under the bench lock), memory for 665k cold records, restore latency, code lines (count your scratch codec lines; estimate the rest per component with reasons), and risk (crash paths of spec §1.2: '#', PhotoSizeSource UNREACHABLEs, FileType class CHECKs, private members -> how option 1 avoids each).
Also check in the code whether per-record malloc interacts badly with anything: HeapSampler (telegram-bot-api/HeapSampler.cpp) accounting and memory-limit restarts, glibc fragmentation when freeing 480-B nodes and allocating 48-112-B records (measure with a quick harness if feasible), destroy_on_scheduler at close.
Output: a comparison table (bytes/rec, MiB for 665k cold, restore µs, production lines, test lines, risk), the minimal skeleton's component list with line estimates, and your recommendation.`,
  },
]

phase('Measure and design')
const analyses = (await parallel(TASKS.map(t => () =>
  agent(t.prompt, { label: t.key, phase: 'Measure and design', schema: REPORT }).then(r => r ? { key: t.key, ...r } : null)
))).filter(Boolean)
log(`analyses returned: ${analyses.map(a => a.key).join(', ')}`)

const pack = analyses.map(a => `### Analysis ${a.key}\nVerdict: ${a.verdict}\n\nKey numbers:\n${a.key_numbers.map(n => `* ${n.what}: ${n.value} (${n.kind})`).join('\n')}\n\nOpen issues:\n${a.open_issues.map(x => '* ' + x).join('\n')}\n\nFull report:\n${a.report}`).join('\n\n---\n\n')

const FINAL = {
  type: 'object',
  properties: {
    doc_markdown: { type: 'string', description: 'complete English document: "Stage 3 without index compression: savings and minimal implementation" with savings tables, recommended minimal design (components, code sites, line counts), what is dropped vs the full spec and why safe, what must be kept, tests, rollout, risks, open questions, evidence paths' },
    savings_rows: { type: 'array', items: { type: 'object', properties: { variant: { type: 'string' }, cold_share: { type: 'string' }, registry_mib: { type: 'string' }, saving_mib: { type: 'string' }, kind: { type: 'string' } }, required: ['variant', 'cold_share', 'registry_mib', 'saving_mib', 'kind'] } },
    recommended: { type: 'string', description: 'the recommended minimal variant in 3-6 sentences' },
    lines: { type: 'object', properties: { tdlib_production: { type: 'string' }, server: { type: 'string' }, tests: { type: 'string' }, total: { type: 'string' }, versus_full_spec: { type: 'string' } }, required: ['tdlib_production', 'server', 'tests', 'total', 'versus_full_spec'] },
    must_keep: { type: 'array', items: { type: 'string' } },
    dropped: { type: 'array', items: { type: 'string' } },
    risks: { type: 'array', items: { type: 'string' } },
    summary: { type: 'string', description: 'plain summary for the user, 8-15 sentences' },
  },
  required: ['doc_markdown', 'savings_rows', 'recommended', 'lines', 'must_keep', 'dropped', 'risks', 'summary'],
}

phase('Synthesize')
const synth = await agent(`${CONTEXT}
## Your task (label synthesis): combine the three analyses below into ONE answer to Q1 and Q2.
* Check every claim that decides the recommendation against the code (src-pr3) or the evidence files they cite; where analyses disagree, decide by checking and say so.
* Q1: one savings table (reference workload and production range) for the variants that matter: Stage 3 alone with the recommended minimal codec, with the best compact option, and the full C2+; with and without Stage 1a; compared with the full plan 1a+2+3. Include the RSS caveat (heap shrinks; when RSS drops on glibc/jemalloc).
* Q2: pick the minimal design that has no known critical problem. Give its components with code sites and line counts (TDLib production, server, tests), what is dropped from the full spec and why it is safe, what must be kept (map to spec §11 defect ids), and the upgrade path to the full compression later (format versioning so a better codec can replace it without a migration problem -- records live only in RAM, so a restart is a clean format change; confirm).
* Be explicit about the trade-off between code size and saved MiB (e.g. TL record vs compact record: MiB difference vs line difference).
* Production gating: the spec gated enabling on 7 days of Stage-0 data. The user skips Stage 0. Say what minimal observability the minimal design needs instead (cold count, verify failures, restore burst) and how T and the go/no-go are chosen without Stage 0.
${pack}`, { label: 'synthesis', phase: 'Synthesize', schema: FINAL })

const CRITIC = {
  type: 'object',
  properties: {
    defects: { type: 'array', items: { type: 'object', properties: { severity: { type: 'string', enum: ['critical', 'major', 'minor'] }, section: { type: 'string' }, problem: { type: 'string' }, evidence: { type: 'string' }, fix: { type: 'string' } }, required: ['severity', 'section', 'problem', 'evidence', 'fix'] } },
    verified: { type: 'array', items: { type: 'string' } },
    verdict: { type: 'string' },
  },
  required: ['defects', 'verified', 'verdict'],
}

const CRITICS = [
  { key: 'critic-correctness', lens: `TDLib correctness and crash/data-loss safety of the RECOMMENDED MINIMAL DESIGN. Try to break it: find any FileNode member, location kind, photo source, file type, '#' marker, merge/forget/close path, raw-pointer lifetime, multi-instance thread, or verify gap that loses data, changes a persistent file_id, hits a CHECK/UNREACHABLE/LOG(FATAL), leaks, or stalls scheduler 0. Check every "safe to drop" claim against the spec's defect register (§11) and the code. You may compile small scratch tests under ${S}/minspill/critic-correctness/.` },
  { key: 'critic-numbers-effort', lens: `numbers and effort. Re-derive the savings tables from the measured evidence (recompute arithmetic; check the measurement harness actually emulated what it claims; check malloc overhead, ineligible share, production scaling, RSS realisation). Re-estimate the line counts by inspecting the code sites and any scratch code the analyses wrote (count lines yourself); flag under-estimates (e.g. tests, server options, metrics, close paths). Check restore/spill latency claims and the per-thread budget for many bots on scheduler 0. You may run small scratch measurements under ${S}/minspill/critic-numbers/ (bench lock).` },
]

phase('Verify')
const critiques = (await parallel(CRITICS.map(c => () =>
  agent(`${CONTEXT}
## Your task (label ${c.key}): adversarial review. Lens: ${c.lens}
Default to reporting a defect when uncertain, but give evidence (file:line or measurement). Also list what you verified as correct.

## Document under review
${synth.doc_markdown}

## Its summary and line counts
${synth.summary}
${JSON.stringify(synth.lines)}

## The analyses it was built from (for reference)
${pack}`, { label: c.key, phase: 'Verify', schema: CRITIC }).then(r => r ? { key: c.key, ...r } : null)
))).filter(Boolean)
log(`critiques: ${critiques.map(c => `${c.key}: ${c.defects.filter(d => d.severity === 'critical').length} critical, ${c.defects.filter(d => d.severity === 'major').length} major, ${c.defects.filter(d => d.severity === 'minor').length} minor`).join('; ')}`)

const FINAL2 = {
  type: 'object',
  properties: {
    ...FINAL.properties,
    changelog: { type: 'array', items: { type: 'object', properties: { defect: { type: 'string' }, decision: { type: 'string', enum: ['fixed', 'rejected', 'partly'] }, note: { type: 'string' } }, required: ['defect', 'decision', 'note'] } },
  },
  required: [...FINAL.required, 'changelog'],
}

phase('Revise')
const final = await agent(`${CONTEXT}
## Your task (label revise): produce the final version.
Check each critic finding below against the code or evidence. Fix every real one in the document; reject only with evidence. Keep the document self-contained (it will be stored next to the spec as docs/file-registry-spill/minimal-stage3.md, so cite evidence by paths relative to docs/file-registry-spill/ where the file is already in evidence/, and by scratch path otherwise). Update savings rows, line counts, must_keep, dropped, risks and the summary accordingly.

## Document version 1
${synth.doc_markdown}

## Version 1 structured fields
${JSON.stringify({ savings_rows: synth.savings_rows, recommended: synth.recommended, lines: synth.lines, must_keep: synth.must_keep, dropped: synth.dropped, risks: synth.risks })}

## Critiques
${critiques.map(c => `### ${c.key}\nVerdict: ${c.verdict}\nVerified: ${c.verified.join(' | ')}\nDefects:\n${c.defects.map((d, i) => `${i + 1}. [${d.severity}] ${d.section}: ${d.problem}\n   Evidence: ${d.evidence}\n   Fix: ${d.fix}`).join('\n')}`).join('\n\n')}

## Analyses (reference)
${pack}`, { label: 'revise', phase: 'Revise', schema: FINAL2 })

return { analyses, synth, critiques, final }

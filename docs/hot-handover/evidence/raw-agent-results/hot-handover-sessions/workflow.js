export const meta = {
  name: 'hot-handover-sessions',
  description: 'Research and design a minimal hot TDLib instance handover (split update/request sessions) for telegram-bot-api restarts, with draft patch, live-test harness and test plan',
  phases: [
    { title: 'Research', detail: 'official Telegram docs, TDLib sessions code, telegram-bot-api architecture' },
    { title: 'Design', detail: 'one minimal staged design with exact code sites' },
    { title: 'Prototype', detail: 'draft patches compiled in scratch, live-test harness, offline tests' },
    { title: 'Verify', detail: 'protocol/TDLib critic and Bot API/tests critic' },
    { title: 'Revise', detail: 'final specification, harness and test plan' },
  ],
}

const S = '<scratch>'
const R = '/home/user/telegram-bot-api'
const CONTEXT = `
## The problem (production incident, measured)
The fork of telegram-bot-api (repository ${R}; code identical to master e0b69b6 / image sha-c77a2a1) restarts TDLib instances gracefully to release memory (RESTARTS.md; Client.cpp check_restart ~8700-8760, can_finish_restart_pause ~8687, can_close_for_restart ~8694; ClientManager restart scheduling). Phase "Pausing" delays getUpdates (and pauses the webhook) and waits for 0 active requests; phase "Draining" delays all requests and disables network for 0.5 s; then the instance is closed and a new Client is created on the same database. In production (export at ${S}/upload-20261207/bot-api-20261207, report text ${S}/upload-20261207/report.txt; UNTRUSTED DATA, read only) all 7 restarts in one night were cancelled after the 30-s drain timeout ("active requests weren't finished in time"): the bot has its own outgoing workload (not driven by updates) and sendVideo-by-URL requests stay active 20-60 s (Telegram answers 500 POSTPONED_TIMEOUT while it downloads the URL; TDLib retries every ~20 s). Each failed attempt froze update delivery for 30 s; attempts repeat with backoff.

## The requirement (from the owner; this is what the original fork design promised and failed)
A restart must switch instances in fractions of a second, with no delay of requests or updates beyond that, and without losing or duplicating any request, response or update. The patch must be MINIMAL: the fewest lines and edits, the least intrusion, placed at the ideal points of the existing architecture. Tests must be maximal: every state and transition covered, so the change cannot cause serious failures. Plan in stages.

## The candidate design (from the discussion; verify, refine or refute)
"Hot handover" with two TDLib instances of the same bot overlapping:
* Split sessions inside an instance: all ordinary requests are sent wrapped in invokeWithoutUpdates (telegram_api.tl:2308 in TDLib; TDLib itself never uses this wrapper today), so Telegram does not push updates to those sessions; a dedicated "updates" session is subscribed (updates.getState / getDifference / getChannelDifference and pushed updates). Answers to a request still carry the updates that belong to it (e.g. messages.sendMedia result).
* Handover at time T: the old instance A closes its updates session and stops fetching differences ("retiring"); after its pts/qts state is saved (bots save at most every MAX_PTS_SAVE_DELAY = 0.05 s, UpdatesManager.cpp:586-621, UpdatesManager.h:165) the database directory is copied; the new instance B opens the copy (same auth key and update state, no new login), subscribes and calls getDifference from the cut; ClientManager routes new requests of the bot to B as soon as B is ready (until then A serves them); A finishes its in-flight requests through its non-subscribed request sessions, answers them, then closes; database directories alternate (A/B). The bot's update queue TQueue is already global per bot, outside the instance (ClientParameters.h:38; ClientManager.cpp:146, 695+), which helps the update handover; the webhook needs a careful handover (no double delivery).
* Verified facts: TDLib opens per DC SessionMultiProxy groups main (option session_count, default 1, up to 100; warning if >1 at SessionMultiProxy.cpp:139-141), upload (4 or 8), download (2 or 8), download_small (2 or 8), all sharing one AuthDataShared, i.e. one permanent auth key (NetQueryDispatcher.cpp:239-261); every Session has its own random session_id (Session.cpp:261-265). ClientManager.cpp:147 has a commented-out one-client-per-bot check. This container cannot reach Telegram over MTProto (raw TCP is intercepted; CONNECT tunnels drop non-TLS), so live experiments must run on the owner's server; HTTPS to core.telegram.org / github.com / api.telegram.org works.
* Open risks the owner explicitly wants settled with official sources: are parallel sessions on one auth key really allowed and what exactly happens with two independent clients (two TDLib instances) on one key at the same time from the same IP — AUTH_KEY_DUPLICATED, session termination, auth key deletion, update routing between sessions; exact semantics of invokeWithoutUpdates and of update subscription per session/connection; bots specifics.
* The owner will provide two test bots in one channel on his server: one posts (rate-limit-safe, numbered posts), the other is the bot under test; he can also send private messages manually.

## Sources to use
* Architecture map of the codebase: ${R}/docs/architecture/README.md and 01-08 (process/HTTP, ClientManager, Query, Client core, methods, updates, webhook, fork infrastructure). Read them first instead of rediscovering the code; then confirm details in the code.
* Fork docs: ${R}/README.md, RESTARTS.md, METRICS.md, VERIFICATION.md, td-patches/README.md (patch rules: patches applied by CMake; one patch per file ownership; regeneration recipe), test/ (existing tests, run_all.sh, restart tests).
* TDLib source with patches 0001+0002 applied: ${S}/src-pr3/td (read-only). Static build of it: ${S}/build-pr3 (read-only; for compiling scratch code: \`source ${S}/spill/memory/flags.sh\` gives $CXXFLAGS/$LIBS; replacing objects in a COPY of libtdcore.a is the proven way to link modified TDLib files, see ${S}/spillspec/evidence-unknowns/proto/build_and_run.sh).
* Official docs: core.telegram.org (MTProto description, sessions, auth key, service messages, updates, invokeWithoutUpdates, error codes incl. AUTH_KEY_DUPLICATED, bots), and tdlib/td GitHub issues/discussions; use WebSearch/WebFetch and quote the exact sentences with URLs.

## Rules
Analysis, design and scratch prototypes only: never modify ${R}, src-pr3 or build-pr3; write files only under ${S}/handover/<your-label>/. Do not use any bot token; nothing here can connect to Telegram over MTProto. Mark every claim as code (file:line), doc (URL + quote), measured (file) or (est.). Return your full report in the structured output.
`

const REPORT = {
  type: 'object',
  properties: {
    report: { type: 'string', description: 'full markdown report' },
    findings: { type: 'array', items: { type: 'object', properties: { claim: { type: 'string' }, evidence: { type: 'string' }, confidence: { type: 'string', enum: ['high', 'medium', 'low'] } }, required: ['claim', 'evidence', 'confidence'] } },
    risks: { type: 'array', items: { type: 'string' } },
    open_questions: { type: 'array', items: { type: 'string', description: 'questions only a live test can settle, each with the exact observation that settles it' } },
  },
  required: ['report', 'findings', 'risks', 'open_questions'],
}

const RESEARCH = [
  { key: 'official-docs', prompt: `${CONTEXT}
## Your task (label official-docs): settle the protocol questions from official sources.
Use WebSearch/WebFetch on core.telegram.org (mtproto description, mtproto/service_messages, api/updates, method/invokeWithoutUpdates, constructor/... , api/errors, bots, api/files, auth key / sessions pages) and GitHub tdlib/td issues. Quote exact sentences with URLs. Answer:
1. Auth key vs session: may one auth key have many sessions at once (session_id semantics)? Any limits? How does the server treat a new session_id (new_session_created), destroy_session, and what makes a server drop a session or an auth key?
2. Update delivery: which sessions/connections of an auth key receive pushed updates? What subscribes a session/connection? Exact semantics of invokeWithoutUpdates ("without subscribing the used connection for updates"; default for file queries?). Is subscription per TCP connection or per session? Does unsubscribing happen when a connection closes? What happens to pushes when no session is subscribed (they are fetched by getDifference later)?
3. AUTH_KEY_DUPLICATED (and AUTH_KEY_UNREGISTERED, SESSION_REVOKED, AUTH_KEY_PERM_EMPTY): exact conditions. Does using one auth key from two independent clients at the same time from the same IP trigger it? From different IPs? Is there any official statement or credible TDLib maintainer statement (GitHub issues) about copying a TDLib database and running two instances (e.g. iOS notification extensions, 'ignore_background_updates')?
4. Temporary keys / PFS (auth.bindTempAuthKey): does each session/instance bind its own temp key to the perm key; any conflict when two clients bind different temp keys to one perm key? Is PFS used for bots in this TDLib (check get_use_pfs in src-pr3/td)?
5. Bots: update sources for bots (getDifference vs pushes; channels; do bots receive updates about their own outgoing messages; do admin bots in a channel receive posts published by another bot; limits on auth.importBotAuthorization frequency).
6. Anything in the docs that contradicts the candidate design.` },
  { key: 'tdlib-sessions', prompt: `${CONTEXT}
## Your task (label tdlib-sessions): how TDLib sessions really work, and the minimal TDLib patch for split sessions and a retiring mode.
Read src-pr3/td: td/telegram/net/{NetQueryDispatcher,SessionMultiProxy,SessionProxy,Session,DcAuthManager,NetQuery,NetQueryCreator,AuthDataShared,TempAuthKeyWatchdog}.{h,cpp}, td/mtproto/{SessionConnection,AuthData,...}, td/telegram/UpdatesManager.{h,cpp}, Td.cpp (options, network state), StateManager.
Answer with file:line:
1. Which session sends which query (main/upload/download/download_small; NetQuery::Type; dispatch at NetQueryDispatcher.cpp:~180-195); how updates arrive (pushed updates parsed where, routed to UpdatesManager); does any media session receive pushes today and why not (server default for file queries?); what is_main_ changes (online status, temp key watchdog, ...); PFS for bots.
2. Where TDLib wraps outgoing queries (initConnection, invokeWithLayer, invokeAfterMsg...) — the exact point where an invokeWithoutUpdates wrapper could be added with the fewest lines, and how to route updates.getState/getDifference/getChannelDifference (and anything else that must stay subscribed) to a separate subscribed session.
3. UpdatesManager: what triggers getDifference / getChannelDifference (gaps from RPC results, timeouts, pushes), how to make an instance 'retiring' (no new difference fetching, no updates session) with minimal code; td_api option or existing flags (ignore_background_updates? disable network?) that already do part of it.
4. Database: how the TDLib binlog and the updates state are written (BinlogPmc, flush/fsync timing, binlog encryption key for bots in telegram-bot-api), whether a byte copy of a live database directory is consistent at a known cut, and what else in the directory matters (td.binlog only for bots without file/message DB? check Client.cpp setTdlibParameters).
5. Propose the minimal TDLib patch (alternatives with line counts), and what TDLib behaviours it could break (DC migration, FILE_MIGRATE, auth key destruction, logOut, network type changes, session_count option, exported authorizations to other DCs).` },
  { key: 'botapi-handover', prompt: `${CONTEXT}
## Your task (label botapi-handover): the telegram-bot-api side of a hot handover, minimal and safe.
Start from ${R}/docs/architecture/*.md, then confirm in code (telegram-bot-api/*.cpp,h). Cover:
1. Lifecycle today: ClientManager client map by token, ClientInfo, active_client_count_, create_client_actor, restart state machine (ClientManager + Client: Pausing/Paused/Draining/Closing, delayed queries, MAX_RESTART_QUERIES, MAX_RESTART_DURATION, cancel paths, close/logOut/revoked token, server shutdown), Client creation with the same database dir, webhook restore from webhooks_db, TQueue ownership, long polling, WebhookActor, stats/metrics per client, local mode file paths, working directories.
2. Hot handover design with the fewest edits: where B is created (directory alternation and a pointer so the next start uses the right dir; or copy-back), when routing switches, how A answers its in-flight queries (Query objects bound to A), how A is prevented from pushing new updates into TQueue after the cut while still finishing updates it already received, how the webhook and long polling are handed over without double delivery or loss, how requests that change bot state (setWebhook, deleteWebhook, logOut, close, setMyCommands?) interact, what happens if B fails to start (fallback: A continues), memory accounting/HeapSampler attribution for two instances of one bot, metrics, limits (one handover at a time).
3. What can be reused from the existing restart code (cut = disabling network for 0.5 s; delayed-queries mechanism) and what can be deleted or bypassed; estimate lines per site.
4. The existing tests (test/, run_all.sh, restart tests in VERIFICATION.md) and the new tests needed: list every state/transition and failure (B open failure, A crash during handover, handover during webhook change, during logOut, during server shutdown, during another restart, many bots, bursts of requests, long in-flight sendVideo, updates arriving during the cut, duplicates/loss detection by numbered updates), offline vs live.` },
]

phase('Research')
const research = (await parallel(RESEARCH.map(t => () =>
  agent(t.prompt, { label: t.key, phase: 'Research', schema: REPORT }).then(r => r ? { key: t.key, ...r } : null)
))).filter(Boolean)
log(`research returned: ${research.map(r => r.key).join(', ')}`)
const pack = research.map(a => `### ${a.key}\nFindings:\n${a.findings.map(f => `* [${f.confidence}] ${f.claim} — ${f.evidence}`).join('\n')}\nRisks:\n${a.risks.map(x => '* ' + x).join('\n')}\nLive-test questions:\n${a.open_questions.map(x => '* ' + x).join('\n')}\n\nFull report:\n${a.report}`).join('\n\n---\n\n')

const DESIGN = {
  type: 'object',
  properties: {
    doc_markdown: { type: 'string', description: 'English design specification: verdict on feasibility from official sources, the minimal design, stages, every code site (file:line, function) with planned lines, TDLib patch and server changes, state machine of the handover, failure handling, metrics, test plan (offline + live), live experiment protocol, risks, open questions' },
    feasible: { type: 'string', description: 'yes / yes-with-conditions / no, with one paragraph' },
    stages: { type: 'array', items: { type: 'string' } },
    code_sites: { type: 'array', items: { type: 'object', properties: { file: { type: 'string' }, site: { type: 'string' }, change: { type: 'string' }, lines: { type: 'string' } }, required: ['file', 'site', 'change', 'lines'] } },
    live_tests: { type: 'array', items: { type: 'string' } },
    summary: { type: 'string' },
  },
  required: ['doc_markdown', 'feasible', 'stages', 'code_sites', 'live_tests', 'summary'],
}

phase('Design')
const design = await agent(`${CONTEXT}
## Your task (label design): one minimal, staged design.
Combine the research below. Check every decisive claim in the code or the quoted docs; where research disagrees, decide by checking. If official sources show the candidate design is unsafe, say so and give the best safe alternative that still meets the requirement as closely as possible. Minimize lines and intrusion: prefer reusing existing mechanisms; name every code site with planned line counts. Define the handover state machine precisely (states, events, timeouts, fallbacks), the exact cut protocol (what guarantees no lost/duplicated update), and what the bot observes (max pause of requests and of updates). Define a staged plan: stage 0 live protocol experiments on the owner's server, stage 1 TDLib patch, stage 2 server handover, stage 3 tests and rollout behind a flag. Define the live experiment protocol for two test bots in one channel (poster rate below limits; numbered posts; manual private messages at marked moments; what to log; pass/fail criteria).
${pack}`, { label: 'design', phase: 'Design', schema: DESIGN })

const PROTO = {
  type: 'object',
  properties: {
    report: { type: 'string', description: 'what was built, file paths, build commands and results, line counts, offline test results, and the exact instructions for the owner to run the live harness on his server (docker build/run, env vars for tokens, expected output)' },
    files: { type: 'array', items: { type: 'string' } },
    line_counts: { type: 'string' },
    build_ok: { type: 'string' },
    deviations: { type: 'array', items: { type: 'string', description: 'where the prototype had to deviate from the design and why' } },
  },
  required: ['report', 'files', 'line_counts', 'build_ok', 'deviations'],
}

phase('Prototype')
const proto = await agent(`${CONTEXT}
## Your task (label prototype): build the draft TDLib patch and the live-test harness in scratch, and test what can be tested offline.
Work only under ${S}/handover/prototype/ (copy the TDLib files you modify from src-pr3; compile against build-pr3 by replacing objects in a COPY of libtdcore.a).
1. Implement the TDLib part of the design below as a minimal diff (split mode: invokeWithoutUpdates wrapping of ordinary queries + subscribed updates session; retiring mode). Compile with the TDLib warning flags; 0 warnings. Count lines.
2. Write the live harness for the owner's server: one program (C++ on TDLib, linked statically like the server) that runs stage-0 and stage-1 experiments from the design: instance A on the bot database, instance B on a copy, the poster bot (TDLib or Bot API HTTPS via curl) posting numbered posts at a safe rate, logs of which instance received which numbered update and when, detection of loss/duplicates, the cut and handover timeline, AUTH_KEY_* / session errors captured, and an in-flight request (e.g. a large upload or a URL video) completing after the handover. Tokens only from environment variables. Provide a Dockerfile (or a build script reusing the repository's Docker build) and a README with exact commands and expected output, and pass/fail criteria. It must compile here (it cannot connect here).
3. Offline tests you can run here: unit-level checks of the wrapping (serialize a wrapped query and check the TL constructor ids), the retiring flag effects, a build of the whole patched TDLib objects you touched, and anything else meaningful without network.
Report deviations from the design.

## Design
${design.doc_markdown}`, { label: 'prototype', phase: 'Prototype', schema: PROTO })

const CRITIC = {
  type: 'object',
  properties: {
    defects: { type: 'array', items: { type: 'object', properties: { severity: { type: 'string', enum: ['critical', 'major', 'minor'] }, problem: { type: 'string' }, evidence: { type: 'string' }, fix: { type: 'string' } }, required: ['severity', 'problem', 'evidence', 'fix'] } },
    verified: { type: 'array', items: { type: 'string' } },
    verdict: { type: 'string' },
  },
  required: ['defects', 'verified', 'verdict'],
}
const CRITICS = [
  { key: 'critic-protocol-tdlib', lens: 'protocol and TDLib correctness: can any step lose or duplicate an update, a request or a response; can the auth key or sessions be dropped (AUTH_KEY_DUPLICATED, temp key binding, destroy_session); does the retiring instance still fetch differences or re-subscribe; DC migration, channel differences, gaps, binlog copy consistency; is the TDLib diff minimal and are its edits at the right points; check the prototype code and quoted docs yourself.' },
  { key: 'critic-botapi-tests', lens: 'telegram-bot-api architecture, minimality and test coverage: is the server change minimal and placed right (ClientManager/Client/TQueue/webhook/long poll); every state and failure path covered by tests (list missing ones); is the live harness correct and safe for the owner to run (rate limits, token handling, clear pass/fail); are line counts realistic.' },
]

phase('Verify')
const critiques = (await parallel(CRITICS.map(c => () =>
  agent(`${CONTEXT}
## Your task (label ${c.key}): adversarial review. Lens: ${c.lens}
Report defects with evidence; list what you verified.

## Design
${design.doc_markdown}

## Prototype report
${proto.report}
Files: ${proto.files.join(', ')}
Deviations: ${proto.deviations.join(' | ')}

## Research (reference)
${pack}`, { label: c.key, phase: 'Verify', schema: CRITIC }).then(r => r ? { key: c.key, ...r } : null)
))).filter(Boolean)
log(`critiques: ${critiques.map(c => `${c.key}: ${c.defects.filter(d => d.severity === 'critical').length} critical, ${c.defects.filter(d => d.severity === 'major').length} major`).join('; ')}`)

const FINAL = {
  type: 'object',
  properties: {
    ...DESIGN.properties,
    harness_instructions: { type: 'string', description: 'exact steps for the owner to run the live experiments on his server' },
    changelog: { type: 'array', items: { type: 'string' } },
  },
  required: [...DESIGN.required, 'harness_instructions', 'changelog'],
}

phase('Revise')
const final = await agent(`${CONTEXT}
## Your task (label revise): final version. Check each critic finding against code, docs or the prototype; fix the real ones in the design and, where needed, in the prototype files under ${S}/handover/prototype/ (rebuild and re-run the offline tests after changes); reject others with evidence. Update all structured fields.

## Design v1
${design.doc_markdown}

## Prototype report
${proto.report}

## Critiques
${critiques.map(c => `### ${c.key}\nVerdict: ${c.verdict}\nVerified: ${c.verified.join(' | ')}\n${c.defects.map((d, i) => `${i + 1}. [${d.severity}] ${d.problem}\n   Evidence: ${d.evidence}\n   Fix: ${d.fix}`).join('\n')}`).join('\n\n')}

## Research (reference)
${pack}`, { label: 'revise', phase: 'Revise', schema: FINAL })

return { research, design, proto, critiques, final }

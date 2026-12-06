export const meta = {
  name: 'evaluate-filenode-spill',
  description: 'Evaluate spilling cold TDLib FileNodes to disk: feasibility, real memory, compression, disk I/O, latency budget, design, critique',
  phases: [
    { title: 'Research', detail: 'five independent investigations with local measurements' },
    { title: 'Design', detail: 'storage architecture from all findings' },
    { title: 'Critique', detail: 'two adversarial reviews of the design' },
  ],
}

const S = '$SCRATCH'
const W = S + '/spill'
const CONTEXT = `
Project: a fork of the Telegram Bot API server (C++17 on TDLib). One process serves many bots; each bot has its own TDLib
instance (td::Td), and ALL TDLib instances run on ONE thread (scheduler 0, the main thread); TDLib's main MTProto sessions run on
scheduler 1 and file transfers on scheduler 3 (see /home/user/telegram-bot-api/docs/architecture/README.md, "Threads and
schedulers", and 01-process-http.md, 04-client-core.md, 08-fork-infra.md). Anything slow inside a TDLib actor stalls every bot.
TDLib memory of a bot grows forever (RESTARTS.md "Why memory grows": FileManager file_nodes_, file_id_info_,
remote_location_to_file_id_ are never released because an integer FileId must stay valid for the life of the instance). The
fork already has graceful restarts of TDLib instances (RESTARTS.md) that release all of this memory, Prometheus metrics
including tgbotapi_bot_tdlib_objects (METRICS.md) and per-bot memory accounting by allocation sampling (HeapSampler).
The Bot API server never shows integer FileIds to bots: bots use persistent string file_id/file_unique_id (remote locations).
The Bot API server sets no use_file_database (TDLib default for it is false; see telegram-bot-api/Client.cpp ~L9780).

Sources (READ-ONLY for you): TDLib with the fork patches at ${S}/src-pr3/td (TDLib 1.8.67 bc9c263 + td-patches 0001 and 0002);
FileManager is in ${S}/src-pr3/td/td/telegram/files/ (FileManager.h has class FileNode ~L77-200, FileNodePtr, FileView, and
FileManager members: file_id_info_ (WaitFreeVector<unique_ptr<FileIdInfo>>), file_nodes_ (WaitFreeVector<unique_ptr<FileNode>>),
remote_location_to_file_id_/local_location_to_file_id_/generate_location_to_file_id_ (std::map), file_hash_to_file_id_
(WaitFreeHashMap), FileReferenceManager in td/telegram/FileReferenceManager.*, FileData/FileDb). Server sources:
${S}/src-pr3/telegram-bot-api. A Release build of everything is at ${S}/build-pr3 (READ-ONLY; compile_commands.json gives exact
flags; static libs td/libtdcore.a, td/tdutils/libtdutils.a, td/tdactor/libtdactor.a, td/tddb/libtddb.a, td/tdnet/libtdnet.a,
td/libtdapi.a, td/libtdmtproto.a, td/libmemprof.a, td/sqlite/libtdsqlite.a, td/tde2e/libtde2e.a; restart-test-fake-auth makes an
offline authorized bot database). Do not modify /home/user/telegram-bot-api, ${S}/src-pr3 or ${S}/build-pr3. Work only in your
own new directory ${W}/<your label>/. The machine has 4 CPUs and a virtualized container disk; never rebuild TDLib; you may
compile small programs against the TDLib headers and static libraries with the flags from compile_commands.json, and install
packages from the package registries (apt-get, pip) if a benchmark needs them.

The proposal under evaluation (from the user, numbers from their production, which this session cannot see): spill cold
FileNodes of TDLib's FileManager to disk. FileManager keeps a last-access time per file; when a file has not been used for a
long time, its download/upload is finished and its state can be fully restored, FileManager writes the node's metadata (size,
locations and everything needed to restore it; not the media itself) to disk and frees the memory only after the write
succeeded. A compact record stays in RAM so the data can be found by the old FileId; when the file is needed again, FileManager
loads it back. One mechanism for all file types. Production snapshot of 28 Nov: 700,056 live FileNodes using 546 MiB; the whole
file registry including ids and indexes 800 MiB; whole used heap 1,445 MiB. In their local test with object sizes reproduced
from a production sample they spilled 665,053 records (95%) and read each back; with a 4-byte timestamp and an on-disk lookup
index the used heap shrank by 502.7-502.8 MiB. Forecast at 95% cold records: file registry about 297 MiB, whole heap about
943 MiB. The user also wants an optimal compressed on-disk storage architecture: average access from disk well under a second
including decompression, aware of disk type (HDD, SATA SSD, NVMe) and its characteristics, CPU load of compression and
decompression at the moment, the file system and OS file-system flags and tuning, "optimizations at all levels".

Report only what you can back with code references (file:line) or measurements you ran (command and output). Mark estimates as
estimates. Write your full report to ${W}/<your label>/REPORT.md (English, concise, tables welcome) and return the summary.
`

const SUMMARY = {
  type: 'object',
  properties: {
    report_path: { type: 'string' },
    key_findings: { type: 'array', items: { type: 'string' }, description: 'the most important findings, each with evidence' },
    numbers: { type: 'array', items: { type: 'object', properties: { what: { type: 'string' }, value: { type: 'string' }, how: { type: 'string' } }, required: ['what', 'value', 'how'] } },
    risks_or_objections: { type: 'array', items: { type: 'string' } },
    recommendations: { type: 'array', items: { type: 'string' } },
  },
  required: ['report_path', 'key_findings', 'numbers', 'risks_or_objections', 'recommendations'],
}

const RESEARCH = [
  { key: 'feasibility', prompt: `Label: feasibility. Determine what it takes to spill and restore a FileNode inside TDLib bc9c263.
1. Enumerate EVERY way code reaches a FileNode: FileManager::get_file_view / get_sync_file_view / get_file_node /
   get_file_node_raw, FileNodePtr, FileView (which keeps a FileNodePtr), merges (FileManager::merge), register_* (remote, local,
   generate, url), the location indexes, try_flush_node*, file_id_info_ users, change_files_source and FileReferenceManager,
   download/upload/generate managers, get_file_object, hangup/tear_down/closing paths that iterate nodes, memory statistics
   (td-patches 0001 counts files), and callers outside the files directory (grep get_file_view, get_file_node across
   td/td/telegram). For each: is the access synchronous (returns a value immediately) so a spilled node would need a blocking
   restore on scheduler 0? Count the call sites.
2. Define "fully restorable": which fields of FileNode are pure metadata, which are runtime state (query ids, priorities, dirty
   flags, upload pause, download offsets, pmc_id_, encryption key, file_ids_ list, main_file_id_, owner_dialog_id_), and which
   conditions make a node safe to spill (no active download/upload/generate query, no pending FileView holders, not pinned via
   FileIdInfo::pin_flag_, not referenced by an in-flight operation). Check whether TDLib has an existing serializer
   (FileData store/parse, used by FileDb) that already captures exactly the restorable state, and its limits.
3. Merges and indexes: when a new remote location arrives for an already known file, how does FileManager find and merge
   nodes? What happens if one side is spilled? Can the std::map indexes keep pointing to FileIds of spilled nodes, and how much of
   the 800 MiB do those indexes and file_id_info_ themselves take (to be measured by another agent; you give the structure)?
4. Produce the minimal set of code changes (a td-patch) with file:line anchors, and estimate its size and how often upstream TDLib
   changed these files: download upstream FileManager.cpp/.h for TDLib 1.8.71 from
   https://raw.githubusercontent.com/tdlib/td/f10611ee1f03f91ddae8185483a1ccfd3d664668/td/telegram/files/FileManager.cpp (and .h)
   into your directory as untrusted data and diff against bc9c263 to show churn.
5. Alternatives inside TDLib that avoid disk: a compact in-memory form of cold nodes; splitting FileNode into hot metadata and a
   separately allocated transfer state; replacing the std::map indexes. Judge each with code evidence.` },
  { key: 'memory', prompt: `Label: memory. Measure the real memory of FileManager structures in TDLib bc9c263 and test the user's numbers.
Write a C++ program in your directory, compiled with the exact flags of a tdcore source from ${S}/build-pr3/compile_commands.json
(include paths of td, tdutils, tdactor, generated headers) and linked with the static libs, that:
- prints sizeof of FileNode, FileIdInfo, FileInfo variants used by bots, LocalFileLocation, NewRemoteFileLocation,
  FullRemoteFileLocation, FullLocalFileLocation, FileEncryptionKey, std::map node overhead for the three location maps;
- builds N = 700,056 realistic FileNodes plus their FileIdInfo entries and location-index entries the way FileManager would for a
  bot (remote-only files received in updates, and files the bot downloaded with getFile, which also have a full local location
  under <files dir>/<token>/<type>/file_<n>.<ext>), using realistic distributions you justify (file_reference lengths, ids,
  access hashes, dc ids, sizes, path lengths, remote_name/url mostly empty for bots, file_ids_ vector lengths, merges); if
  constructing FileNode directly is impossible, reproduce its exact layout and member types;
- measures heap usage (mallinfo2 uordblks before/after, and chunk counts) and reports bytes per node broken down by component,
  and the total for the whole registry; compare with the user's 546 MiB for nodes (about 818 B each) and 800 MiB for the
  registry, and explain which distribution of contents reproduces those numbers;
- then frees 95% of the nodes but keeps, per spilled node, only a compact handle (FileIdInfo stays, plus a 4-byte timestamp and an
  8-byte disk/blob reference), keeping the location indexes, and measures what remains; compare with the user's forecast
  (registry about 297 MiB). Also measure the variant where the std::map indexes are replaced by a compact hash map (e.g.
  64-bit hash of the location -> FileId, verified on hit) and the variant where cold nodes are kept in RAM as compact
  serialized+compressed blobs instead of on disk (blob sizes from the compression agent are not known to you: measure with
  plain serialization and with zstd if available, see apt-get libzstd-dev).
Report malloc chunk rounding effects (glibc minimum chunk 32 B, 16-byte alignment) and fragmentation: does freeing nodes actually
return memory (RSS) or only make it reusable? Measure RSS too, with and without malloc_trim(0).` },
  { key: 'compression', prompt: `Label: compression. Find the best compressed on-disk record format for spilled FileNode metadata.
1. Build realistic serialized records: either TDLib's own FileData serialization (td/telegram/files/FileData.h and .hpp,
   store with td::TlStorerToString / log event storers; compile against TDLib headers with flags from
   ${S}/build-pr3/compile_commands.json and link the static libs) or a compact custom format if FileData proves unsuitable (say
   why). Use realistic field distributions (remote ids, access hashes, dc ids, file_reference bytes, sizes, local paths under a
   shared files directory, mostly empty names/urls for bots, file types); generate at least 700,000 records.
2. Benchmark on this machine, with tables: no compression; LZ4 (default and HC); zstd levels 1, 3, 9, 19; zstd with a trained
   dictionary (zstd --train or ZDICT, dictionary sizes 4-112 KiB) per record and per block; per-record vs blocks of 4 KiB, 16 KiB
   and 64 KiB; also simple field-level tricks (varints, delta-coding of FileIds within a block, front coding of paths, storing
   the files directory prefix once). Report compression ratio, bytes per record on disk, compression throughput (MB/s and
   records/s on one core) and DECOMPRESSION latency for one random record (p50, p99, in microseconds) including block decode
   when blocks are used, plus dictionary memory cost. Install libzstd-dev, liblz4-dev, zstd, lz4 with apt-get or pip packages
   if needed.
3. Recommend the format for: (a) a RAM-resident compressed tier (cold nodes kept in RAM as blobs), and (b) a disk tier, with the
   latency budget in mind: a restore happens synchronously on the single TDLib thread shared by all bots, so per-restore CPU must
   be tiny (aim at microseconds).` },
  { key: 'io', prompt: `Label: io. Determine disk and file-system behaviour for a spill file of small records.
1. Measure on this machine (state that it is a virtualized container disk, not representative): random 4 KiB read latency with
   buffered reads from a cold page cache (drop caches is likely impossible: use a file larger than RAM limits or O_DIRECT) and
   from a warm page cache, O_DIRECT reads, pread vs mmap page faults, posix_fadvise(RANDOM/DONTNEED), sequential append
   throughput with and without fdatasync, O_TMPFILE support, fallocate. Use fio if available (apt-get install fio) or a small C
   program; report p50/p99/p99.9.
2. From vendor data and well-known measurements (cite sources you fetched or state as common knowledge), give expected random-read
   latency and IOPS for HDD 7200 rpm, SATA SSD, NVMe SSD, cloud network block storage (e.g. AWS gp3/io2 latency), and how queue
   depth, page cache, readahead, and write amplification matter for this workload (small random reads, append writes).
3. File-system and OS tuning for this file: ext4 vs XFS vs btrfs (CoW: chattr +C / nodatacow), noatime/relatime, journaling
   mode impact for an unsynced ephemeral file, readahead (blockdev --setra, POSIX_FADV_RANDOM), dirty page writeback
   (vm.dirty_*), swappiness, transparent huge pages irrelevance, O_TMPFILE + unlink for an ephemeral cache, fallocate to avoid
   fragmentation, alignment to 4 KiB, tmpfs vs disk, zram/zswap as an alternative (OS-level compressed memory), and whether
   durability (fsync) is needed at all given that FileIds are valid only for the life of the process.
4. Compare with relying on the OS: if cold FileNodes were packed into a dedicated arena, could MADV_COLD/MADV_PAGEOUT with zswap
   or a swap device give the same effect without code for a disk format? What blocks it (allocation interleaving, glibc heap)?
Give a concrete recommendation table per disk type.` },
  { key: 'latency', prompt: `Label: latency. Determine the access pattern and the latency budget of restoring a spilled FileNode in this server.
1. Which Bot API operations and incoming updates touch FileNodes of OLD files: getFile by string file_id (Client.cpp
   process_get_file_query -> getRemoteFile -> FileManager::register_remote / from_persistent_id), sending media by file_id
   (sendDocument etc. -> InputFile remote), incoming updates containing media already seen (FileManager::register_remote merges
   with known remote locations), sticker sets and custom emoji, file reference repair (FileReferenceManager), message reloads,
   getMemoryObjectCounts / statistics (td-patches 0001), closing of an instance. Trace each with file:line in
   ${S}/src-pr3/telegram-bot-api/Client.cpp and ${S}/src-pr3/td/td/telegram.
2. For each, would a spilled node be read synchronously on scheduler 0? If several bots trigger restores, how do they serialize?
   Model the impact: with restore latency L (page cache hit ~1-5 us, NVMe ~80-150 us, SATA SSD ~150-500 us, network block
   storage ~0.5-2 ms, HDD ~5-15 ms) and R restores per second across all bots, what fraction of the single TDLib thread is blocked
   and how does it affect request latency of all bots? Use the server's own numbers where available (VERIFICATION.md has CPU
   time per request about 106 us). Give a concrete budget: maximum acceptable synchronous restore latency and rate.
3. Can restores be made asynchronous in TDLib (e.g. FileManager keeps an "unloaded" state and callers wait on a promise)? Which
   call sites make that hard (synchronous FileView users) and what a hybrid would look like (prefetch on index hit, restore on a
   separate thread then merge back on scheduler 0).
4. Which metrics would prove the 95% cold assumption on production before building anything (e.g. a td-patch counter of FileNode
   accesses by age bucket, exported as Prometheus histograms), and how to get them cheaply.` },
]

phase('Research')
const research = await parallel(RESEARCH.map(r => () => agent(`${CONTEXT}\n${r.prompt}`, { label: `research:${r.key}`, phase: 'Research', schema: SUMMARY })))
const R = research.map((x, i) => ({ key: RESEARCH[i].key, result: x }))
const missing = R.filter(x => !x.result).map(x => x.key)
if (missing.length) log('Research returned nothing for: ' + missing.join(', '))
const RTEXT = R.filter(x => x.result).map(x => `### ${x.key}\n${JSON.stringify(x.result, null, 1)}`).join('\n\n')

phase('Design')
const FULL = {
  type: 'object',
  properties: {
    full_report: { type: 'string', description: 'the complete report in Markdown (you cannot write files; this field is the deliverable)' },
    key_findings: { type: 'array', items: { type: 'string' } },
    risks_or_objections: { type: 'array', items: { type: 'string' } },
    recommendations: { type: 'array', items: { type: 'string' } },
  },
  required: ['full_report', 'key_findings', 'risks_or_objections', 'recommendations'],
}
const NOTE = `Note: subagents are not allowed to write report files (REPORT.md and similar writes are refused), so the research
"report_path" fields point to evidence directories and the full reports are the returned fields below. You may still create
scratch programs in your own directory under ${W}/ to check numbers. Return the complete document in full_report.`
const design = await agent(`${CONTEXT}
${NOTE}
Label: design. You are the architect. Read the five research results below in full (and the evidence files they cite under
${W}/) and design the best solution for the user's goal (cut TDLib file-registry memory substantially) and the storage
architecture they asked for. Research results:
${RTEXT}

The design document (full_report) must cover, with numbers from the research:
1. Verdict on the proposal as stated (what is right, what is wrong or risky, with evidence).
2. Recommended architecture, possibly tiered (in-RAM compact/compressed tier, disk tier), including: what is kept in RAM per
   spilled node, the record format and compression (dictionary? blocks?), the on-disk layout (append-only segments, index,
   garbage collection/compaction of dead records, checksums), no-durability ephemeral file handling (O_TMPFILE, no fsync), the read
   path and its latency on each disk type, the write path (who serializes, which thread writes, batching), backpressure, memory and
   CPU budgets, what happens on errors (disk full, I/O error, corruption), restart/close behaviour, interaction with graceful
   restarts, metrics, configuration options with defaults, per-disk-type and per-file-system settings, OS tuning.
3. How to handle the location indexes and file_id_info_ (they may dominate what remains).
4. A staged plan: measurements to take on production first, then the smallest change with the biggest win, then the rest; with
   the expected memory saving of each stage and the code size and risk (td-patch scope, upstream churn).
5. Alternatives considered and why rejected or kept (graceful restarts already in the fork, FileNode diet, compact in-RAM tier,
   OS-level zswap, upstream TDLib change).`, { label: 'design', phase: 'Design', schema: FULL })

phase('Critique')
const LENSES = [
  { key: 'tdlib-correctness', text: `Lens: TDLib correctness. Attack the design: every way a spilled node can be accessed without restore, merges with spilled
nodes, FileView lifetimes, FileReferenceManager and file sources, upload/download/generate state, pmc/FileDb interplay, closing and
graceful restarts, threading (scheduler 0), memory accounting attribution. Verify claims against the code in ${S}/src-pr3/td.
Find what the design missed and what would corrupt state or crash.` },
  { key: 'performance-ops', text: `Lens: performance and operations. Attack the design's numbers and operability: re-derive the memory savings from the
measurement results, check latency claims per disk type against the io and latency results, CPU cost of compression on the single
TDLib thread, write amplification and compaction cost, page-cache interplay with the server's own memory limits and graceful
restarts (memory accounting counts heap, not page cache), disk-full and I/O-error behaviour, container/Kubernetes environments
(ephemeral storage limits, overlayfs, tmpfs counted as memory), monitoring, rollout and rollback. Run quick checks where useful.` },
]
const DTEXT = design ? design.full_report : '(the design agent returned nothing)'
const critiques = await parallel(LENSES.map(l => () => agent(`${CONTEXT}
${NOTE}
Label: critique-${l.key}. The design document:
=== DESIGN ===
${DTEXT}
=== END DESIGN ===
Research results it was based on:
${RTEXT}

${l.text}
Return your critique in full_report; put concrete required changes to the design in recommendations.`,
  { label: `critique:${l.key}`, phase: 'Critique', schema: FULL })))

return { research: R, design, critiques: critiques.map((c, i) => ({ lens: LENSES[i].key, result: c })) }

# Review of specification version 1 and how version 2 resolved it

Three reviewers checked version 1 (`spec_v1.md`) against the code. Their structured output is in `critiques.json`.
Version 2 (`../../../README.md`) fixes every finding; the resolution of each one is listed in the changelog at the end.

## Reviewer: critic-tdlib-correctness

### Verdict

Lens: TDLib correctness. Citations are relative to $SCRATCH/src-pr3 unless noted.

The architecture holds up against the code. Every node access goes through one restore point. Eviction cannot nest inside synchronous code, because timeouts run only from the scheduler loop. FileIds, pin flags, the indexes and FileReferenceManager are untouched. merge, try_forget, the register_* sites, FileView and get_file_object, hangup and close all work with transparent restores. The '#' handling, the FullLegacy crash path and the kind-7 TL path are diagnosed correctly. The Stage-0, 1a and 2 parts I checked are correct.

Stage 3 as written is not implementable without crashes or leaks. There are 2 critical spec defects:
1. Verify never checks the decoded node id. A node_delta or base_node_id bug therefore passes verify and becomes a LOG(FATAL) on the first restore.
2. Compaction re-points a cold slot with set_cold, which CHECKs v_ == 0. That aborts on the first compaction, and the compaction failure paths are unspecified.

There are 4 major gaps:
1. The cold store has no destructor, so all blocks leak on every graceful restart.
2. The K=5 decode through td::unserialize does not compile. I verified this with t_unser.cpp in my scratch directory.
3. The decoder validations still reach UNREACHABLE or CHECK: an unchecked file_type range, and no Photo-class check before the photo constructor.
4. No test in the merge gate creates a FromServer node in a real instance, although that is the dominant production shape and the subject of the new cold-slot hit path.

Each fix is small and local (an extra verify check, a repoint_cold() call, a RAII destructor, a versioned parser, validation lines, a test hook), and none changes the design. With these fixes added to the specification, the verdict 'Stage 3: ready to implement with caveats' is justified. Without them, it is not.

Not verified: runtime behaviour of the Stage-3 code, which does not exist yet; whether every abnormal-shutdown path runs FileManager::tear_down before ~FileManager; whether T1 can produce idle local and generate nodes offline; the claim of '34 CHECKs outside files/'.

### Findings

1. **critical** (§7.9 Verify-on-spill (also §7.11, §7.13, §7.4 chains))

   * Claim: Verify decodes the record from its final bytes and compares oracle(*tmp) with oracle(*node). That is said to make a decode failure or node-id mismatch at restore reachable 'only through memory corruption or a codec bug that escaped verify'.
   * Problem: The oracle covers FileNode members only, and the node id is not a member. Verify never compares the decoded node id with the spilled node id. A bug in node_delta, in the anchor rule (k % 16), or in base_node_id handling passes verify. One example: base_node_id not rewritten after record 0 is dropped and a different node is appended at index 0. The first restore of that slot then hits LOG_CHECK(decoded_id == node_id) (§7.11) and the process aborts with every bot on scheduler 0. The runtime losslessness guarantee (§3 principle 5) is incomplete for exactly the field that the restore path treats as fatal.
   * Evidence: §7.9 steps 1-2 compare only the oracle strings. §7.11 has LOG_CHECK(status.is_ok() && decoded_id == node_id). The oracle reference implementation (spillspec/core-stage3/rt.cpp:79-133) has no node-id entry, because FileNode (td/td/telegram/files/FileManager.h:141-198) has no such member. node_delta and main_delta both depend on header and chain context (§7.5.2), and only main_file_id_ is in the oracle.
   * Fix: In verify, both on spill and on compaction re-append, require: decode status ok, decoded_id == node_id, and the decoder consumed exactly offsets[k+1]-offsets[k] bytes. Only then compare the oracles. Treat any failure as a verify failure, so the record is dropped and the compact kind falls back to kind 7. Rewrite header.base_node_id whenever record 0 is (re)appended. Add codec-test cases for anchors, for a dropped record 0, and for non-monotonic node ids (compaction order).

2. **critical** (§7.10 Compaction; §7.2 FileNodeSlot API; §7.8 failure branches)

   * Claim: Compaction decodes each live record, runs 'the normal append + verify path (§7.8)' into the open block, and 're-point[s] the slot with set_cold (FromServer bit unchanged)'.
   * Problem: (1) The slot API has set_cold(...) with CHECK(v_ == 0), but a slot being compacted is cold (v_ != 0). A literal implementation CHECK-fails, and the process aborts on the first compaction. No operation re-points a cold slot. (2) §7.8's failure handling assumes a hot node: spill_rejected_.insert, 'node stays hot', release_hot() with CHECK(is_hot()). None of that applies to a cold record being moved. The spec does not say what happens when the re-append fails verify, exceeds the size cap, or hits malloc NULL, or when the source live record fails to decode. Calling release_hot or set_cold there crashes, and setting the slot to the temp node silently changes the tier.
   * Evidence: §7.2: 'void set_cold(ColdLocator loc, bool from_server);  // CHECK(v_ == 0)' and 'FileNode *release_hot(); // CHECK(is_hot())'. §7.10: 're-point the slot with set_cold (FromServer bit unchanged)'. §7.8 commit and failure branches operate on slot.hot(). Liveness per §7.10 requires file_nodes_[n] to be cold with an exact locator, so the slot is non-zero by definition.
   * Fix: Add 'void repoint_cold(ColdLocator loc)': CHECK(is_cold()); keep bits 0-1; CHECK index <= 4095 and block < 2^50. Compaction calls only that. Specify the compaction failure paths. On verify failure (after the kind-7 retry), too_big or no_memory: leave the slot pointing at the old record, which stays live; do not free b; stop compacting b for this pass; count compaction_failures (alert like verify_failures). Never touch spill_rejected_ or release_hot for a cold node. A decode failure or id mismatch of a live source record is LOG(FATAL), as at restore. Add a T1 assertion that each compaction cycle completes with live counts audited (I4).

3. **major** (§7.2 Cold store; §7.13 'Instance close with cold nodes'; §8.6)

   * Claim: On close, 'the slot destructor ignores tags; cold_store_ goes into the same destroy_on_scheduler call (D4)'. ColdBlock holds 'char *data // malloc(BLOCK_BYTES)' in a vector<ColdBlock>.
   * Problem: No destructor for FileNodeColdStore is specified, and ColdBlock is a trivially destructible struct with a raw malloc pointer. A literal implementation destroys the vector without free(), so every block leaks when an instance closes. That happens on every graceful restart, memory-limit restart and bot close, about 25-35 MiB per 700k cold nodes (est., 37-49 B per record). Note also that ColdBlock is copyable, so vector growth copies raw pointers (harmless only while no destructor frees them).
   * Evidence: The §7.2 struct definition has no ownership. ~FileManager moves the members to the GC scheduler with destroy_on_scheduler(...), which only moves them into a tuple and drops it (tdactor/td/actor/impl/Scheduler.h:172-176; td/td/telegram/files/FileManager.cpp:1334-1337). Nothing frees ColdBlock::data.
   * Fix: Specify RAII: FileNodeColdStore is non-copyable and its ~FileNodeColdStore() frees every non-null blocks_[i].data. Alternatively, ColdBlock owns data through a deleter that calls free(), with move-only semantics. Keep plain malloc for HeapSampler. Run T1's close-with-cold-nodes under ASan with LeakSanitizer enabled (detect_leaks=1), and assert a heap delta of about 0 after close in the T1 non-ASan mode.

4. **major** (§7.5.5 Decode rules, rule 1 (K = 5))

   * Claim: K = 2-5: build the PhotoSizeSource ('static constructors for 2-4; td::unserialize for 5').
   * Problem: td::unserialize uses a plain TlParser, which has no version(). PhotoSizeSource::parse calls parser.version(), so the K=5 decoder as specified does not compile. Verified by compiling it. An implementer must use the versioned parser instead.
   * Evidence: tdutils/td/utils/tl_helpers.h:311-316 (unserialize uses 'TlParser parser(data)'). td/td/telegram/PhotoSizeSource.hpp:188 calls parser.version(); only log_event::WithVersion provides it (td/td/telegram/logevent/LogEvent.h:21-34). Compile test $SCRATCH/spillspec/critic-tdlib-correctness/t_unser.cpp: with -DSPEC_LITERAL it fails with "'class td::TlParser' has no member named 'version'"; the WithVersion variant compiles.
   * Fix: K=5 decode: 'log_event::WithVersion<TlParser> p(bytes); p.set_version(static_cast<int32>(Version::Next) - 1); td::parse(source, p); p.fetch_end(); check p.get_status()'. This is the same pattern as K=7. Then whitelist the four allowed types before calling get_file_type.

5. **major** (§7.5.1 / §7.5.5 decoder validation (SYN-5 'decoders validate preconditions and never CHECK'))

   * Claim: 'Any violation is a decode error, never a CHECK.' K=1: 'validate that get_file_type_class(file_type) is Document, Secure or Encrypted'. K=2-5: validate the source type and that get_file_type equals the stored file_type, then call the photo constructor.
   * Problem: The listed checks still reach CHECK or UNREACHABLE. Verify decodes freshly encoded bytes, so an encoder bug crashes the process inside the sweep instead of being rejected. (a) typedc gives 5 bits (0..31), but get_file_type_class is UNREACHABLE for None, Size and out-of-range values, so validating 'by calling get_file_type_class' crashes first. (b) For K=2, get_file_type of a Thumbnail source returns the stored type trivially, so the check passes for a non-Photo-class type, and the photo constructor then does CHECK(is_photo()). (c) Other fields (local_type, gen_type, URL=1 without GEN, INVALID_FREF with K=0, SAME_REMOTE/SAME_OWNER on an anchor or after a K that does not allow it) are not listed. They are mostly harmless, but the rule is not stated.
   * Evidence: td/td/telegram/files/FileType.cpp:246-250 (UNREACHABLE for None/Size/default). td/td/telegram/files/FileLocation.h:501-508 (photo ctor: file_type_ = source.get_file_type(), CHECK(is_photo()) at :507) and :513-518 (document ctor CHECK(is_common()) at :517). FileType::Size = 28 and None = 29 (td/td/telegram/files/FileType.h:46-47), so values 28-31 fit typedc.
   * Fix: Before any TDLib call, require raw file_type < FileType::Size. For K=1, then require class in {Document, Secure, Encrypted}. For K=2-5, require get_file_type_class(ft) == Photo. For K=2, also apply the parse whitelist (FileLocation.hpp:244-250). For K=3/4, require ft == ProfilePhoto. Range-check local_type and gen_type (< Size), and reject URL=1 without GEN, INVALID_FREF with K=0, and SAME_* on anchors or after a disallowed kind. Add a fuzz case to the codec test: random bytes and single-byte mutations of valid records must return an error and never abort (run under ASan).

6. **major** (§9 T1 / T3 / T6 (merge gate), §7.12 register_remote hit path)

   * Claim: T1 (offline getRemoteFile driver), T3 (restart_test under stress) and T6 exercise the spill, including the register_remote hit path that reads the FromServer slot bit.
   * Problem: No specified test creates a FromServer node in a real TDLib instance. getRemoteFile registers with FileLocationSource::FromUser. FromServer nodes come only from server objects or a completed upload, and neither exists offline. restart_test's fake_updates writes JSON into the server's tqueue and creates no TDLib file nodes. The dominant production shape for bots is therefore never spilled or restored in-situ by the merge gate. That shape is FromServer with the `state` field omitted by default; its main paths are the cold-slot hit path, which returns other_id without a restore, and merge rules keyed on FromServer. The hit path's new code (is_file_node_from_server_no_access reading bit 1) and the CHECK in restore on the FromServer bit are covered only by the unit codec test.
   * Evidence: td/td/telegram/files/FileManager.cpp:4069 (from_persistent_id → register_remote(..., FromUser, ...)) and :4984 (the only FromServer registration inside FileManager, on upload-full-ok). Hit path :1776-1781. FromServer-dependent merge logic :2222-2234. The prototype driver uses only getRemoteFile (spill/feasibility/proto/driver.cpp:207, 267). /home/user/telegram-bot-api/test/restart/fake_updates.cpp only pushes JSON updates.
   * Fix: Give file-spill-test a test-only path that registers FromServer remote locations of every kind in the real instance, for example send_lambda on the Td actor calling td->file_manager_->register_remote(loc, FileLocationSource::FromServer, ...); the driver links tdcore. Then: (1) spill them; (2) re-register the same locations while they are cold and assert that the returned FileId is equal, that the restores counter did not change, and that file_node_cold did not change; (3) access them and compare to_string(td_api::file); (4) merge FromServer with FromUser nodes while either is cold. State in §9 that T3 exercises about 0 file nodes and is an overhead and regression check only.

7. **minor** (§7.5.3 kind table, row 'photo, source FullLegacy, Legacy or StickerSetThumbnail → 7')

   * Claim: Legacy and StickerSetThumbnail sources go to kind 7 because 'get_file_type is UNREACHABLE for them'.
   * Problem: get_file_type is UNREACHABLE only for Legacy and FullLegacy. For StickerSetThumbnail it returns Thumbnail. Kind 7 cannot represent either type: td::serialize of a Legacy source hits UNREACHABLE, which crashes the encoder and the oracle itself, and parse at version Next-1 rejects both. Live nodes cannot hold these types today (old-version parse converts them; new-version parse rejects them), so the issue is latent.
   * Evidence: td/td/telegram/PhotoSizeSource.cpp:55-63. td/td/telegram/PhotoSizeSource.hpp:19-22 (store(Legacy) is UNREACHABLE) and :186-197 (parse rejects Legacy/StickerSetThumbnail). td/td/telegram/files/FileLocation.hpp:59-97 (old-version conversion).
   * Fix: Before the oracle or the encoder runs, classify Legacy and StickerSetThumbnail sources as ineligible (reject reason 'unsupported'); keep FullLegacy on kind 7. Correct the explanatory text.

8. **minor** (§7.8 / §7.10 cold-store bookkeeping)

   * Claim: open_new_block() 'reuses a free id or grows blocks_'. Compaction does 'b.live--', and commit does 'block.live++'.
   * Problem: blocks_ is a vector. open_new_block() can push_back and reallocate it while compaction holds a ColdBlock& to the source block, or while the spill path holds a reference fetched before the fits-check. The result is a write through a dangling reference (memory corruption that verify cannot see), or a live++ applied to the closed block. Reused block ids must also have count, live, dead_bytes, last_access_bound and the queue links reset, and must leave the queue before reuse.
   * Evidence: §7.2 'vector<ColdBlock> blocks_; // grows only in slices'. §7.8 pseudo-code calls open_new_block() between obtaining the context and the commit. §7.10 interleaves compaction appends with block opening.
   * Fix: Address blocks by index only, and re-fetch blocks_[id] after every open_new_block() or close_open_block(). Or reserve blocks_ capacity before the slice starts (slices only). Specify a reset_block(id) on reuse, and that a block id is removed from the intrusive queue before it is pushed onto free_block_ids_. The stress-mode audit (I4) should also check that no slot points into a free block.

9. **minor** (§7.2 thread budget, N12 ('~FileManager CHECKs that it is clear'))

   * Claim: ~FileManager CHECKs that spill_registered_ is cleared.
   * Problem: A bookkeeping slip, or a teardown path where hangup or tear_down did not run before the object is destroyed, turns into an abort at shutdown. The only cost of a missed unregister is a slightly smaller slice for the other instances on that thread. In the normal close, Td waits for FileManager's tear_down (parent_ reset) before destroying it (Td.cpp:540 after the stop count reaches zero), so the CHECK holds there; I did not verify every abnormal teardown path.
   * Evidence: td/td/telegram/files/FileManager.cpp:5386-5437 (hangup calls stop(); tear_down resets parent_). td/td/telegram/Td.cpp:540 and :610-617.
   * Fix: In ~FileManager, call the idempotent unregister and LOG(ERROR) if it was still registered, instead of CHECK. Keep the CHECK in debug builds and in T1.

10. **minor** (§7.9 oracle content (encryption_key_))

   * Claim: The oracle writes every member, including encryption_key_, using public or serialized forms (the port of rt.cpp).
   * Problem: rt.cpp reads the private FileEncryptionKey::type_ and key_iv_ through '#define private public', which production code cannot do. FileEncryptionKey::store writes only key_iv_, so a production oracle built on td::serialize would miss type_.
   * Evidence: spillspec/core-stage3/rt.cpp:99. td/td/telegram/files/FileEncryptionKey.h:70-73 (store writes key_iv_ only) and :95 (type_ is private).
   * Fix: Oracle: td::serialize(encryption_key_) plus the bytes is_secret() and is_secure(), all public. The mutation test must also cover a type-only change.

11. **minor** (§7.9 guard 'static_assert(sizeof(FileNode) == 464)')

   * Claim: The size holds on LP64 libstdc++, guarded by __GLIBCXX__ and x86_64/aarch64.
   * Problem: With the pre-C++11 string ABI (_GLIBCXX_USE_CXX11_ABI=0, COW strings of 8 B) or with _GLIBCXX_DEBUG containers, the size differs, and the guarded assert breaks the build on such toolchains.
   * Evidence: FileNode holds two std::string members, a vector and an optional of a location that holds strings (td/td/telegram/files/FileManager.h:141-198).
   * Fix: Also require _GLIBCXX_USE_CXX11_ABI == 1 and !defined(_GLIBCXX_DEBUG) in the guard.

12. **minor** (§7.5.4 row 37 (need_load_from_pmc_) and §6.3 / §6.1 (Stage 2 assign))

   * Claim: need_load_from_pmc_ becomes true after register_* at FM.cpp:1712, 1806, 1855. FpIndex insert CHECKs get_remote() == 0.
   * Problem: register_file also sets need_load_from_pmc_ (FM.cpp:1999); this is a citation omission only. assign(key, main_file_id) has no remote-part check, while insert does.
   * Evidence: td/td/telegram/files/FileManager.cpp:1999. §6.1 lists CHECKs for insert only.
   * Fix: Add 1999 to the citation. Add CHECK(file_id.is_valid() && file_id.get_remote() == 0) to FileLocationIndex::assign.

### Confirmed as correct

* Single restore point: get_file_node_raw (td/td/telegram/files/FileManager.cpp:2682-2694) has exactly one caller, FileNodePtr::get_unsafe (:570-573). FileView holds only a ConstFileNodePtr (FileManager.h:394). No FileNode*, FileNode& or pointer-into-node members exist anywhere in td/telegram (grep). Lambdas in FileManager.cpp capture values only.
* No nested eviction: Scheduler::run_timeout (tdactor/td/actor/impl/Scheduler.cpp:565-574) delivers timeouts via send_immediately at loop level, and flush_mailbox (:524-534) is called only from run_mailbox (:536-544). timeout_expired therefore never runs inside another actor's event. Async closures to the loaders copy their location arguments (FileDownloadManager::download takes const& but the closure stores decayed values), so a spill cannot leave them dangling.
* file_nodes_ is written only at the 5 creation sites (1664, 1708, 1795, 1850, 1938) and at merge (2442), plus emplace_back at 4771. Node ids are never reused (4768-4773). FileIds are reused through empty_file_ids_ (4755-4765), but Stage 3 keys everything by node id.
* Creation-site references (auto &node = file_nodes_[id]) stay valid: nothing pushes into file_nodes_ before their last use (register_file's last use at 1999 precedes the merges). A restore writes only its own slot.
* merge: x_node.get() == y_node.get() (2213) restores both nodes. Nothing between 2213 and 2442 can evict. The CHECK at 2416 holds if file_ids_ round-trips exactly. The slot freed at 2442 is necessarily hot. merge never touches the location maps.
* try_forget_file_id (1634-1650) dereferences the node, which restores it, before td::remove(file_ids_). Order-dependent uses of file_ids_ at 3839, 3847 and 5150 confirm that order must be preserved.
* N4: constructors and parse turn '#' into '' (FileLocation.h:244-248; FileLocation.hpp:213-216). FullRemoteFileLocation::delete_file_reference('') sets '#' again (FileLocation.h:331-337) without touching FileNode flags; only FileNode::delete_file_reference (FileManager.cpp:735-754) clears them.
* SYN-5: get_file_type is UNREACHABLE for Legacy and FullLegacy (PhotoSizeSource.cpp:46-64), and the photo constructor calls it (FileLocation.h:501-508).
* SYN-2: dc_id_, file_reference_ and variant_ are private (FileLocation.h:183-188), but get_id, get_access_hash, get_dc_id, get_file_reference, has_file_reference and get_source are public, which suffices for kinds 1-5.
* td::serialize(FullRemoteFileLocation) stores '#' raw and the dc value but not is_external (FileLocation.hpp:189-205), so the oracle's extra is_external term is right. A web dc_id_ cannot be external: DcId::external is used only in DcOptions.h and FileDownloader.cpp (CDN), and parse uses DcId::from_value (DcId.h:43-45).
* Kind-7 decode with log_event::WithVersion<TlParser> at version Next-1 compiles and is CHECK-free on malformed input. FullRemoteFileLocation::parse range-checks the type and sets parser errors (FileLocation.hpp:208-268).
* Bot gate: telegram-bot-api never enables use_file_database (Client.cpp:9849 is commented out; USE_MESSAGE_DATABASE = false at Client.h:127; TdDb.cpp:624-630), so file_db_ is null (FileManager.cpp:1310-1312). keep_exact_remote_location() returns !is_bot (Td.cpp:1126-1128). get_remote() returns nullptr for bots (FileManager.cpp:5349-5354).
* Stage-0 counts: file_id = file_id_info_.size() - 1 - empty_file_ids_.size() and file_node = slots - 1 - deleted_file_node_count_ are exact; 2442 is the only site that empties a slot.
* FileNodePtr::operator bool switched to has_file_node is safe (575-577). The register_remote hit path (1776-1781) keeps the CHECK on a missing node through the accessor.
* Init and close order: OptionManager is created at Td.cpp:1046 before FileManager (1138-1140; register_actor precedes init_actor, so set_timeout_at works there). FileManager is destroyed (Td.cpp:540) only after its tear_down has released parent_, and before OptionManager (586-587). hangup (5386-5431) calls stop() last.
* destroy_on_scheduler(values...) moves the values into a tuple (Scheduler.h:172-176). WaitFreeVector needs only move-construction of T (WaitFreeVector.h:22-28), so the FileNodeSlot with a deleted copy, a noexcept zeroing move and a deleted move-assign compiles and survives inner-vector reallocation.
* Field-table citations checked: local_ready_prefix_size_ sticks (580-583); is_full_alive is cleared on force (3510); 3478 (force-reupload time); 3516 (prefer_small); 5163 (can_search_locally_); 3242/3245 (dirty flags); 2579-2586 (pmc flag); five transfer priorities plus main_file_id_priority_ (FileManager.h:171-178).
* Stage 1a citations are correct: FileInfo lines at 1662/1670, 1706/1715, 1792-1793/1802, 1851/1859, and the dead FileInfo* classes span FileManager.cpp:141-550. Stage 2: the three maps are used only at the §6.3 sites, and outside FileManager.cpp only .size() is read (Requests.cpp:3007). unique_equal agrees with get_unique (PhotoSizeSource.cpp).
* Prototype rerun evidence agrees with the claims: 300k spilled and restored, 150k merges, 0 mismatches, 0 changed ids, clean close (spillspec/evidence-unknowns/proto/run.log).

## Reviewer: critic-implementability

### Verdict

The reports survived, and most of the specification holds up against the code. The single restore point, the timer delivery model, bot gating, node-id non-reuse, the '#' and is_external handling, the FullLegacy crash path, option persistence, the final poll and the patch-split mechanics are all correct. Stage 0, Stage 1a and Stage 2 can be implemented from the document, with one caveat: when 0003 is regenerated at Commit C, the README recipe would silently drop FileLocation.h, so the file list must be given explicitly.

The claim that Stage 3 is 'complete' is overstated. One critical safety gap: verify-on-spill never checks the decoded node id, and the oracle cannot see it. A node-id codec bug would therefore pass verify and turn into a process-wide LOG(FATAL) at the first restore. This contradicts the argument in §7.13 and is a one-line fix.

Several major rules would make an implementer who follows the text crash or fail the merge gate:
- the encode-before-block-rollover ordering, which rejects one node per block rollover and fires verify failures;
- compaction re-pointing through set_cold, which CHECKs on a cold slot;
- unspecified compaction failure paths;
- ColdBlock references kept across blocks_ growth;
- no destructor for the cold store, so every instance close and graceful restart leaks the whole cold tier;
- the K=5 decode with td::unserialize, which does not compile (I demonstrated this);
- no test seam for private FileNode and codec members, although every evidence harness used `#define private public`.

T1 also promises offline coverage the spec itself says is unreachable, and stress mode cannot spill before the first 60-second epoch, which makes T3 vacuous and T6 slow.

All of these can be fixed in the document without new research. Once they are, Stage 3 is implementable with the stated merge gate (T1 and T2 still unwritten) and production gate (Stage-0 data). The disk-tier rejection and the order S0 → 1a → 2 → 3 stand.

Could not verify: performance and latency figures, the T2 memory and time feasibility, collision probabilities, applying 0003 to TDLib 1.8.71, the evidence runs other than the prototype rerun log, and whether PhotoSizeType parsing bounds thumbnail types to 0..127.

### Findings

1. **critical** (§7.9 Verify-on-spill, §7.8 (verify call), §7.13 (decode failure row), §7.10 (compaction))

   * Claim: Verify decodes the stored bytes with the restore routine and compares oracle strings. §7.13 says a node-id mismatch at restore can only come from memory corruption or 'a codec bug that escaped verify (verify decodes the exact stored bytes)'.
   * Problem: Verify never compares the decoded node id with the node id being spilled, and the oracle cannot catch it because FileNode has no node-id member. The call in §7.8 is `verify(open_block_, index, *node)`, so verify is not even given node_id. A bug in node_delta/context tracking passes verify whenever main_delta is still right, and main_delta is independent of the node id for non-anchor records. Example: the context's node_id is not restored after drop_last_record. The record is then committed, and the first access runs restore_file_node, whose `LOG_CHECK(status.is_ok() && decoded_id == node_id)` kills the whole process, i.e. every bot on scheduler 0. The safety argument of §7.13 does not hold as written. The same gap exists in compaction, which reuses the §7.8 path.
   * Evidence: FileNode members: src-pr3/td/td/telegram/files/FileManager.h:141-198 (no node id; spillspec/core-stage3/rt_out.txt layout). Restore LOG_CHECK is in spec §7.11. §7.9 steps 1-3 list only the oracle comparison. §7.5.2: non-anchor main_delta = main - prev.main, so it does not depend on node id.
   * Fix: Change the signature to `verify(block, index, node_id, *node)`. Inside, run `decode_file_node(block, index, tmp, decoded_id)` and require `status.is_ok() && decoded_id == node_id && oracle(*tmp) == oracle(*node)`. Also require `(tmp->remote_.full_source == FromServer) == from_server`. Apply the same check in compaction. Add a codec unit test that deliberately corrupts node_delta and expects verify to fail.

2. **major** (§7.8 Spilling one node (pseudo-code), §7.4 Chains, §7.5.2 Encoder context)

   * Claim: encode(node, kind, open_ctx_, scratch); then `if (!open_block_fits(len)) { close_open_block(); open_new_block(); }`; then append; on verify failure `open_ctx_ = ctx_saved`.
   * Problem: The record is encoded against the chain context and anchor status of the old open block, then appended as record 0 of a new block, which §7.4 says must be an anchor. Its node_delta, main_delta, SAME_REMOTE and SAME_OWNER were computed relative to the old block's last record, so every block rollover produces a record that fails verify. The retry restores `open_ctx_ = ctx_saved`, which is still the old block's context, so the kind-7 retry fails the same way and the node lands in spill_rejected_ permanently. The result is 2 verify_failures per rollover, which breaks the T1 gate (verify_failures = 0), fires the 'any increase' alert, and leaves one node per block hot forever. Compaction reuses this path and has the same problem.
   * Evidence: Spec §7.8 pseudo-code order; §7.4 'Record k is a chain anchor iff k % 16 == 0. An anchor never refers to the previous record'; §7.5.2 node_delta and main_delta have different anchor and non-anchor rules.
   * Fix: Choose the target block and index before encoding. Either (a) check fit with the cap (`open_block_fits(MAX_RECORD_BYTES + 2)`) and open a new block first, or (b) on a misfit, close the block, open a new one, reset open_ctx_ to the anchor state, and re-encode. Pass the target index to encode so it knows whether the record is an anchor. When a record is dropped, restore the context that belongs to the block it was dropped from.

3. **major** (§7.2 FileNodeSlot API vs §7.10 Compaction)

   * Claim: Compaction 're-point[s] the slot with set_cold (FromServer bit unchanged)'; `set_cold(ColdLocator, bool) // CHECK(v_ == 0)`.
   * Problem: The slot API has no transition from cold to cold. set_cold CHECKs that the slot is empty, release_hot CHECKs that it is hot, and operator=(nullptr_t) CHECKs that it is not cold. Following §7.10 literally CHECK-fails on the first compacted record.
   * Evidence: Spec §7.2 declarations; §7.10 compaction bullet list.
   * Fix: Add `void repoint_cold(ColdLocator loc)`: CHECK(is_cold()), keep bits 0-1, replace block and index. Use it in compaction. Add it to the slot tests.

4. **major** (§7.10 Compaction (failure paths))

   * Claim: For each live record: decode, run the normal append + verify path into the open block, re-point, b.live--; at live == 0, free b.
   * Problem: The spec does not say what happens when the re-append fails verify (both kinds) or when malloc of a new block returns NULL in the middle of compacting. §7.8's failure action ('node stays hot, spill_rejected_') does not apply, because the node is cold and its slot still points into b. Plausible implementations either decrement b.live without re-pointing (which breaks I4: b is freed while a slot points into it, then use-after-free or LOG(FATAL) at restore), or retry b in every slice forever (livelock inside the budget, so b is never freed).
   * Evidence: Spec §7.10 and §7.13 (no row for compaction failures); §7.15 I4.
   * Fix: Specify it. On verify failure during compaction, keep the record in b, mark b `uncompactable` and remove it from the queue (b is freed when restores bring live to 0), and count `rejects:compact_verify`. Alternatively, restore the node to hot from the temp decode, decrement b.live and add the node to spill_rejected_. On NULL from malloc, stop the slice and keep the cursor. Add both paths to the I4 audit in T1.

5. **major** (§7.2 Cold store, §7.8 commit, §7.10 compaction)

   * Claim: `vector<ColdBlock> blocks_; // grows only in slices`; compaction and spill append to the open block and update `block.live` / `b.live`.
   * Problem: open_new_block() can push_back into blocks_, which reallocates the vector. Code that holds a `ColdBlock &` to the block being compacted (b), or to the open block taken before the fit check, across the append writes freed memory: `b.live--` or `block.live++` corrupt the heap or the live counts. A wrong live count can free a block that slots still point into (I4), and a later restore then reads freed memory. The spec's own pseudo-code (`b.live--` after the append) invites this.
   * Evidence: Spec §7.2 (`vector<ColdBlock> blocks_`), §7.8 (`block.live++` after a possible open_new_block), §7.10 (`b.live--` after the append path).
   * Fix: Require indices (uint32 block ids) across any call that can open a block, and re-fetch `blocks_[id]` after it. Alternatively, make blocks_ pointer-stable (a StableChunkedVector like the one in Stage 1a). State this rule in §7.2 and cover it with a compaction test that forces blocks_ to grow under ASan.

6. **major** (§7.2 Cold store, §7.13 'Instance close with cold nodes', §8.6)

   * Claim: `char *data = nullptr; // malloc(BLOCK_BYTES)`; cold_store_ is moved into destroy_on_scheduler, and the slot destructor ignores tags.
   * Problem: No destructor of FileNodeColdStore is specified. With raw `char *` members, the implicit destructor leaks every block, i.e. the whole cold tier, on every instance close and graceful restart. Graceful restarts are the fork's memory-release mechanism, so the leak would defeat them. Only LeakSanitizer in the T1 ASan run would catch it.
   * Evidence: Spec §7.2 struct; src-pr3/td/td/telegram/files/FileManager.cpp:1334-1337 (destroy_on_scheduler simply destroys the moved objects); src-pr3/td/tdactor/td/actor/impl/Scheduler.h:172-176.
   * Fix: Specify `~FileNodeColdStore() { for (auto &b : blocks_) { free(b.data); } }`, or hold blocks in an owning type such as unique_ptr with a free deleter. Require T1's ASan run to have leak detection on (ASAN_OPTIONS=detect_leaks=1) and to close 700k cold nodes.

7. **major** (§7.5.5 rule 1 (K = 5) and §7.5.2 (K=5 source:str))

   * Claim: K = 2-5: build the PhotoSizeSource with static constructors for 2-4 and `td::unserialize` for 5.
   * Problem: This does not compile. td::unserialize uses a plain TlParser, and PhotoSizeSource::parse calls `parser.version()`, which TlParser does not have. I checked it: compiling `PhotoSizeSource s; unserialize(s, data);` with the build-pr3 flags fails with "'class td::TlParser' has no member named 'version'". The same code with `log_event::WithVersion<TlParser>` and set_version(Version::Next - 1) compiles.
   * Evidence: src-pr3/td/td/telegram/PhotoSizeSource.hpp:186-197 (parse uses parser.version()); src-pr3/td/tdutils/td/utils/tl_helpers.h:311-316 (unserialize uses TlParser); src-pr3/td/tdutils/td/utils/tl_parsers.h:21-45 (no version()). Test files: scratchpad/spillspec/critic-implementability/unser.cpp (fails), unser2.cpp (compiles).
   * Fix: Decode K=5 the same way as K=7: `log_event::WithVersion<TlParser> p(slice); p.set_version(static_cast<int32>(Version::Next) - 1); source.parse(p); p.fetch_end(); if (p.get_error()) -> decode error`. Also require fetch_end() for K=7, so that trailing bytes are rejected.

8. **major** (§9 codec unit test, oracle mutation test, slot/I4 audit, T1; §7.5.5 rule 6; §7.17)

   * Claim: The codec and oracle are private static members of FileManager, and `#define private public` is forbidden. Tests must mutate every FileNode member, round-trip every kind, audit live counts, and build persistent ids for all kinds (T1, 'pattern of driver.cpp').
   * Problem: No test seam is specified. FileNode's members are private (friends: FileView and FileManager only), the codec, oracle and audit are private, and FileNode::get_persistent_id is private. Every evidence harness (rt.cpp, driver.cpp, fp_diff_prod.cpp) relies on `#define private public`. As written, an engineer cannot write the merge-gate tests without either breaking the stated rule or inventing an API.
   * Evidence: src-pr3/td/td/telegram/files/FileManager.h:133-135 (friends), :141-198 (private members), :203-217 (private get_persistent_id); spillspec/core-stage3/rt.cpp:42 and spill/feasibility/proto/driver.cpp:40 use `#define private public`.
   * Fix: Add to 0003 a `friend class FileManagerTestAccess;` in both FileNode and FileManager, declared in FM.h, and give the test TU a FileManagerTestAccess with static wrappers (encode/decode/oracle/audit_live_counts/make_node/set_member). Alternatively, state explicitly that `#define private public` is allowed in test-only TUs and list which tests use it. Also give T1 a public persistent-id builder, for example via td_api::getRemoteFile together with a test helper that serializes a FullRemoteFileLocation the way get_persistent_id does.

9. **major** (§8.1 Regeneration, §13 Commit C, §4.5 / D-02)

   * Claim: 'Use the README recipe with p=td-patches/0003-file-registry.patch'; Commit C is '0003 regenerated, including FileLocation.h'.
   * Problem: The README recipe takes the file list from the `diff --git` headers of the existing patch. 0003 before Commit C (and the evidence patch) contains only FileManager.cpp and FileManager.h, so regenerating it at Commit C silently drops the FileLocation.h hunks (hash_key / hash_location_key). The developer's tree still builds because td/ is modified locally, but fresh clones, CI and Docker fail to compile FM.cpp. Applying the same recipe to the current 0001 (whose file list includes FM.h) would pull all of 0003's FM.h changes into 0001, and configure would then fail because two patches own FM.h. This is the same trap class as SYN-1 / D-03, applied to an existing tracked file.
   * Evidence: td-patches/README.md 'Updating TDLib' step 3 (files=$(sed -n 's|^diff --git a/\([^ ]*\) .*|\1|p' $p)); spillspec/fork-integration/patchsplit/0003-file-registry.patch headers: FileManager.cpp and FileManager.h only; td-patches/0001-memory-object-counts.patch:336 has the FM.h hunk.
   * Fix: In §8.1 and in the README, give explicit file lists: 0003 = `td/telegram/files/FileManager.h td/telegram/files/FileManager.cpp td/telegram/files/FileLocation.h`, and 0001 = the 18 files without FM.h. Alternatively, start 0001 from evidence patchsplit/0001-new.patch. Add a check (CI or test_docs) that the set of files in each patch equals the ownership table and that the files of different patches do not overlap.

10. **major** (§7.7 / §4.3 timer, D-13 stress mode, §9 T3/T6/T7 and the 30k-node run_all mode)

   * Claim: Stress mode starts a new pass as soon as one ends, with `next_pass_at_ = now`; T3 runs every restart_test scenario 'under spill'; T6 expects file_node_cold > 0 after a poll.
   * Problem: A pass starts only in on_epoch_tick. init_actor arms only the first epoch at start + 60 s and is forbidden to sweep. So even in stress mode nothing spills during the first 60 s of an instance. Most restart_test scenarios finish sooner, so T3 exercises no spill at all (they also create no file nodes). T6 needs at least about 2 minutes (60 s, plus a slice, plus the server's poll period) and becomes flaky without an explicit wait. The 30k-node T1 mode in run_all.sh pays 60 s or more.
   * Evidence: Spec §4.3 'End init_actor with update_access_epoch(); set_timeout_at(access_epoch_start_time_ + ACCESS_EPOCH_DURATION * access_epoch_)'; §7.7 timeout_expired runs on_epoch_tick only when now >= next_epoch_tick_; telegram-bot-api/ClientManager.cpp:217-228 (statistics polled once per TDLIB_STATISTICS_PERIOD).
   * Fix: In stress mode, set next_epoch_tick_ (or a one-off pass start) to init time + 1 s. In T6, poll /metrics until file_node_cold > 0, with a deadline. Have at least one T3 scenario that creates nodes and asserts that spilling happened.

11. **major** (§9 T1 content vs §6.6 item 3)

   * Claim: T1 registers ≥700k nodes covering local, `#url#` and `#file_id#` generate nodes, profile photos, sticker-set thumbnails, web files, legacy ids, 'and merges in register_local'.
   * Problem: §6.6 item 3 itself says the offline driver cannot reach 'the register_local merge after downloads'. register_local with merge_file_id is called only from on_download_ok and on_generate_ok, which need a finished download or generation. The spec gives no recipe for creating local nodes, `#file_id#` nodes or these merges in an offline instance. Uploads started offline keep upload_id_ set, so such nodes are ineligible. An implementer cannot tell which coverage is required for the merge gate.
   * Evidence: src-pr3/td/td/telegram/files/FileManager.cpp:4885 (on_download_ok) and :5042 (on_generate_ok) are the merge callers of register_local; spec §6.6 item 3.
   * Fix: For each node kind, list the exact public request that creates it offline: getRemoteFile with a persistent id for every remote kind including web (offset 0) and FullLegacy; getRemoteFile(URL) for `#url#`. Drop or relocate what cannot be reached offline: the register_local merge and local nodes go to a direct FileManager call made through FileManagerTestAccess inside the Td actor, or to the check-mode canary. Say which nodes are expected to stay ineligible.

12. **minor** (§4.2 / §4.3 Stage-0 sampler; I5)

   * Claim: The sampler reads file_nodes_ directly and never stamps (I5); 'Use the draft's formulas'.
   * Problem: The draft sampler writes `node->last_access_ = access_epoch_` when last_access_ is 0 or in the future, which contradicts I5, and the spec does not ask for the write to be removed.
   * Evidence: scratchpad/s0-patchgen/p0003.diff, get_file_registry_statistics loop ('if (node->last_access_ == 0 || node->last_access_ > access_epoch_) node->last_access_ = access_epoch_;').
   * Fix: Add an S0-12 row: the sampler treats such nodes as idle 0 without writing to them. Add a CHECK-free read-only const path.

13. **minor** (§4.4 TL schema)

   * Claim: The block containing both types and `getFileRegistryStatistics = FileRegistryStatistics;` goes 'after the memoryObjectCounts types near td_api.tl:9800'.
   * Problem: A line placed among the types becomes a constructor, not a function. Functions belong after ---functions---, next to getMemoryObjectCounts (td_api.tl:15793). Only §7.14 hints at two locations. The server's make_object<td_api::getFileRegistryStatistics> would then fail to compile.
   * Evidence: src-pr3/td/td/generate/scheme/td_api.tl:9804-9807 (types), :15793 (getMemoryObjectCounts function); s0-patchgen/p0001-new-parts.diff puts the function at ~15802.
   * Fix: Split §4.4 into the two types (after :9807) and the function (after :15793).

14. **minor** (§7.5.1 `dialog` primitive)

   * Claim: compact.h put_dialog/get_dialog 'is lossless for any int64'.
   * Problem: put_dialog shifts the value left by 2 bits, after a zigzag for negative ids, so the top bits are lost for ids ≥ 2^62 (or |id| ≥ 2^61 negative). Real DialogIds fit, and verify would reject such nodes, so nothing is lost, but the spec's claim is false and the primitive is defined only in an evidence file.
   * Evidence: spill/compression/compact.h:63-75.
   * Fix: Define `dialog` in the spec: tags 0, 1 and 2 for the in-range cases, plus tag 3 followed by a raw64 escape for anything else. Drop the 'any int64' claim.

15. **minor** (§7.5.3 / §7.5.5 decoder and encoder preconditions)

   * Claim: The encoder never calls a function that can CHECK-fail; the K=1 decoder validates get_file_type_class first.
   * Problem: (a) The decoder reads 5 bits (values 0-31), and get_file_type_class is UNREACHABLE for 28-31, so the range must be checked before calling it. (b) Routing Legacy or StickerSetThumbnail sources to kind 7 makes both td::serialize and the oracle call store(PhotoSizeSource::Legacy), which is UNREACHABLE. Live nodes never hold these sources because parse converts them, so this is unreachable today.
   * Evidence: src-pr3/td/td/telegram/files/FileType.cpp:211-252; src-pr3/td/td/telegram/PhotoSizeSource.hpp:12-16 (store Legacy UNREACHABLE); FileLocation.hpp:76-97 (conversion on parse).
   * Fix: Validate `raw < FileType::Size` before get_file_type_class. Make Legacy and StickerSetThumbnail sources ineligible (`rejects:unsupported_source`) instead of kind 7, and check this before encoding or computing the oracle.

16. **minor** (§4.3 optional burst metric)

   * Claim: `idle_access_bursts_max:<21600>` is a counter, the largest burst per poll period.
   * Problem: A per-poll maximum is a gauge. Listed among the counters, the server would accumulate positive deltas of a maximum, which is meaningless.
   * Evidence: Spec §4.3 'Counter idle_access_bursts_max...' vs the counter contract 'monotonic within the instance; the server accumulates deltas'.
   * Fix: Move it to the gauges, reset at each poll, like restore_max_burst_us.

17. **minor** (§7.9 item 6 (oracle mutation test))

   * Claim: The mutation test 'catches a new upstream field that the oracle misses'.
   * Problem: A mutation test can only mutate members it already lists. A new upstream member is caught only by the sizeof static_assert, and only if the size changes; FileNode has no internal padding today, so in practice it does. The rebase checklist is the real guard.
   * Evidence: spillspec/core-stage3/rt_out.txt layout: contiguous offsets 0-459.
   * Fix: Reword it. Add a static_assert on the offset of the last member, or a per-member offsetof list checked against the codec table, as a second guard.

18. **minor** (References and counts in several sections)

   * Claim: Various file:line references and counts.
   * Problem: Stale or inaccurate details: is_full_alive=false is at FM.cpp:3512, not 3510. FileManager's private overrides are at FM.h:1026-1027, not 1021-1024. testlib is test/testlib.py:170-189, not 'testlib.py:160-176'. §6.4 says 'each forget site first rewrites', but register_local forgets at 1727 before rewriting at 1731; this is harmless because there is no next_file_id() in between. §1.2 and the readiness table say '10 fixes', while §4.7 lists 11. §8.1 '14 manager headers, MessagesManager.{h,cpp}' counts MessagesManager.h twice (the 18 files are td_api.tl, 13 other headers, MessagesManager.h/.cpp and Requests.h/.cpp). latency_ab allowances are max(relative, absolute) (latency_ab.py:61-68), not a flat +0.5/+1 ms.
   * Evidence: src-pr3/td/td/telegram/files/FileManager.cpp:3512, 1727-1731; FileManager.h:1026-1027; test/testlib.py:170; td-patches/0001-memory-object-counts.patch (19 diff headers).
   * Fix: Correct the references. Keep the function names next to the line numbers, as the spec already intends.

19. **minor** (§7.7 has_spill_work(), D-14)

   * Claim: The timer re-arms for slices while has_spill_work().
   * Problem: has_spill_work() is never defined. With the spill disabled (D-14) and sparse but non-empty blocks queued, an implementation that counts the queue as work wakes every window forever and walks the queue to find empty blocks.
   * Evidence: Spec §7.7 pseudo-code; D-14.
   * Fix: Define it: (pass running && enabled) || empty-block list non-empty || (enabled && compaction queue non-empty). Keep empty blocks in a separate intrusive list, so freeing them is O(1) per block.

20. **minor** (§7.4 / §7.5.2 format details)

   * Claim: Free space = BLOCK_BYTES - 16 - data_end - 2*(count+2); SAME_REMOTE copies dc, id, access_hash, fref, INVALID_FREF and the dialog fields for K=3/4.
   * Problem: If data_end is an absolute offset (records start at 16), the formula subtracts the header twice. SAME_REMOTE leaves three things open: whether typedc's dc code or the copied dc wins, whether the current h2.INVALID_FREF is ignored, and what the dialog fields are when the previous K is not 3/4. Verify catches a mismatch, but encoder/decoder disagreement would make every SAME_REMOTE record fall back to kind 7 and trip the verify_failures alert.
   * Evidence: Spec §7.4, §7.5.2.
   * Fix: State that data_end is absolute and free = BLOCK_BYTES - data_end - 2*(count+2). State that SAME_REMOTE records still carry typedc for file_type, but with dc code 0 ignored. Allow SAME_REMOTE with K∈{3,4} only after K∈{3,4}, and say the current INVALID_FREF bit must equal the copied one.

21. **minor** (§8.2 configuration)

   * Claim: `--tdlib-file-spill-min-nodes` accepts 0 to 1000000000; empty means 1000; FileManager clamps.
   * Problem: The ClientParameters sentinel for 'not given' versus an explicit 0 is not specified, because message_unload_delay_ uses 0 as 'unset'. The clamp ranges on the TDLib side are not given either.
   * Evidence: telegram-bot-api/ClientParameters.h:121-122 (0 = default convention); spec §8.2.
   * Fix: Use -1 as unset for min_nodes and 0 as unset for delay. Specify the clamps in FileManager: delay ≤ 0 means off, otherwise clamp(delay, 60, 2592000); min_nodes clamp(0, 1e9).

22. **minor** (§4.3 census classes)

   * Claim: `remote_photo_legacy` groups FullLegacy, DialogPhoto*Legacy and StickerSetThumbnailLegacy.
   * Problem: FullLegacy maps to kind 7 (TL record, about 151 B), while the others map to compact kind 5. Grouped together, the census cannot quote record size or coverage, which is its stated purpose (D-15).
   * Evidence: Spec §7.5.3 kind table vs the §4.3 census list.
   * Fix: Add a separate `remote_full_legacy` class, or simply census by the intended kind: `kind:0..5,7`.

23. **minor** (§6.5 and Stage 1a; D-11)

   * Claim: The `bytes:file_ids` formula changes in Stage 2; D-11 documents the change of `file_node`.
   * Problem: The FileIdInfo layout changes in Stage 1a (Commit B), so the draft's `sizeof(unique_ptr<FileIdInfo>) + allocation` formula is wrong from Commit B on. D-11 and METRICS.md also miss two other changes in meaning: `file_id` (recycled ids subtracted) and `remote_file_location` (0 → real count for bots).
   * Evidence: s0-patchgen/p0003.diff add_memory("file_ids", ...); Requests.cpp:3004-3006 today.
   * Fix: Move the file_ids formula change to §5.1 (Commit B). Document all three type changes in METRICS.md.

24. **minor** (§9 build command / run_all.sh)

   * Claim: New targets file-index-test and file-spill-test are added to run_all.sh; the common build command is listed.
   * Problem: run_all.sh builds an explicit target list itself, and the §9 command also omits the new EXCLUDE_FROM_ALL targets. Both lists must be extended, and the ASan build (flags, separate build directory, a full TDLib rebuild) is not described.
   * Evidence: test/run_all.sh:18-19; CMakeLists.txt:172-186.
   * Fix: List the exact run_all.sh change (`cmake --build ... file-index-test file-spill-test`). Add an ASan recipe: `-DCMAKE_CXX_FLAGS=-fsanitize=address` in a separate build directory, plus TELEGRAM_BOT_API_HEAP_SAMPLING=OFF for that build.

### Confirmed as correct

* Single access path: get_file_node_raw (FM.cpp:2682-2694) is called only by FileNodePtr::get_unsafe (FM.cpp:570-573). The only direct file_nodes_[...] accesses are the 5 creation sites (1664, 1708, 1795, 1850, 1938) and the merge free (2442). FileView holds only ConstFileNodePtr (FM.h:394).
* No FileNode* or location pointer is stored outside FileManager (grep over td/telegram). Raw pointers in FM.cpp, e.g. 4110 get_file_object, live for one synchronous call. FileGenerateManager's direct access (FileGenerateManager.cpp:98) runs through send_lambda on the FileManager actor, i.e. on the same thread.
* Timeouts are delivered only from Scheduler::run_timeout → send_immediately(Event::timeout()) inside run_events (Scheduler.cpp:565-584), never nested. set_timeout_at works in init_actor because register_actor precedes init_actor (Td.cpp:1138-1140) and set_actor_timeout_at needs only the ActorInfo (Scheduler.cpp:502-510). FileManager has no timer today.
* Bots have no file DB: the server leaves use_file_database/use_chat_info_database unset and USE_MESSAGE_DATABASE=false (Client.cpp:9792-9795, Client.h:125; TdDb.cpp:624-629). keep_exact_remote_location() = !is_bot (Td.cpp:1126-1128). register_file is reached only from load_from_pmc (FM.cpp:2750), which returns early without file_db_ (FM.cpp:2706-2712).
* Node ids are never reused (next_file_node_id appends, FM.cpp:4768-4773). FM.cpp:2442 is the only site that empties a slot. file_node = slots - 1 - deleted is exact. next_file_id recycles empty_file_ids_ (FM.cpp:4755-4766).
* WaitFreeVector MAX_VECTOR_SIZE = 32758 and it reallocates the last inner vector (WaitFreeVector.h:17-28). The FileNodeSlot noexcept zeroing move plus deleted copy is sufficient for std::vector growth. emplace_back(nullptr) matches FileNodeSlot(std::nullptr_t).
* TD_THREAD_LOCAL is __thread on GCC/Clang (thread_local.h:19-24), so only trivial types can be used. td::unique_ptr static_asserts a complete type on destruction (unique_ptr.h:49), which works for cold_store_ if FileNodeColdStore is defined in FM.cpp.
* HeapSampler never samples alignment > 4 KiB (HeapSampler.cpp:1015) and returns 16-aligned blocks, so the bit-0 tagging of FileNode* is safe. FileManager inherits Td's context (ActorInfo.h:40-41, Td.cpp:1139). Client TDLib instances run on scheduler 0 (Client.cpp:8978-8979).
* sizeof(FileNode)=464, contiguous members, last one at 459, so 4 bytes of tail padding are free (spillspec/core-stage3/rt_out.txt). FileType::Size=28 (FileType.h:17-48), so 5 bits are enough.
* FullRemoteFileLocation::store writes only dc_id_.get_value() (drops is_external_). parse uses DcId::from_value and turns '#' into '' (FileLocation.hpp:197-216); the constructors do the same via check_file_reference (FileLocation.h:244-248). delete_file_reference("") restores '#' (FileLocation.h:331-337). Web dc_id_ is set only by the constructor and parse (FileLocation.h:523, FileLocation.hpp:211). get_dc_id CHECKs !is_web (FileLocation.h:283-286).
* PhotoSizeSource::get_file_type is UNREACHABLE for Legacy and FullLegacy (PhotoSizeSource.cpp:46-64), and the photo constructor calls it (FileLocation.h:501-509). Kind-7 parse with WithVersion<TlParser> at Version::Next-1 handles FullLegacy without get_file_type (FileLocation.hpp:224-232), and the versioned PhotoSizeSource parse compiles (my test unser2.cpp).
* Legacy and StickerSetThumbnail sources can only come from parse, and PhotoRemoteFileLocation::parse converts them (FileLocation.hpp:76-97; private constructor PhotoSizeSource.h:263-265).
* Five transfer priorities plus main_file_id_priority_ (FM.h:174-182). is_uploading includes upload_pause_ (FM.cpp:1106-1108). The cited sites FM.cpp 1662/1670, 1706/1715, 1792-1793/1802, 1851/1859, 1777, 2412, 2442, 2483, 3242/3245, 3478, 3516, 3839/3847, 5150, 5163 and 2579-2586 match. The FileInfo classes span FM.cpp:141-550 and are dead (STORE_FILE_INFO=false, FM.h:651).
* Stage-2 hashing hunk (stages-1-2.diff) hashes offset, file_type, dc value, is_external, then url / id + get_unique / id, which matches the comparators (FileLocation.h:528-540; DcId.h operator==). The FpIndex prototype really uses unsigned __int128 (FileLocationIndex.h:254), so IDX-7 is a real caveat.
* x options are accepted for bots with any value type (OptionManager.cpp:1081-1102), persisted (OptionManager.cpp:388-399) and reloaded at start (:62-77). The server sends setOption before setTdlibParameters (Client.cpp:9770-9800), and Td processes setOption before managers are created (Td.cpp:865-873). updateOption for unknown names is ignored by the server (Client.cpp:10185-10212).
* Final poll: Requests answers via send_closure(Td::send_result) (p0001-new-parts.diff). close_impl does not clear request_set_ (Td.cpp:776-806); clear_requests runs later in Td::clear (Td.cpp:632-640, 667). So a getFileRegistryStatistics sent before close is answered.
* Graceful restart creates a new Client (RESTARTS.md:44-46), so a per-Client last-counter map starts empty for each instance.
* CMake applies patches in name order, skips via `git apply --reverse --check`, and fails on error (CMakeLists.txt:27-41). Current 0001 has 19 files including FM.h. patchsplit/0001-new.patch has 18 files without FM.h. patchsplit/0003 covers FM.cpp and FM.h only.
* test_docs requires METRICS.md to match the declared metrics exactly and documented options to exist (test/test_docs.py). run_all.sh builds its own target list (test/run_all.sh:18-19). restart_test has 18 scenarios (restart_test.py:874-876). latency_ab --config NAME=BINARY[,ARG]... (latency_ab.py:425-430).
* Server line references are accurate: Client.cpp 8825-8839, 8768-8773, 8634-8645, 9776-9786, 18784; ClientParameters.h:121-122; telegram-bot-api.cpp 271-275 and 384-388; BotMetrics.cpp ~242 and 323-327. The metric names used in §10 queries exist (tgbotapi_bot_memory_bytes, tgbotapi_tdlib_restarts_total, tgbotapi_bot_instance_uptime_seconds, tgbotapi_scheduler_max_lag_seconds).
* Prototype rerun evidence (spillspec/evidence-unknowns/proto/run.log): 300k spilled and restored, 0 mismatches, restore p50 954 ns, p99 1993 ns, 0 changed ids or objects after 150k re-registrations, clean close, and file_node=450001 for 300k live nodes (confirms the slot-counting bug).

## Reviewer: critic-performance-ops

### Verdict

From the performance and operations side, most of the specification holds up against the code. I checked the per-thread budget arithmetic, the option reset on every start, the final poll and the accumulation of counters across graceful restarts, the HeapSampler constraints, the interplay with the memory limits, the close order and the allocator guidance. Three findings change the readiness verdicts. (1) Critical: no destructor is specified for the cold store, and ColdBlock holds a raw malloc pointer. Followed literally, every close leaks the whole cold store, and the leaked memory stays charged to the bot, so memory-limit restarts would repeat and leak again. One explicit destructor plus a T1 heap-baseline check fixes it. (2) Major: the Stage-0 statistics sampler, which is not budgeted, blocks scheduler 0 for 1.1-3.6 ms per poll. I measured this on the unmerged draft in a real TDLib instance with 100k-700k nodes. It runs once a minute for every bot with more than 4096 nodes, plus every final poll, and the census and Stage-3 cold decoding would add more. That exceeds the spec's own 1 ms per-event rule, and the Stage-0 gate cannot detect it. Stage 0 is therefore ready only after the sample is bounded (512 samples or incremental sampling, prefetch, exact counters for the cold census) and a measured gate is added. (3) Major: under the given pseudo-code, stress mode starts passes only at 60-s epoch ticks. T1 and T6 become slow, and T3 passes without spilling anything. The rest are minor: metric semantics (a per-poll maximum exported as a counter, reject counters that count per pass, the need to always emit gauges), time-check granularity, Stage-0 thresholds that do not cover the allowed T range, unmeasured RSS growth of C2+ blocks on glibc, no runtime kill switch, the T2 size, and two citation fixes. With these fixes: Stage 0 ready after the sampler bound; Stages 1a and 2 unaffected; Stage 3 ready with caveats once the destructor and the stress-pass rule are added; production enablement still gated on data. Evidence files: $SCRATCH/spillspec/critic-performance-ops/sampler_cost.cpp, $SCRATCH/spillspec/critic-performance-ops/run700k.txt, $SCRATCH/spillspec/critic-performance-ops/run100k.txt.

### Findings

1. **critical** (§7.2 Cold store, §7.13 'Instance close with cold nodes', §8.6 Requirements)

   * Claim: 'The slot destructor ignores tags; cold_store_ goes into the same destroy_on_scheduler call' is enough to close an instance with cold nodes cleanly.
   * Problem: The spec never says who frees the blocks. `struct ColdBlock` holds a raw `char *data = nullptr; // malloc(BLOCK_BYTES)`, and the text frees blocks only inside slices ('free(data), push id to free_block_ids_') when `live == 0`. No destructor for FileNodeColdStore is specified. If the spec is followed literally, `destroy_on_scheduler` destroys the vector<ColdBlock> on the GC scheduler and every block still in use leaks. That is the whole cold store (≈25-45 MiB per 665k records, est.), lost at every graceful restart, logOut/close and shutdown. The leak also feeds back into restarts. The HeapSampler owner is the bot's BotMetrics::heap_owner_, which outlives instances (BotMetrics.cpp:133-139). A free is charged to the allocation owner (HeapSampler.cpp:700-722), and leaked blocks are never freed, so they stay in the bot's `tdlib` part for good. get_restartable_memory (BotMetrics.cpp:194-198) is what `--tdlib-restart-bot-memory-limit-mib` compares (ClientManager.cpp:382-391), so each memory restart would leak again and the bot would keep being restarted. D4 (cold tags deleted by the slot destructor) is rated critical in the register; the matching rule for the store is missing.
   * Evidence: Spec §7.2 ColdBlock definition (raw char*, 'nullptr = free block id'); §7.10 frees blocks only in slices; §7.13 and §8.6 mention only destroy_on_scheduler. FM.cpp:1334-1337 (src-pr3) shows the destructor moves members to the GC scheduler and does nothing else. BotMetrics.cpp:133-147: the heap owner is per bot and persists across Client instances.
   * Fix: Add to §7.2: `FileNodeColdStore::~FileNodeColdStore() { for (auto &b : blocks_) { std::free(b.data); } }` (or `unique_ptr<char, FreeDeleter> data` in ColdBlock), plus a noexcept move constructor if the store is moved by value. Add to T1: after close, heap (mallinfo2 uordblks, or HeapSampler audit bytes) returns to the pre-instance level within 1 MiB, and the ASan run keeps LeakSanitizer enabled (detect_leaks=1). Add to T3/T6: `tgbotapi_bot_memory_bytes{part="tdlib"}` does not grow across 3 graceful restarts of a bot that has cold nodes.

2. **major** (§4.2/§4.3 Stage-0 statistics (4096-slot sampler plus census), §4.8 Stage-0 gate, §7.7 'Upper bound')

   * Claim: Stage 0 makes no behaviour change and is ready; its latency gate is `latency_ab.py` (stamping ≈9 ns). The spill work is bounded at ≤1% per TDLib thread.
   * Problem: The sampler runs `get_file_registry_statistics()` synchronously on scheduler 0 inside the request. It samples up to 4096 random slots (MAX_SAMPLED_FILE_NODES), and every sample is a cache and TLB miss on a registry of hundreds of MB. I measured the unmerged draft (without the census, which adds a busy check with hash lookups per FileId) in a real offline TDLib instance. One poll blocks the thread 1.1-3.6 ms at 700k nodes and ≈1.1 ms already at 100k nodes; getMemoryObjectCounts takes 0.04 ms. This is above the spec's own per-event rule ('about 1 ms of extra blocking per event', §2.3). It happens once a minute for every bot with more than 4096 nodes, plus the new final polls at every close or restart. It is outside the per-thread budget. Polls are spread at N/60 bots per second (ClientManager.cpp:217-228; ClientManager.h:136), so 600 large bots would spend ≈1.4% of scheduler 0 on sampling (est., measured per-poll cost × poll rate), more than the whole 1% sweep budget. The Stage-0 gate cannot see this: latency_ab and restart_test use offline bots with 0 file nodes (spec §1.2, P7). After Stage 3 the census of cold nodes would need record decodes, which costs more again (see the census defect below).
   * Evidence: Driver $SCRATCH/spillspec/critic-performance-ops/sampler_cost.cpp, linked against the Stage-0 draft build spillspec/fork-integration/s0build, single scheduler, taskset, under bench.lock. run700k.txt: getFileRegistryStatistics with cache evicted min 1.149 / p50 1.418 / max 3.585 ms; back to back p50 1.365 ms; getMemoryObjectCounts 0.043 ms. run100k.txt: p50 1.097 ms with cache evicted, 1.072 ms back to back. Draft loop: p0003.diff `for (size_t i = 0; i < check_count; i++) { ... Random::fast_uint64() % slot_count ... file_nodes_[node_id].get() ...}` with check_count = 4096.
   * Fix: Bound the sampler before merging Stage 0. Either (a) set MAX_SAMPLED_FILE_NODES = 512 (≈0.15-0.2 ms, est. by linear scaling) and keep rolling sums over the last 8 polls in TDLib (standard error of the idle share ≤0.8 points); or (b) sample 128 slots per 60-s epoch tick into running accumulators that the poll only reads. In both cases prefetch the next slots and nodes (`__builtin_prefetch` on slot i+8 and node i+4). For Stage 3, keep the cold-node census exact with counters updated O(1) at spill and restore, so the sampler never decodes a record. Add a gate: a Stage-0 driver (sampler_cost.cpp pattern, later the T1 driver) asserts getFileRegistryStatistics ≤0.25 ms p50 and ≤1 ms max at 700k nodes. State in §7.7 that statistics polls are outside the spill budget and give their measured bound.

3. **major** (§7.1 Stress mode, §7.7 on_epoch_tick / pass end / run_spill_slice, §9 T1/T3/T6)

   * Claim: Stress mode 'starts a new pass as soon as one ends' and makes the spill testable (D-13, SYN-7).
   * Problem: The pseudo-code cannot do that. A pass is started only in `on_epoch_tick`, which runs when `now >= next_epoch_tick_`, once per 60 s. `run_spill_slice` only continues a running pass ('3. if enabled and a pass runs: continue the pass'). Setting `next_pass_at_ = now` at pass end therefore starts the next pass up to 60 s later. The first tick comes 60 s after init_actor (`set_timeout_at(access_epoch_start_time_ + 60 * access_epoch_)`, §4.3). The initial `next_pass_at_ = instance_start + delay` (≥600 s through the server) is overridden by stress only if 'In stress mode, next_pass_at_ = now' also covers the initial value, which the text leaves ambiguous. As a result, the T1 cycles (restore, re-spill, compaction) each wait up to 60 s, and the 30k-node T1 mode in run_all.sh adds minutes. T6 needs a pass and then a poll (polls come at login, Client.cpp:9830, and then once per 60 s). T3 passes without spilling anything: restart_test scenarios last seconds, and their offline bots have 0 file nodes (§1.2). The FileManager clamp for directly set options (T1 drives TDLib without the server) is also unspecified, so T1 cannot rely on a short delay.
   * Evidence: Spec §7.7: `if (now >= next_epoch_tick_) { on_epoch_tick(now); ...}`; on_epoch_tick: 'start a pass if none runs, now ≥ next_pass_at_ ... (stress: always)'; pass end: 'In stress mode, next_pass_at_ = now'; run_spill_slice step 3. restart_test scenario durations: test/restart/restart_test.py:742-806 (resources ≈ seconds). Client.cpp:8825-8839 and 9830: poll at login, then via ClientManager every 60 s.
   * Fix: In §7.7, move pass start into a helper called from both on_epoch_tick and run_spill_slice: `if (!pass_running_ && now >= next_pass_at_ && gate_ok) start_pass();`, with at most one new pass per slice. In stress mode set the initial `next_pass_at_ = now` and arm the first slice from init_actor (`set_timeout_in(SPILL_WINDOW)`), still without stamping. Specify the FileManager clamp: delay in [60, 2592000] s, and stress accepts any delay > 0. In §9, call T3 a smoke test (0 nodes), and require in T1 and T6 that `spills > 0` (`tgbotapi_bot_file_node_spills_total > 0` in T6), so neither can pass without spilling.

4. **minor** (§7.12 'The Stage-0 sampler', §4.3 census)

   * Claim: After Stage 3 the sampler uses `slot.hot()`, counts cold slots as idle from the block bound and takes cold sizes from record lengths.
   * Problem: The census (remote kind, file_reference length classes, need_load_from_pmc, file_ids_gt1, nondefault_state, census_bytes) is undefined for cold slots. There are two likely implementations. Census over hot nodes only, scaled by node_count, is biased once 90%+ of nodes are cold. Decoding sampled records costs a chain decode (0.67-0.85 µs p50 each, research_compression.md:28), i.e. up to ≈3.5 ms per poll at 4096 samples (est.). The spec uses the census and `bytes:cold_records / file_node_cold` on the canary to settle record size and coverage (§12.4).
   * Evidence: Spec §7.12 sampler bullets (no census rule for cold slots); §4.3 census definition 'estimated number of nodes with the property, from the same sample'.
   * Fix: Keep cold-census counters exact, incremented at commit (§7.8) and decremented at restore (§7.11) from the encoder's own knowledge (K, INVALID_FREF, fref length class, IDS, NEED_LOAD, string bytes). Export the census as hot (sampled) plus cold (exact), e.g. with a `state` label, and never decode in the sampler.

5. **minor** (§4.3 optional counter, §8.3 metrics)

   * Claim: `idle_access_bursts_max:<21600>` is a counter; `rejects:<reason>` counters show eligibility; `restore_us` and `spill_work_us` are counters.
   * Problem: (1) `idle_access_bursts_max` is a per-poll maximum. Fed into the server's positive-delta accumulation (§4.6), it becomes a meaningless sum of rises between successive maxima. It must be a gauge, like `restore_max_burst_us`. (2) `rejects_[reason]` is incremented for every hot node at every pass (§7.8), so it grows with pass frequency (every max(60 s, delay/32)). It cannot answer 'share of idle nodes that stay ineligible' (§12.4). Whether failing the idle check (condition 9) is counted is also unspecified. (3) If `restore_us` is accumulated per restore as integer microseconds, each ≈1 µs restore truncates to 0 or 1.
   * Evidence: Spec §4.3 'Counter idle_access_bursts_max ... per poll period'; §4.6 'adds only positive deltas'; §7.8 `++rejects_[reason]` per evaluated node; §8.3 counters list.
   * Fix: Make `idle_access_bursts_max` a gauge (reset per poll). Do not count condition 9. Add gauges `ineligible_nodes:<reason>` holding distinct counts from the last completed pass, and keep the `rejects` counters only for one-time events (too_big, verify, no_memory). Accumulate restore and work time as double seconds in TDLib and export the rounded total in µs.

6. **minor** (§7.7 run_spill_slice ('checking Time::now() after every 8 encoded or compacted records and every 256 scanned slots'), 'Upper bound ... overshoot (≤30 µs, est.)')

   * Claim: Overshoot is about one slice (≤30 µs).
   * Problem: 8 spilled records at 1.5-4 µs each (spec est.) is up to 32 µs. A compacted record also needs a chain decode before the spill path (≈1 µs more), so 8 records can take ≈40 µs. 256 scanned hot nodes cost up to ≈18 µs at the measured scattered scan cost of ≈70 ns per node (crit_perf §2.3, scan_run1), plus the rejection checks. A 50 µs minimum slice can therefore run ≈90 µs. The share stays 1% because elapsed time is charged, but the block length, which is what D-07 optimizes, nearly doubles.
   * Evidence: Spec §7.7, §7.16 spill-per-node estimate; spill/results/crit_perf.md:162-166 (pass 6-7.7 ms in allocation order, ≈49 ms scattered per 700k).
   * Fix: Check Time::now() after every encoded or compacted record and every 64 scanned slots. A vDSO clock read (tdutils Time.cpp: Clocks::monotonic) is ≈20 ns against ≥1.5 µs per record. Evaluate the idle check (condition 9) first, so recently accessed hot nodes are rejected cheaply.

7. **minor** (§8.2 option range, §2.4 / §10 go/no-go)

   * Claim: `--tdlib-file-spill-delay-seconds` accepts 600-2592000, and T is chosen from ≥7 days of Stage-0 data.
   * Problem: Stage 0 measures idle shares and idle accesses only at 1 h, 6 h, 1 d and 7 d (IDLE_THRESHOLDS 60/360/1440/10080 epochs). The go/no-go criterion ('idle share ≥0.9 at the candidate T', R(T)) has no data for T = 10-59 min or between thresholds, although the flag allows it. The default `--tdlib-restart-min-uptime-seconds` is 3600 (ClientParameters.h:127), so sub-hour T values are exactly the ones that could beat memory restarts.
   * Evidence: p0003.diff: `constexpr uint32 IDLE_THRESHOLDS[] = {60, 6 * 60, 24 * 60, 7 * 24 * 60};` Spec §8.2 range 600-2592000.
   * Fix: Add 10-min and 30-min thresholds to Stage 0 (two more counters and gauges; the loop in on_file_node_access stays trivial), or restrict the flag to the measured thresholds. Document that T must be a measured threshold.

8. **minor** (§1.3 'RSS on glibc after freeing 392 MiB of nodes +0.0 MiB', §8.4/§8.5)

   * Claim: On glibc, freed node memory stays in the arena and is reused, so RSS stays flat.
   * Problem: The only in-TDLib evidence the spec cites (the rerun, run.log) shows RSS rising after the spill: 453.2 → 502.6 MiB, and 452.7 → 514.2 MiB in proto_erase/run.log. The new store did not reuse the freed node chunks. C2+ 4 KiB blocks have not been measured inside TDLib. If they also fail to land in freed node holes, RSS rises by up to the cold-store size (≈25-45 MiB per 665k records, est.), and the RSS-based `--tdlib-restart-memory-limit-mib` can fire because the spill started.
   * Evidence: spillspec/evidence-unknowns/proto/run.log: 'RSS: before spill 453.2 MiB, after spill 502.6 MiB'; proto_erase/run.log lines 8 and 23 (+55-61 MiB).
   * Fix: T1 records RSS (VmRSS) before the spill, after the spill and after restore with C2+ blocks on glibc, and fails if RSS grows by more than the cold-store bytes plus 10%. In §8.4 state that RSS may rise temporarily by the cold-store size on glibc.

9. **minor** (§4.6 gauges ('Gauges replace the bot's previous values'))

   * Claim: The server replaces the gauge set at every poll; names it does not know are ignored.
   * Problem: If TDLib omits zero-valued gauges (for example census classes or cold bytes before the first spill), the series of a bot disappear and come back from poll to poll. The §10 queries (`sum(...)/sum(...)`) then silently drop bots. FI-22 fixes this for counters only.
   * Evidence: Spec §4.6 callback and families table; FI-22 applies to `idle_node_accesses` only.
   * Fix: Require TDLib to emit the full fixed set of gauge names (zeros included), or have the server export 0 for every known gauge name after the first poll of an instance.

10. **minor** (§10.7 Rollback, §7.13 'Option turned off at runtime', D-14)

   * Claim: Full rollback per bot: option off plus a graceful restart; with the option off at runtime, cold nodes restore lazily.
   * Problem: In production the option cannot be turned off at runtime. Flags are process-wide and parsed once (§8.2 Scope), and setOption is sent only at instance start (Client.cpp:9766-9786). Removing the flag requires a process restart, which closes every instance anyway, so the D-14 path and 'per-bot rollback' are unreachable except in tests. The canary has no kill switch short of restarting the process.
   * Evidence: Client.cpp:9766-9786 sends options only in authorizationStateWaitTdlibParameters; telegram-bot-api.cpp parses flags once.
   * Fix: Either state that Stage-3 rollback is a process restart without the flag (no per-bot path), or add a stat-port switch (like `?restart=`) that sends `setOption("xfile_spill_delay", optionValueEmpty)` to all live clients. FileManager re-reads options at every epoch tick, so spilling stops within 60 s without a restart.

11. **minor** (§9 T2, §7.16 backlog)

   * Claim: T2: 10 Td instances with 300k-700k nodes each on one thread, all draining a backlog; it sets the final constants.
   * Problem: Resource and duration are unspecified. The measured registry is 922 B per file in the prototype driver (run.log), so 3-7M nodes need ≈2.6-6.0 GiB of heap (the host has 15 GiB). Draining 3-7M nodes at 1% of one thread takes 7.5-47 min (est.: 1.5-4 µs per node / 0.01). A test written 'until drained' is impractical, and one written without a fixed window is not comparable between runs.
   * Evidence: run.log: 'heap +263.8 MiB (922.0 B per file)'; spec §7.16 spill per node 1.5-4 µs (est.); free -g: 15 GiB.
   * Fix: Specify T2 as 10 × 300k nodes (≈2.6 GiB), measuring lag over a fixed 5-minute window that starts when all instances become eligible, with spilling off vs on. Record the drain rate (spills/s per thread) as an output.

12. **minor** (§1.4 D-07, §8.5 jemalloc)

   * Claim: D-07: 'the harm follows the block length (crit_perf §2.4)'. §1.3/§8.5: jemalloc default configuration returns 0 MiB.
   * Problem: Two inaccuracies in the citations. crit_perf §2.4 is 'Per-disk table and disk guard'; the block-length evidence is the §2.2 table (10 ms × 1/s fails p99.9 at a 1.12% share, while 1 ms × 10/s passes p99 at 1.14%). And default jemalloc returns nothing only when the process is idle. With allocation activity (the server is never idle), decay_out.txt shows 428 → 294 MiB within 20 s even without background_thread.
   * Evidence: spill/results/crit_perf.md:140-152 (§2.2) and :177 (§2.4 heading); spill/critique-performance-ops/decay_out.txt '== jemalloc default, active ... t=20s RSS 294.2 MiB'.
   * Fix: Cite crit_perf §2.2 in D-07. In §8.5 write: 'default jemalloc: 0 MiB while idle, ≈31% within 20 s when active; background_thread:true: 52% within 10 s'.

### Confirmed as correct

* All TDLib instances run on scheduler 0: Client.cpp:8979-8980 `create_actor_on_scheduler<td::ClientActor>("TdClientActor", 0, ...)`.
* Timeouts are delivered from the scheduler loop and never nested (Scheduler.cpp:565-584 run_timeout → send_immediately(Event::timeout())). set_timeout_at on a registered actor works from another actor's context (Actor.h:63-65; Scheduler.h:308-320). stop() cancels the timer through do_stop_actor → destroy_actor → cancel_actor_timeout (Scheduler.cpp:422-438; Scheduler.h:136).
* TD_THREAD_LOCAL is `__thread` on GCC/Clang (tdutils/td/utils/port/thread_local.h:18-25), so only trivial types work as per-thread budget state.
* Per-thread budget arithmetic in §7.7 holds. For N≤5 active instances, slices of 250/N µs every 25 ms; for N>5, 50-µs slices every 5N ms. The total is ≤250 µs per 25 ms (1%) plus overshoot, with ≤5 wake-ups per window per thread. Time::now() is a cheap vDSO clock read (tdutils Time.cpp).
* Option reset rule is correct. The server sends setOption in authorizationStateWaitTdlibParameters before setTdlibParameters (Client.cpp:9766-9786). Td processes pending setOption before the managers are created (Td.cpp:862-873) and creates FileManager later (Td.cpp:1138-1140). x options persist in the binlog (OptionManager.cpp:388-399), are reloaded at start (62-77) and are accepted with any value type (1081-1102). get_option allocates a string under a lock (418-420). The Client ignores unknown updateOption names (Client.cpp:10185-10215).
* The final poll is needed and works. update_tdlib_statistics returns early during a restart or close (Client.cpp:8825-8827). getMemoryObjectCounts is answered synchronously in Requests (Requests.cpp:2998+). The restart close sets need_close_ = true (Client.cpp:8769-8773), and on_closed → finish_closing → stop() destroys the Client; ClientManager creates a new Client (ClientManager.cpp:190). So per-Client last-counter maps start empty for each instance, and BotMetrics persists (METRICS.md:29-36).
* Polls run once per 60 s per bot, spread over the period (ClientManager.cpp:217-228; ClientManager.h:136 TDLIB_STATISTICS_PERIOD = 60).
* HeapSampler: p = 1 − exp(−(n+16)/interval), weight chunk/p, charged to the owner of the actor context (HeapSampler.h:15-20). Allocations with alignment above 4 KiB are never sampled (HeapSampler.cpp ≈1013, `alignment <= HEAP_PAGE_SIZE`). Frees are charged to the owner recorded at allocation (HeapSampler.cpp:700-722). Context inheritance is at ActorInfo.h:40-42. The heap owner is per bot and survives restarts (BotMetrics.cpp:133-139).
* Memory limits: the RSS limit picks the heaviest bot by heap (ClientManager.cpp:367-380). The per-bot limit compares client+tdlib (BotMetrics.cpp:194-198; ClientManager.cpp:382-391). The minimum uptime default is 3600 s (ClientParameters.h:127). The glibc RSS limitation is already documented (RESTARTS.md:135-136).
* Docker entrypoint maps TELEGRAM_<NAME> to --<name> and maps true to a bare flag (docker/entrypoint.sh:16-33). The image is glibc only (Dockerfile:20-25).
* latency_ab allowances are p99 +0.5 ms and p99.9 +1 ms (test/verify/latency_ab.py:61-68), and per-config arguments are supported (425-430). restart_test has 18 scenarios, and scenario_options is at restart_test.py:497-511. tgbotapi_scheduler_max_lag_seconds exists (METRICS.md:169; ClientManagerMetrics.cpp:141).
* Close order: reset_actor of FileManager (Td.cpp:721) → hangup sets is_closed_ and calls stop() (FM.cpp:5386-5431) → object reset (Td.cpp:540) → OptionManager reset (Td.cpp:586-587).
* Evidence numbers checked: rerun restore p50 0.954 µs / p99 1.993 µs, 0 mismatches (spillspec/evidence-unknowns/proto/run.log). Restore max 39-139 µs without the FlatHashMap erase, with one 644 µs outlier after merges (proto_erase/run.log), consistent with the spec's 'rare 0.1-0.6 ms outliers'. glibc RSS +0.0 after freeing 392 MiB, trim 2.3 MiB in 282 ms, reuse +0.8 MiB (memory/runs/default.txt). jemalloc background_thread 428 → 205 MiB in 10 s (decay_out.txt). Empty timer cost 1.09%/1.57% for 100/1000 actors (tick_out.txt).
* C2 restore latency 0.67/0.85 µs p50 includes decoding the reference chain (research_compression.md:28), so the chain anchors of §7.4 are already priced into the restore estimate.
* Stage-0 draft counters: the server keeps per-threshold last values and adds only positive deltas (server.diff), which matches §4.6.
* Could not verify (not measured anywhere): C2+ restore latency and burst inside TDLib; spill CPU with verify and compaction; T2 budget constants; RSS behaviour of C2+ 4 KiB blocks on glibc; the sampler cost with the full census (only the draft sampler was measured: 1.1-3.6 ms per poll).

## Changelog: version 1 → version 2

| Finding | Decision | Note |
|---|---|---|
| TC-1 (critic-tdlib-correctness, critical): verify never checks the decoded node id; the oracle cannot see it | fixed | Real: FileNode has no node-id member (FM.h:141-198) and non-anchor main_delta is independent of the node id. Verify now requires decode OK, exact consumed length, decoded_id == node_id, FromServer bit and oracle; base_node_id is written at every index-0 append; codec tests for anchors, dropped record 0, non-monotonic ids and a corrupted node_delta (RV-1; §7.4, §7.9, §9, I13). |
| TC-2 (critic-tdlib-correctness, critical): compaction re-points with set_cold (CHECK v_ == 0); compaction failure paths unspecified | fixed | Real by the v1 slot API. Added repoint_cold() (CHECK is_cold, keeps bits 0-1). Failure policy D-21: on verify failure of both kinds or too_big the old record stays live, the block is marked uncompactable and unlisted, compaction_failures counted and alerted; NULL stops the slice; decode failure of a live record is LOG(FATAL) as at restore (RV-3, RV-4; §7.2, §7.10, §7.13). |
| TC-3 (critic-tdlib-correctness, major): no destructor for the cold store; blocks leak at every close | fixed | Real: destroy_on_scheduler only moves values into a tuple and drops it (Scheduler.h:172-176; FM.cpp:1334-1337). Added non-copyable FileNodeColdStore with ~FileNodeColdStore freeing every block; T1 runs under LSan (detect_leaks=1) and checks the heap delta against a control run (RV-6; §7.2, §9, I12). |
| TC-4 (critic-tdlib-correctness, major): K=5 decode via td::unserialize does not compile | fixed | Verified in code (tl_helpers.h:311-316 uses TlParser without version(); PhotoSizeSource.hpp:188 calls parser.version()) and by compiling both variants with the build flags myself: unser.cpp fails with the stated error, unser2.cpp (WithVersion<TlParser>) compiles. K=5 and K=7 now use the versioned parser with fetch_end (RV-7; §7.5.5). |
| TC-5 (critic-tdlib-correctness, major): decoder validations still reach UNREACHABLE/CHECK | fixed | Verified: get_file_type_class is UNREACHABLE for None/Size/default (FileType.cpp:246-250); is_photo() depends on the file type class (FileLocation.h:195-212) and the photo ctor CHECKs it (:507). Added a full validation list before any TDLib call (raw type < Size, class checks, K=2 parse whitelist, reserved values, SAME_* placement, INVALID_FREF rules incl. web, consumed length) and a fuzz test (RV-8; §7.5.5, §9). |
| TC-6 (critic-tdlib-correctness, major): no merge-gate test creates FromServer nodes in a real instance | fixed | Verified: getRemoteFile registers FromUser (FM.cpp:4069); inside FileManager only upload completion registers FromServer (FM.cpp:4984). T1 now registers FromServer locations via register_remote on the Td thread (Td::file_manager_ is public, Td.h:218; register_remote public, FM.h:495) and asserts the cold hit path (same FileId, restores and file_node_cold unchanged) and merges with cold sides; T3 declared a smoke test (RV-9; §9). |
| TC-7 (critic-tdlib-correctness, minor): Legacy and StickerSetThumbnail routed to kind 7 with a wrong explanation | fixed | Verified: get_file_type is UNREACHABLE only for Legacy/FullLegacy and returns Thumbnail for StickerSetThumbnail (PhotoSizeSource.cpp:55-63); store(Legacy) is UNREACHABLE (PhotoSizeSource.hpp:19-22); new-version parse rejects both (:186-197). Both are now ineligible (unsupported_source) before the oracle and encoder; FullLegacy stays kind 7; text corrected (D-20, RV-10). |
| TC-8 (critic-tdlib-correctness, minor): ColdBlock references kept across blocks_ growth; reused ids not reset | fixed | Real by the v1 pseudo-code. Index-only addressing rule with re-fetch after open/close/free, a debug generation assert, reset_block on reuse, unlink before free, and an I4 audit that no slot points into a free block (RV-5; §7.2, I11). |
| TC-9 (critic-tdlib-correctness, minor): ~FileManager CHECK on the budget flag can abort at shutdown | fixed | Accepted: a missed unregister only shrinks other instances' slices. ~FileManager now logs LOG(ERROR) and unregisters on the owner thread; DCHECK in debug builds and T1 (RV-11; §7.2, §7.13). |
| TC-10 (critic-tdlib-correctness, minor): oracle reads private FileEncryptionKey::type_ | fixed | Verified: store writes key_iv_ only (FileEncryptionKey.h:70-73), type_ is private, rt.cpp:99 used private access. Oracle now writes td::serialize(encryption_key_) plus is_secret() and is_secure(); the mutation test covers a type-only change (RV-12; §7.9). |
| TC-11 (critic-tdlib-correctness, minor): sizeof(FileNode)==464 guard breaks on the old string ABI or debug containers | fixed | Accepted; guard now also requires _GLIBCXX_USE_CXX11_ABI and !defined(_GLIBCXX_DEBUG) (RV-13; §7.9). |
| TC-12 (critic-tdlib-correctness, minor): need_load_from_pmc_ citation misses FM.cpp:1999; FpIndex::assign lacks the remote-part CHECK | fixed | Verified FM.cpp:1999 sets need_load_from_pmc_ in register_file. Citation added to §7.5.4 row 37; assign now CHECKs is_valid() and get_remote() == 0 (RV-14; §6.1). |
| IM-1 (critic-implementability, critical): verify never compares the decoded node id; verify is not even given node_id | fixed | Same root cause as TC-1. verify_record now takes (block, index, node_id, from_server, node) and checks status, length, id, FromServer bit and oracle; same check in compaction (RV-1; §7.8, §7.9, §7.10). |
| IM-2 (critic-implementability, major): record encoded before block rollover becomes record 0 of a new block and fails verify twice per rollover | fixed | Real by the v1 §7.8 order. D-26: target (block, index) is fixed before encoding; on misfit the block is closed, a new one opened and the record re-encoded as an anchor; open_ctx_ committed only after verify. Chose re-encode over 1 KiB headroom, which would waste about 25% of each block (est.) (RV-2; §7.8). |
| IM-3 (critic-implementability, major): no cold-to-cold slot transition for compaction | fixed | Duplicate of TC-2 part 1; repoint_cold() added and covered by slot tests (RV-3). |
| IM-4 (critic-implementability, major): compaction failure paths unspecified (I4 breakage or livelock) | fixed | Duplicate of TC-2 part 2; chose the critic's first option (keep record, mark uncompactable, unlist, count) as D-21 because moving a cold node to hot silently changes the tier; uncompactable blocks leave the sparse list so has_spill_work cannot livelock (RV-4; §7.7, §7.10). |
| IM-5 (critic-implementability, major): ColdBlock& held across open_new_block() push_back | fixed | Duplicate of TC-8; index-only addressing with re-fetch; compaction test forces blocks_ growth under ASan (RV-5; §7.2, §9). |
| IM-6 (critic-implementability, major): no FileNodeColdStore destructor | fixed | Duplicate of TC-3; destructor and LSan run specified (RV-6). |
| IM-7 (critic-implementability, major): K=5 td::unserialize does not compile; K=7 should require fetch_end | fixed | Duplicate of TC-4, verified by my own compile; K=7 now also calls fetch_end() and decode rejects trailing bytes (RV-7; §7.5.5). |
| IM-8 (critic-implementability, major): no test seam for private FileNode, codec, oracle and audit | fixed | Verified: FileNode friends are only FileView and FileManager (FM.h:134-135); get_persistent_id is private (FM.h:213-214); evidence harnesses use #define private public. Added friend class FileManagerTestAccess in FileNode and FileManager, defined only in test TUs, with listed wrappers incl. a persistent-id helper (D-19, RV-15; §7.14, §9). |
| IM-9 (critic-implementability, major): README recipe would drop FileLocation.h when regenerating 0003 | fixed | Verified: td-patches/README.md step 3 derives files from the old patch's diff headers; patchsplit 0003 has only FM.cpp and FM.h. §8.1 now gives explicit per-patch file lists, a replacement for the files= line, and a patch-ownership test in run_all.sh (D-24, RV-16). |
| IM-10 (critic-implementability, major): stress mode cannot spill in the first 60 s; T3 vacuous, T6 slow | fixed | Real by the v1 pseudo-code (passes start only in on_epoch_tick). maybe_start_pass() now also runs at slice start; stress sets next_pass_at_ = now and arms the first timeout at +1 s from init_actor without sweeping; T3 called a smoke test; T6 polls /metrics for spills_total > 0 with a 180 s deadline (D-13, RV-17; §7.7, §9). |
| IM-11 (critic-implementability, major): T1 promises offline coverage that public requests cannot reach (register_local merge, local, #file_id# nodes) | fixed | Verified register_local merge callers are on_download_ok (FM.cpp:4885) and on_generate_ok (:5042). T1 now lists per kind how each node is created: getRemoteFile for remote kinds and #url#, and direct public FileManager calls on the Td thread (register_remote FromServer, register_local with merge_file_id, register_generate, merge); expected-ineligible set stated (RV-18; §9). |
| IM-12 (critic-implementability, minor): draft sampler writes last_access_ (contradicts I5) | fixed | Verified in p0003.diff ('if (node->last_access_ == 0 \|\| node->last_access_ > access_epoch_) node->last_access_ = access_epoch_;'). New S0-12: count as idle 0, never write; I5 extended to 'never write' (RV-19). |
| IM-13 (critic-implementability, minor): getFileRegistryStatistics placed among the types in td_api.tl | fixed | Verified: types end at td_api.tl:9807, ---functions--- at :11290, getMemoryObjectCounts at :15793. §4.4 split into types after :9807 and function after :15793; §7.14 updated (RV-20). |
| IM-14 (critic-implementability, minor): compact.h dialog primitive is not lossless for any int64 | fixed | Verified compact.h:63-75 shifts left by 2 without an escape. §7.5.1 now defines dialog with tags 0-2 and a tag-3 raw64 escape; codec test includes extreme ids (RV-21). |
| IM-15 (critic-implementability, minor): decoder must range-check raw file type; Legacy/StickerSetThumbnail via kind 7 crash store/oracle | fixed | Duplicate of TC-5 and TC-7; both fixes applied (RV-8, RV-10). |
| IM-16 (critic-implementability, minor): idle_access_bursts_max listed as a counter | fixed | A per-poll maximum is a gauge; renamed idle_access_burst_max:21600 and moved to gauges, reset per poll (RV-22; §4.3). |
| IM-17 (critic-implementability, minor): mutation test cannot catch new upstream members | fixed | Correct. Reworded; added a layout test (contiguous member offsets ending at 464, verified there is no internal padding per rt_out.txt) as a second guard next to the sizeof assert; rebase checklist stays primary (RV-23; §7.9, §9). |
| IM-18 (critic-implementability, minor): stale references and counts | fixed | Checked each: is_full_alive=false is at FM.cpp:3513 inside 'if (force)' at 3512 (the critic's 3512 and v1's 3510 were both off), cited as 3512-3513; overrides at FM.h:1026-1027; testlib Server.start at test/testlib.py:170-189; §6.4 forget/rewrite order reworded; fix count now 15; 0001 = td_api.tl + 14 friend headers (incl. MessagesManager.h) + MessagesManager.cpp + Requests.{h,cpp} = 18 files; latency_ab allowances are the larger of relative and absolute (latency_ab.py:61-68). Also corrected merge to FM.cpp:2193 and try_forget_file_id to 1633 (RV-24). |
| IM-19 (critic-implementability, minor): has_spill_work() undefined | fixed | Defined in §7.7; empty and sparse blocks kept in separate intrusive doubly linked lists so freeing is O(1) and a disabled spill only frees empty blocks (RV-25). |
| IM-20 (critic-implementability, minor): free-space formula double-counts the header; SAME_REMOTE details open | fixed | data_end declared absolute; free = BLOCK_BYTES - data_end - 2*(count+2). SAME_REMOTE: typedc still carried with dc code 0 ignored, K in {3,4} only after K in {3,4}, INVALID_FREF must equal the copied bit, K trailers still written (RV-26; §7.4, §7.5.2). |
| IM-21 (critic-implementability, minor): option sentinels and FileManager clamps unspecified | fixed | Verified the message_unload_delay_ convention (ClientParameters.h:120-121, 0 = default). §8.2 now specifies delay 0 = off, min_nodes -1 = unset, server ranges, and FileManager clamps (delay [60, 2592000], min_nodes [0, 1e9], wrong types treated as absent) (RV-27). |
| IM-22 (critic-implementability, minor): census groups FullLegacy (kind 7) with kind-5 sources | fixed | Census classes now follow the kind classifier: remote_photo_other (kind 5), remote_full_legacy, remote_web, remote_other (kind 7), remote_external_dc, remote_unsupported_source (RV-28; §4.3). |
| IM-23 (critic-implementability, minor): bytes:file_ids formula wrong from Stage 1a; file_id and remote_file_location meaning changes undocumented | fixed | Formula change moved to §5.1 (Commit B); D-11, S0-7 and METRICS.md now cover all three type changes (RV-29). |
| IM-24 (critic-implementability, minor): run_all.sh target list and ASan recipe missing | fixed | Verified run_all.sh:18-19 builds an explicit list. §9 gives the extended cmake --build line, the new test invocations and an ASan recipe with a separate build directory and TELEGRAM_BOT_API_HEAP_SAMPLING=OFF (CMakeLists.txt:165); marked not tried (RV-30). |
| PO-1 (critic-performance-ops, critical): cold store leaks at every close and stays charged to the bot, feeding repeated memory restarts | fixed | Same fix as TC-3, plus the T1 heap-baseline check and LSan. The proposed T3/T6 check that tgbotapi_bot_memory_bytes{part="tdlib"} does not grow across restarts was not adopted: with the default 64 KiB interval, sigma ~ sqrt(64 KiB x memory) (METRICS.md:205-214) is hundreds of KiB, far above the 4 KiB store a T6 bot builds, so the check could not detect the leak; T1's deterministic mallinfo2 comparison covers it (RV-6). |
| PO-2 (critic-performance-ops, major): Stage-0 sampler blocks scheduler 0 for 1.1-3.6 ms per poll | fixed | Verified the evidence (run700k.txt p50 1.37-1.42 ms, max 3.59 ms; run100k.txt p50 1.07-1.10 ms) and the draft loop (4096 samples). D-18: 256 samples per 60-s epoch tick with prefetch, 16-tick ring (same 4096-sample precision), poll O(1); cost est. <=0.15 ms per tick; new gate <=0.25 ms p50 / 1 ms max at 700k nodes; Stage 0 verdict lowered to ready-with-caveats (RV-31; §4.3, §4.8). |
| PO-3 (critic-performance-ops, major): stress mode starts passes only at 60-s ticks; T1/T6 slow, T3 passes without spilling | fixed | Duplicate of IM-10; also specified the FileManager clamp so T1/T2 can set short delays directly, and spills > 0 requirements in T1 and T6 (RV-17). |
| PO-4 (critic-performance-ops, minor): census undefined for cold slots (biased or expensive) | fixed | Exact cold census counters updated at commit and restore from census_classes(); compaction leaves them unchanged; the sampler never decodes; gauges = sampled hot estimate + exact cold, plus census_cold:<class> (RV-32; §7.12). |
| PO-5 (critic-performance-ops, minor): burst max as counter; rejects counted per node per pass; integer-us truncation | fixed | Burst max is a gauge (RV-22). D-23: ineligibility published as per-pass gauges ineligible_nodes:<reason> (idleness not counted); counters only for one-time events (verify, too_big, no_memory, compaction failures); too_big nodes go to spill_rejected_ so they are not re-encoded every pass; times accumulated as double seconds and exported rounded (RV-33; §7.6, §7.11, §8.3). |
| PO-6 (critic-performance-ops, minor): time checks every 8 records / 256 slots allow ~90 us slices | fixed | Arithmetic is right. Time is now checked after every encoded or compacted record and every 64 scanned slots, the idle check runs first; overshoot bound restated as about one record or 64 slots, <=10 us (est.) (RV-34; §7.6, §7.7). |
| PO-7 (critic-performance-ops, minor): Stage-0 thresholds do not cover T between 10 and 59 min | fixed | Verified IDLE_THRESHOLDS {60, 360, 1440, 10080} in p0003.diff and the flag range 600-2592000. Added 10-min and 30-min thresholds; go/no-go evaluated at the smallest measured threshold >= T (D-25, RV-35). |
| PO-8 (critic-performance-ops, minor): RSS rose after the prototype spill in TDLib; C2+ blocks unmeasured | fixed | Verified rerun run.log:15 (453.2 -> 502.6 MiB with the 80 MiB RAM arena) and :33 (+0.1 MiB file backend). §8.4 now states RSS may rise temporarily by up to the cold-store size; T1 records VmRSS and gates after-spill RSS <= before + cold bytes x 1.1 + 8 MiB. Stays open-test (RV-36). |
| PO-9 (critic-performance-ops, minor): zero-valued gauges omitted, series disappear | fixed | S0-15: TDLib emits the full fixed gauge set including zeros, and the server exports 0 for known names after the first poll (RV-37; §4.3, §4.6). |
| PO-10 (critic-performance-ops, minor): no runtime kill switch; per-bot rollback unreachable | fixed | Verified options are sent only in authorizationStateWaitTdlibParameters (Client.cpp:9766-9786) and flags are parsed once. Rollback text corrected to process/shard restart (D-22); a stat-port switch that sends setOption(xfile_spill_delay, empty) is an optional owner decision; D-14 reachable in tests or with that switch (RV-38; §7.13, §8.2, §8.6, §10). |
| PO-11 (critic-performance-ops, minor): T2 resources and duration unspecified | fixed | T2 fixed at 10 x 300k nodes (~2.6 GiB at the measured 922 B per file, run.log:11), xfile_spill_delay = 60 set directly, lag over a fixed 5-minute window from eligibility, off vs on, drain rate as output (RV-39; §9). |
| PO-12 (critic-performance-ops, minor): D-07 cites crit_perf §2.4; jemalloc default 'returns 0 MiB' is only true when idle | fixed | Verified crit_perf.md headings (§2.2 at :140 is the block-length table, §2.4 at :177 is the disk table) and decay_out.txt (default active 428 -> 294 MiB at 20 s). D-07 now cites §2.2 with the two rows; §1.3 and §8.5 give idle and active jemalloc figures (RV-24). |

## Blocking issues listed at the end of the revision

* Stage 3 merge: T1 (file-spill-test with FromServer nodes, LSan close-with-cold-nodes, heap-baseline and RSS checks, live-count audits) and T2 (10 x 300k lag bench) are not written or run yet; C2+ restore latency, per-event burst, spill CPU with verify and compaction, and RSS growth of 4 KiB blocks on glibc are unmeasured inside TDLib.
* Stage 3 merge: the codec unit, fuzz, oracle mutation, layout and slot tests must exist and pass (verify_failures = 0, compaction_failures = 0).
* Stage 3 production: at least 7 days of Stage-0 production metrics are needed to confirm the idle share (>=0.9) and choose T against instance uptime, followed by a canary shard.
* Stage 0 merge: the bounded epoch-tick sampler (D-18) must pass its cost gate (<=0.25 ms p50, <=1 ms max per tick at 700k nodes); the current draft sampler measured 1.1-3.6 ms per poll.
* Environment: the research trees (src-pr3 with server.diff applied, hybrid build-pr3) are not valid baselines; implementation and verification must start from a clean checkout (EU-1, EU-2/SYN-8).

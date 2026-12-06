# Stage 3 (cold RAM tier): implementation spec, checked against the code (label core-stage3)

Tree: `src-pr3` = fork master + TDLib bc9c263 + td-patches 0001 and 0002. Line numbers below refer to that tree. `FM.cpp`/`FM.h` mean `src-pr3/td/td/telegram/files/FileManager.{cpp,h}`. "S0 draft" means the unmerged diffs in `s0-patchgen/` (not applied in src-pr3). "(est.)" marks an estimate. Everything else was read in the code or measured by me.

Evidence directory: `$SCRATCH/spillspec/core-stage3/`:
* `rt.cpp`: a round-trip harness on real `td::FileNode` objects. It runs 22 crafted nodes through (a) the prototype's record (`proto_record.inc`, copied verbatim from `spill_proto.inc`) and (b) `compact.h` C2 in block mode, using the obvious FileNode<->Rec mapping. Each result is compared with an exact per-member oracle.
* `rt_out.txt`: FileNode layout and the round-trip table.
* `bench_out.txt`: cost of the verify oracle.
* Build: `source spill/memory/flags.sh; g++ $CXXFLAGS -w rt.cpp -o rt $LIBS` (build-pr3 static libs). The benchmark ran under `flock .../arch/bench.lock taskset -c 2`.

---

## 0. Verdict

**Stage 3 can be implemented now, from this spec plus the S0 draft. It cannot be implemented from the earlier reports alone.**

The core mechanism holds against the code:
* one restore point;
* no eviction inside synchronous code;
* tagged slots;
* merge restores both sides first.

The record specification in the reports is **not complete**. I checked it against the current FileNode member list and ran real FileNodes through it:

* **compact.h C2 (the format the design chose) does not round-trip.** Lost or changed in the measured runs:
  * `file_ids_` order (main id moved to the front);
  * `expected_size_` whenever `size_ != 0`;
  * 13 node fields: download offset, limit and prefix, the dirty flags, `can_search_locally_`, `need_reload_photo_`, `need_load_from_pmc_`, `pmc_changed_flag_`, `info_changed_flag_`, `upload_prefer_small_`, `ignore_download_limit_`, `last_successful_force_reupload_time_` and `upload_pause_`;
  * it cannot express 5 of the 7 photo-source kinds that live nodes hold: FullLegacy, DialogPhotoSmallLegacy, DialogPhotoBigLegacy, StickerSetThumbnailLegacy and StickerSetThumbnailVersion.
  * A typical bot node right after `register_remote`, with `need_load_from_pmc_ = true` (FM.cpp:1806), already fails.
  * Verify-on-spill would catch every one of these, so they are not silent corruption. But with plain C2 most nodes would never spill.
* **The prototype's TL record round-trips every member except the invalid-file-reference marker "#".**
  * `FullRemoteFileLocation::parse` turns "#" into "" (FileLocation.hpp:215), and so do the photo and document constructors (FileLocation.h:245).
  * Measured: the persistent file_id of such a node changes after the round trip.
* **The fix** is a production record "C2+" (§2.4): C2 plus an explicit `file_ids_` vector, the node flags and the download state, extra photo-source kinds and a TL fallback. It is guarded by a verify-on-spill that compares an exact per-member oracle (§6).

With the resolutions here, every defect in crit_tdlib.md and every Stage-3 item of crit_perf.md is closed or turned into a metric or gate (§8). No remaining unknown blocks correctness. The unknowns that remain concern the size of the saving (production record size, cold share) and the restore latency per event. Stage 0 metrics and the acceptance tests settle them.

Effort (est.):
* 800-1,100 production lines in FileManager.{h,cpp} plus one new header included only by FM.cpp (no CMake change);
* 400-600 lines of tests;
* 30-40 existing lines touched (§3).

---

## 1. FileNode members and how each is handled

The layout was measured (`rt_out.txt`):
* sizeof(FileNode) = 464, alignof 8.
* The last member, `ignore_download_limit_`, is at offset 459.
* The S0 draft's `uint32 last_access_` fits at offset 460, so the size stays 464.
* Add `static_assert(sizeof(FileNode) == 464)` to catch upstream additions.

Legend:
* **R**: stored in the record.
* **Z**: required zero, empty or false by eligibility; not stored; restored to the default.
* **B**: rebuilt at restore.

"C2" and "proto" columns: does the field round-trip in compact.h C2 / in the prototype record? Rows L.. refer to the cases in rt_out.txt.

| # | Member (FM.h line) | Handling | C2 | proto | Note |
|---|---|---|---|---|---|
| 1 | `local_` (141) | R if Empty or Full; Partial → ineligible | Full ok | ok | path via prefix tokens; mtime raw 64-bit |
| 2 | `upload_id_` | Z | n/a | Z | active upload |
| 3 | `download_offset_` | R (varint, omitted if 0) | **lost** (L22) | ok | stays set after getFile |
| 4 | `private_download_limit_` | R | **lost** (L22) | ok | |
| 5 | `local_ready_prefix_size_` | R | **lost** (L22) | ok | not reset when local goes Partial→Full (recalc returns early, FM.cpp:580-583) |
| 6 | `remote_.partial` | Z | n/a | ok* | *TL drops `PartialRemoteFileLocation::ready_size_` (FileLocation.hpp store); moot, ineligible |
| 7 | `remote_.full` | R: kind + fields + raw file_reference **including "#"** | partial (5 kinds missing, L06-L10; "#" lost by a constructor decoder, L15) | "#" lost (L15) | see §1.1 |
| 8 | `remote_.is_full_alive` | R (default: true if full, else false) | ok | ok | false while full happens after a forced re-upload (FM.cpp:3510) |
| 9 | `remote_.full_source` | R (default: FromServer if full, None if not) + copy in slot bit1 | ok | ok | written only at FM.cpp:126, 690, 697 |
| 10 | `download_id_` | Z | | Z | |
| 11 | `generate_` | R | ok | ok | `#url#` flag |
| 12 | `generate_id_` | Z | | Z | |
| 13 | `size_` | R | ok | ok | |
| 14 | `expected_size_` | R (mode: 0 / ==size / explicit) | **lost when size≠0** (L17) | ok | `register_remote(..., size, expected_size())` passes both |
| 15 | `remote_name_` | R (empty / canonical / literal) | ok | ok | canonical only if the exact string matches |
| 16 | `url_` | R (empty / ==generate path / literal) | ok | ok | |
| 17 | `owner_dialog_id_` | R | ok | ok | |
| 18 | `encryption_key_` | Z (empty) | n/a | ok | passport and secret files stay hot |
| 19 | `pmc_id_` | Z (0) | n/a | ok | always 0 without a file DB (FM.cpp:1311-1313; Client.h:125 `USE_MESSAGE_DATABASE=false`, so TdDb.cpp:625-630 does not force one) |
| 20 | `file_ids_` | R: **ordered vector**, position of main, deltas from main | **order lost** (L16) | ok | order is used: `file_ids_[0]` FM.cpp:3839/3847, `.back()` FM.cpp:5150, append FM.cpp:2412 |
| 21 | `main_file_id_` | R (zigzag delta from node id); remote part must be 0 | ok (as key) | ok | the remote part is 0 in every node: every constructor caller passes `next_file_id()` |
| 22 | `last_successful_force_reupload_time_` | R (raw 8 B if the bit pattern ≠ -1e10) | **lost** (L19) | ok | set at FM.cpp:3478 |
| 23 | `upload_pause_` | **Z (decision; the design said R)** | lost | ok | `is_uploading()` is true while set (FM.cpp:1106-1108); cleared by cancel_upload, delete_partial_remote_location and resume_upload. Treated as an in-flight upload; counted |
| 24-28 | upload, download, generate, generate_download and generate_upload priorities (169-175) | Z | | Z | the **five** transfer priorities |
| 29 | `main_file_id_priority_` (176) | R (default: full ? 1 : 0) | ok | ok | 1 for remote nodes (FM.cpp:1799); so "all six priorities 0" was wrong |
| 30-31 | `is_download_offset_dirty_`, `is_download_limit_dirty_` | R (flags) | **lost** (L22) | ok | cleared only in run_download (FM.cpp:3242/3245) |
| 32 | `get_by_hash_` | R (flag) | lost | ok | never set to true in this tree (only FM.cpp:5117 sets false) |
| 33 | `can_search_locally_` (default **true**) | R (inverted flag) | **lost** (L18) | ok | set false at FM.cpp:5163 |
| 34 | `need_reload_photo_` | R | lost | ok | FM.cpp:5130 |
| 35 | `is_download_started_` | Z | | Z | |
| 36 | `generate_was_update_` | Z | | Z | |
| 37 | `need_load_from_pmc_` | R | **lost** (L21) | ok | true after register_* (FM.cpp:1712/1806/1855/1999) until the first get_sync_file_node (FM.cpp:2709) |
| 38 | `pmc_changed_flag_` | R | **lost** (L20) | ok | cleared only if `need_pmc_flush()` (FM.cpp:2579-2586); stays true forever for generate-only or local-only nodes |
| 39 | `info_changed_flag_` | R | lost | ok | |
| 40-41 | `upload_was_update_file_reference_`, `download_was_update_file_reference_` | Z | | Z | |
| 42 | `upload_prefer_small_` | R | lost | ok | FM.cpp:3516 |
| 43 | `ignore_download_limit_` | R | lost | ok | |
| 44 | `last_access_` (S0) | B: set from the block's spill epoch at restore, then stamped | n/a | n/a | gives the idle counters a lower bound |
| — | vector capacity of `file_ids_`, string capacities | B (memory only) | | | |

### 1.1 Location variants

| Variant | Live in bot nodes? | C2 | C2+ handling |
|---|---|---|---|
| Common (documents, video, audio, stickers; Secure without a key) | yes, most | ok (RK_Common) | compact |
| Photo / Thumbnail source (`file_type` = source file_type; Photo, Thumbnail, PhotoStory, SelfDestructingPhoto) | yes | ok if `thumbnail_type` ≤ 255 and the source type equals the location type | compact; otherwise TL fallback |
| Photo / DialogPhotoSmall and Big | yes (profile photos) | ok | compact |
| Photo / FullLegacy, DialogPhotoSmallLegacy, DialogPhotoBigLegacy, StickerSetThumbnailLegacy | yes: old persistent file_ids that bots still send (`from_persistent_id_v2/v3/v23`) | **unrepresentable** (L06-L09) | compact "photo-other" kind: source type byte + fields (volume_id, local_id, secret, dialog, set id or access hash) |
| Photo / StickerSetThumbnailVersion | yes (getStickerSet thumbnails) | **unrepresentable** (L10) | photo-other: set id, set access hash, version |
| Photo / Legacy, StickerSetThumbnail (offsets 0, 4) | not constructed outside parse of old versions; PhotoSizeSource.hpp:188-197 rejects storing them | n/a | TL fallback; it fails to parse, so verify rejects and the node stays hot |
| Web (url, access_hash; dc empty; no file_reference) | rare | ok | compact; a web location with a file_reference or a nonzero dc uses the TL fallback (`get_dc_id()` CHECKs `!is_web()`, FileLocation.h:276-279) |
| Any location with `file_reference_ == "#"` (after delete_file_reference) | yes, after FILE_REFERENCE errors (FM.cpp:5150) | stored raw, but **lost** by a constructor-based decoder | flag; decode with an empty reference, then `FullRemoteFileLocation::delete_file_reference("")`, which sets "#" (FileLocation.h:331-337) without touching node flags |
| DcId with `is_external_` | never in nodes: the only external DcIds are DcOptions and the CDN id in FileDownloader.cpp:91 | dropped | ineligible if set (check in the encoder) |
| local Full | yes (`--local` downloads and uploads) | ok | compact: prefix tokens built from the instance's files and temp dirs; literal fallback |
| local Partial | in flight | n/a | **ineligible** (its `ready_size_` is not serialized either) |
| generate (`#url#`, `#file_id#`, `#mtime#` conversions) | yes (url uploads, copy_file_id) | ok | compact |
| remote partial | in flight | n/a | ineligible |
| encryption key | passport / secret | n/a | ineligible |

### 1.2 Eligibility (checked by the sweep, reading the slot directly)

`can_spill(node, node_id)` holds when all of these hold:
1. `upload_id_ == download_id_ == generate_id_ == 0`.
2. The five transfer priorities are 0. `main_file_id_priority_` is not checked.
3. `!is_download_started_ && !generate_was_update_ && !upload_was_update_file_reference_ && !download_was_update_file_reference_`.
4. `!upload_pause_.is_valid()`.
5. `local_.type() != Partial`, `remote_.partial == nullptr`, `encryption_key_.empty()`, `pmc_id_.empty()`.
6. Every FileId in `file_ids_` has remote part 0. `main_file_id_` is in `file_ids_`. None of them is in `file_download_requests_`, `file_upload_requests_` or `pending_user_file_downloads_` (FM.h:841, 857, 868).
7. If the remote location exists, its dc is not external.
8. `node_id` is not in `spill_rejected_`.
9. Idle: `access_epoch_ - last_access_ >= delay_epochs`.
10. The encoded record is ≤ `MAX_RECORD_BYTES` (1024). This bounds `file_ids_` and the string lengths (D7).

Feature gate per instance: `!file_db_ && !context_->keep_exact_remote_location()` (bots: Td.cpp:1126-1128), plus the option enabled.

What eligibility leaves out: queries whose node fields were already zeroed by `do_cancel_*` (FM.cpp:2162-2191) stay in `download_queries_`, `upload_queries_` and `generate_queries_` until the manager calls back. That is harmless in the RAM tier: `finish_*_query` and `on_*_error_impl` restore the node transparently.

### 1.3 Record format "C2+" (what must be in it)

Block:
* `BLOCK_BYTES = 4080`: one glibc 4 KiB chunk (est.).
* Header 16 B: {format u8, flags u8, count u16, used u16, reserved u16, base_node_id u32, spill_epoch u32}.
* Records grow upward from byte 16. `u16 offsets[count+1]` grow downward from the end (a slotted page), so the open block is readable at any time.

Record:
* **node id:** zigzag delta from `base_node_id` at chain anchors, from the previous record otherwise. The C2 benchmark never decoded ids (bench2.cpp:271 overwrites `file_id` from outside). Compaction and the restore check need them.
* **Chains:** a chain anchor at least every 16 records. compact.h's `encode` does not enforce it; bench2.cpp:228 does. The anchor bounds a restore to decoding ≤16 records.
* **Head byte:** remote kind (0 none, 1 common, 2 photo-thumbnail, 3 dialog small, 4 dialog big, 5 web, 6 photo-other + source byte, 7 TL fallback), local-full bit, generate bit, owner bit, has-extension bit.
* **Same-as-previous byte:** remote identity and owner, only inside one chain, as in C2.
* **Type/dc byte:** as in C2 (5-bit file type; `static_assert(FileType::None < 32)`: Size = 28, None = 29).
* **Remote fields:** raw file_reference, a "#" flag, id, access_hash, source fields. For TL fallback: `td::serialize(FullRemoteFileLocation)` bytes.
* local, generate, owner, remote_name and url as in C2. `expected_size` is a 2-bit mode.
* `main_file_id` as zigzag(main − node_id).
* `file_ids_`: if not exactly {main}: count, index of main, then the others in order as zigzag deltas from main.
* **Extension, present only when non-default:**
  * a node-flags varint: two dirty flags, get_by_hash, !can_search_locally, need_reload_photo, need_load_from_pmc, pmc_changed, info_changed, upload_prefer_small, ignore_download_limit;
  * download state: offset, limit, local_ready_prefix_size;
  * the force-reupload time as raw 8 B;
  * `full_source`, `is_full_alive` and `main_prio` when they differ from their conditional defaults.

Size: C2 measured 35.2 B/rec on synthetic data, in order. C2+ adds about 1-2 B for the node id and main id and ≤1 B for flags: about 37-38 B ordered (est.), and 41-49 B with 10-30% of records out of order (C2 measured 39.2 / 46.9). The default of `need_load_from_pmc_` should be the majority value from the Stage-0 census.

Decode rules (D5):
* Build the locations with public constructors or `FullRemoteFileLocation::parse` (WithVersion parser at `Version::Next-1`), then apply the "#" fix.
* Construct `FileNode` with the existing constructor (FM.h:74-94).
* Then assign `file_ids_` exactly; the constructor's push_back at FM.h:93 is overwritten.
* Write every other member directly. **Never call setters** (FM.cpp:764-807), never `on_changed`, never `try_flush_*`.
* No change to FileLocation.h is needed.

### 1.4 Measured round trip (rt_out.txt)

| Case | Prototype TL record | C2 (compact.h, block mode) |
|---|---|---|
| L01-L05 document, photo thumbnail 'x', document thumbnail 'm', dialog small/big | OK | OK |
| L06-L10 FullLegacy, DialogPhoto*Legacy, StickerSetThumbnailLegacy, StickerSetThumbnailVersion | OK | UNREPRESENTABLE |
| L11 web, L12 local only, L13 `#url#` generate, L14 remote + local | OK | OK |
| L15 file reference "#" | **DIFF remote_.full** | **DIFF remote_.full** (constructor decoder) |
| L16 merged, main not first | OK | **DIFF file_ids_** |
| L17 expected_size == size | OK | **DIFF expected_size_** |
| L18-L22 can_search_locally=false, force-reupload time, pmc_changed stuck, need_load_from_pmc (typical bot node), download offset/limit/prefix and dirty flag | OK | **DIFF** in each named field |

L15: the persistent file_id is not equal after the TL round trip.

Oracle cost (bench_out.txt, warm caches): 101-106 ns for two nodes plus memcmp. Prototype store + parse + construct: 215-272 ns per node.

---

## 2. Tagged slot encoding

`WaitFreeVector<unique_ptr<FileNode>> file_nodes_` (FM.h:900) becomes `WaitFreeVector<FileNodeSlot>`. FileNodeSlot holds one `uintptr_t v_` (8 B, as today):
* `0`: empty (merged or deleted node, or node id 0).
* **Hot:** a `FileNode*` with bit0 = 0. alignof(FileNode) = 8 guarantees it; CHECK at set.
* **Cold:** bit0 = 1. bit1 = `full_source == FromServer`. Bits 2-13 hold the record index (≤4095). Bits 14-63 hold the block index into the block table. `static_assert(sizeof(uintptr_t) == 8)`.

Required API:
* `FileNodeSlot() / FileNodeSlot(nullptr_t)`.
* **noexcept move that zeroes the source.** WaitFreeVector's inner `std::vector` reallocates on `emplace_back` (WaitFreeVector.h) and destroys the moved-from slots. Without the zeroing, that is a double delete.
* Copy deleted.
* `~FileNodeSlot()` deletes only a hot non-null pointer (D4).
* `operator=(unique_ptr<FileNode>&&)` CHECKs `empty()`; used only at creation sites.
* `operator->()` CHECKs hot; used only at creation sites.
* `hot()` returns null if empty or cold.
* `is_cold()`, `cold_from_server()`, `cold_locator()`, `set_cold(loc)` (CHECKs hot and is called after the node is released), `set_hot(FileNode*)` (CHECKs cold), `release_hot()`.
* No implicit `get()`, so every reader must choose a path.

Every code site that touches `file_nodes_` or holds a FileNode* (grep: `file_nodes_` appears only in FM.cpp/FM.h and Requests.cpp:3005; FileNode only in FM.{h,cpp}):

| Site | Today | Stage 3 |
|---|---|---|
| FM.cpp:2682-2694 `get_file_node_raw` (the only read; only caller FM.cpp:572) | `file_nodes_[node_id].get()` | look up the slot (no side effects). Empty → null. Cold → `restore_file_node(node_id, slot)`. Then the S0 stamp `if (last_access_ != access_epoch_) on_file_node_access(node)` |
| FM.cpp:575-577 `FileNodePtr::operator bool` | calls `get_unsafe()` | `has_file_node(file_id)`: slot non-empty, **no restore, no stamp** (the S0 draft already uses `find_file_node`) |
| FM.cpp:1777 register_remote hit path | `get_file_node(other_id)->remote_.full_source` | `is_from_server_no_access(other_id)`: cold → bit1; hot → field. **Keep the CHECK on a missing node.** The S0 draft would dereference null here. The bit is exact: the node is frozen while cold, and every mutation restores it first |
| FM.cpp:1664 register_empty | `file_nodes_[id] = make_unique` | slot `operator=` (CHECK empty) + S0 stamp |
| FM.cpp:1708, 1795, 1850, 1938 (register_local, register_remote, do_register_generate, register_file) | `auto &node = file_nodes_[id]; node = ...; node->...` | same text; the slot provides `operator=` and `operator->`. The reference stays valid: nothing between pushes into `file_nodes_` (true today), and restores write other slots only |
| FM.cpp:2442 merge | `file_nodes_[other] = nullptr` | `free_file_node_slot(other)`. CHECK it is not cold: the slot was restored by `other_node->file_ids_` at FM.cpp:2414 and nothing evicts. A cold slot here would also mark the record dead, for robustness. S0 increments `deleted_file_node_count_` |
| FM.cpp:4768-4773 `next_file_node_id` | `emplace_back(nullptr)` | `emplace_back()`. The only push; node ids are never reused |
| FM.cpp:1334-1337 destructor | `destroy_on_scheduler(gc, ..., file_nodes_)` | also pass `cold_store_` (move-only RAII: blocks as `unique_ptr<char[]>` or a custom deleter); unregister from the thread budget |
| FM.cpp:5386-5428 hangup | touches nodes of queries via FileNodePtr | unchanged; restores work. Unregister an active pass from the thread budget; the timer dies with `stop()` |
| FM.cpp:5431-5436 tear_down | `file_nodes_.size()` in a log | unchanged; optionally log cold counts |
| Requests.cpp:3005 (td-patch 0001) | `file_manager->file_nodes_.size()` | compiles as is; S0 replaces it with `get_memory_object_counts()` |
| S0 draft `get_file_registry_statistics` (p0003.diff) | `file_nodes_[node_id].get()` | must use `hot()`; cold slots count as idle ≥ delay; cold sizes come from the store |
| FM.cpp:4110 get_file_object `const FileNode *file_node` | raw pointer within one call | valid: no eviction inside a call |
| FileView pointer getters FM.cpp:970-994, 1147; RichMessageMedia.cpp:71-80 | pointers into a node | used synchronously; no member or lambda stores them (grep over td/telegram: no `const FullRemoteFileLocation *x_;`-style members) |
| **Iteration over nodes** | none in today's code | the new sweep and compaction; the S0 sampler |

---

## 3. Restore path and invariants

```
FileNode *FileManager::restore_file_node(FileNodeId node_id, FileNodeSlot &slot) {
  auto loc = slot.cold_locator();                       // {block, index}
  Block &b = cold_store_.block(loc.block);              // LOG_CHECK(b.data && loc.index < b.count)
  unique_ptr<FileNode> node; FileNodeId decoded_id;
  Status s = decode_record(b, loc.index, ctx_, node, decoded_id);   // bounds-checked; chain from the anchor
  LOG_CHECK(s.is_ok() && decoded_id == node_id) << ...;             // fatal, see §5
  node->last_access_ = lower_bound_epoch(b.spill_epoch);            // idle counters stay meaningful
  b.live--; b.dead_bytes += len; queue_compaction_if_sparse(loc.block);   // only queues; never frees here
  FileNode *p = node.release(); slot.set_hot(p); ++restores_; account_time(...);
  return p;
}
```

Invariants, each with the code that supports it:
1. **A restore never evicts, frees or compacts.**
   * Spilling, block freeing and compaction run only in `FileManager::timeout_expired`.
   * Timeouts come from the scheduler loop, never nested in an event: `Scheduler::run_events` → `run_timeout` → `send_immediately(Event::timeout())` (Scheduler.cpp:565-584).
   * The S0 draft calls `timeout_expired()` synchronously from `init_actor`. Stage 3 must instead arm the timer with `set_timeout_in`, or keep sweeping out of that path.
2. **Raw `FileNode*` and pointers into a node stay valid for one synchronous call.**
   * A restore allocates a new node and writes only its own slot.
   * WaitFreeVector moves elements only on `emplace_back` (WaitFreeVector.h).
   * The sweep never calls Context, Td, FileNodePtr, FileView or `try_flush_*`, so nothing re-enters it.
3. **Exactly one live record per node.** Liveness: `slot == tag(block, index)`. Node ids are never reused (FM.cpp:4768-4773), and the decoded node id is checked on every restore.
4. **`live` of a block equals the number of slots that point into it.** A block id returns to the free list only at `live == 0`. A debug-build audit walks all slots and recounts.
5. **Stamping discipline.** The sweep, verify and the S0 sampler read slots directly, never through FileNodePtr (crit_tdlib §5).
6. **Merge needs no extra code.** `x_node.get() == y_node.get()` (FM.cpp:2213) restores both nodes. The FileIdInfo re-pointing (FM.cpp:2414-2418) reads `other_node->file_ids_` after the restore. The CHECK at FM.cpp:2416 holds because `file_ids_` round-trips exactly.
7. **FileIds survive.** `file_id_info_` (FileId → node id) is untouched. `try_forget_file_id` restores the node before removing an id (FM.cpp:1639, 1646).
8. **Context.** Restores run in the caller's event, which is the instance's Global context for every FileManager caller. Allocations are attributed to the bot.

Restore cost (est.): C2 decode warm p50 0.67 / cold p50 0.85 / cold p99 2.41 µs, including the chain decode (c2_get, bench2.cpp:255-272). Node construction adds about 0.2-0.3 µs (my measurement: 215-272 ns warm for the prototype's full parse and construct). Total about 1.0-1.5 µs p50 (est.). **Not measured inside TDLib for C2+.**

---

## 4. Sweep, budget, compaction, storage, attribution

### Timer
One actor timer. The S0 60 s epoch tick and the spill slices are merged:
`next = min(next_epoch_boundary, pass_running ? now + 0.1 : next_pass_at)`.

### Passes
* A pass starts at the epoch tick when all of these hold:
  * the option is enabled;
  * the gate holds;
  * live nodes (hot + cold; S0 counts `slots - 1 - deleted`) ≥ `min_nodes`;
  * `now >= next_pass_at`.
* `next_pass_at = max(pass_end + max(60 s, delay/32), E_min + delay)`, where `E_min` is the smallest `last_access_` seen among hot nodes in the pass. Before `delay` has passed since start, no pass runs, so there is no wasted scan of an all-hot registry (crit_perf §2.3).
* A pass walks node ids in ascending order from 1 (registration order; C2 depends on it). Empty and cold slots cost one 8 B read.
* Steady-state pass cost (est., crit_perf): about 4 ms per 806k slots and 35k hot nodes.

### Budget (arch S1)
* A `thread_local` token bucket per TDLib thread: refill 1 ms per 100 ms, capacity 1 ms, plus `active` = instances on this thread with a running pass.
* A tick takes a slice of `min(tokens, max(50 µs, 1 ms / active))`, checks the clock every 32 nodes, and skips the tick if tokens < 50 µs.
* `active` must be decremented at pass end, in hangup and in the destructor (all on the owning thread).
* Under architecture option C, each group thread gets its own bucket automatically.
* Upper bound: 1% of each TDLib thread for sweep plus compaction, together; restores come on top (arch crit_perf defect 20).

### Per node in a slice
1. Read the slot; continue if empty or cold.
2. Idle check.
3. Rejected-set check.
4. `can_spill`, counting the reason when it fails.
5. Encode into scratch; reject (counted) if > 1 KiB.
6. Append to the open block. When it does not fit, close the block and `malloc` a new one; on NULL, stop the slice and count it.
7. **Verify (§5).**
8. `set_cold(tag(block, index, from_server))`, then delete the node.

Spill cost (est.): encode ≤1 µs + verify-decode about 0.7 µs + oracle about 0.1 µs (measured warm) + delete about 0.1 µs, i.e. about 1.5-2.5 µs per node. Initial backlog of 665k nodes: about 1.3 s of CPU, i.e. ≥130 s per large instance at the 1% budget, longer when instances share a thread (est.).

### `min_nodes`
* Default **1,000**, not the design's 20,000.
* Per-instance fixed cost is one 4 KiB open block, a block table, and one pass per ≥1 min while eligible.
* Break-even is about 8 cold nodes (≈540 B saved each, est.). crit_perf showed that 20,000 could exempt most of the registry.

### Storage
* One `malloc(BLOCK_BYTES)` per block, not 64 KiB slabs. 4 KiB requests reuse coalesced glibc holes better (crit_perf §1.4), and per-block free is trivial.
* Block table `vector<BlockInfo>{char *data; u16 count, used, live; u32 spill_epoch, dead_bytes; bool queued}`, about 24 B per block (≈0.6%), plus a free list of block ids.
* Freed when `live == 0` (in a slice, never in a restore). The open block is never freed or compacted.
* No CRC by default in RAM: bounds-checked decode plus the node-id check (crc32c optional in debug builds).

### Compaction
* Queue a block when `2*live < count`.
* In a slice, decode the block's records in order. A record (b, i) is live iff `slot[node_id] == tag(b, i)` (D2).
* For each live record: decode into a temporary FileNode and run the normal spill path (encode + verify) into the open block, re-point the slot, then `live--`.
* When `live == 0`, free the block.
* No hot node is touched, so no FileNode* can be invalidated.
* Garbage is bounded by 2x the live record bytes (crit_perf worst case ≤59.5 MiB per 665k at 46.9 B/rec).

### HeapSampler
* Blocks are allocated in FileManager's own timeout event. FileManager is registered in Td's context (Td.cpp:1138-1139), so the allocation is attributed to the bot (an unbiased estimate, not exact).
* The destructor frees blocks on the GC scheduler; HeapSampler recognizes sampled frees by address (HeapSampler.h:22), so the thread does not matter.
* Never run the sweep in a `need_context=false` actor such as SleepActor.

### RSS
* glibc: the saving shows as slower growth.
* Immediate return needs jemalloc with `MALLOC_CONF=background_thread:true` (crit_perf §1.4; the default jemalloc configuration returned 0 MiB at once).

---

## 5. Verify-on-spill (D1) and error handling

**Verify.**
* After the append, decode the new record **from the block bytes, in its chain context**, using the restore routine, into a temporary node.
* Compare `oracle(tmp)` with `oracle(node)`, both serialized into stack buffers, with memcmp.
* The oracle (rt.cpp `oracle()`) writes **every** member, including the Z ones, in fixed order:
  * locations via `td::store` (complete for Full locations: FileLocation.hpp, PhotoSizeSource.hpp);
  * `dc_id_.is_external()` explicitly (TL drops it);
  * raw file_reference including "#";
  * `file_ids_` in order;
  * the raw bits of the double;
  * every bool.
* Never `operator==`: it ignores access_hash and file_reference (crit_tdlib eqcheck).
* Never "compare encodings": the oracle must be independent of the codec.
* The oracle must not be used for Partial locations, whose `ready_size_` it does not cover; they are ineligible anyway.
* On mismatch: drop the appended record (it is the last one; restore the previous chain state), insert into `spill_rejected_` (a FlatHashSet of node ids, expected empty), count `verify_failures`, and LOG(ERROR) for the first N per process with the differing member names (debug helper).

**Guards.**
* `static_assert(sizeof(FileNode) == 464)` and `static_assert(FileType::None < 32)`.
* An **oracle mutation test**: change each member, and the oracle must change. This catches an oracle that misses a new upstream field.

**Error table.**

| Event | Behaviour |
|---|---|
| ineligible / unsupported shape / record > 1 KiB | stays hot; counter by reason |
| verify mismatch | stays hot, in `spill_rejected_`; counter (alert > 0); rate-limited log |
| block malloc returns NULL | the slice stops; counter; the next tick retries |
| `operator new` failure (restore, temp node) | process abort, as today: `-fno-exceptions` (TdSetUpCompiler.cmake:53) |
| decode failure or node-id mismatch at restore | **LOG(FATAL)**: `FileNodePtr::get` CHECKs (FM.cpp:560-564), and 34 CHECKs outside files/ assume a remote location exists. Reachable only through memory corruption or a codec bug that escaped verify (verify decodes the exact stored bytes) |
| option turned off at runtime | no new spills; cold nodes restore lazily; full rollback per bot = option off + graceful restart |
| instance close with cold nodes | the slot destructor ignores cold values; the cold store is destroyed on the GC scheduler; tested with the stress option under ASan |

---

## 6. Defects and resolutions (summary; the full list is in `defects`)

From crit_tdlib.md:
* **D1** compare serialized forms: resolved by the oracle. Verified: the oracle detects "#", order, expected_size and every flag (rt_out.txt).
* **D2** liveness = exact tag + node-id check; restore never compacts.
* **D3** belongs to Stage 2 (FpIndex). Stage 3 keeps the `std::map` indexes, whose references survive inserts.
* **D4** custom slot destructor.
* **D5** direct member writes. The prototype's `parse_node` shows it works.
* **D6** not applicable: no disk tier.
* **D7** 1 KiB record cap.
* **Specification errors fixed:**
  * five transfer priorities, not six;
  * the hangup statement (harmless in the RAM tier);
  * `pmc_changed_flag_` is cleared only when `need_pmc_flush()` holds; carry it;
  * HeapSampler gives an estimate; sweep in FileManager's own timeout;
  * the Stage-1 FileIdInfo item belongs to Stage 1.
* **Coverage claims corrected:** prototype and C2 coverage (§1.4); FileType bits (static_assert).

From crit_perf.md (Stage 3):
* record order and compaction slack: size budget, metrics;
* per-thread budget (S1);
* scan frequency (`next_pass_at`);
* `min_nodes` default;
* per-event restore gate;
* x-options persisted in td.binlog: the server resets them, as with `message_unload_delay` (Client.cpp:9776-9786);
* separate stress option;
* rollback;
* acceptance at ≥700k nodes and N ≥ 10 instances;
* counters accumulated by ClientManager (METRICS.md semantics);
* jemalloc with background_thread on the canary.

From the arch work:
* **S1** applied.
* **S7** canary per shard.
* **Defect 20:** spill CPU = restores (~10 µs/s, est.) + ≤1% per TDLib thread.

---

## 7. The prototype as a starting point

Usable parts:
* the hook placement (`get_file_node_raw`);
* `store_node`/`parse_node` as the basis of the oracle and of the TL fallback, with the "#" fix added;
* `driver.cpp` with restart-test-fake-auth as the integration harness;
* run_300k_final.txt shows the hook restores transparently (300k restored, 150k merges, 0 mismatches).

Not usable for production:
1. A null slot means both "merged" and "spilled". The locator lives in a FlatHashMap (+40 B/node; 12.6 MB per 300k), and `operator bool` restores.
2. State is a **static `std::map<const void*, State>` keyed by FileManager*, never freed**. That is a leak. A new FileManager at a reused address would inherit old records, which means **a wrong file**.
3. The arena is a growing `std::string`: copies on growth, dead records never freed (90.6 MB after 600k spills of 300k nodes), no compaction.
4. No timer, budget, epochs, verify, gating, metrics or options. Spilling is triggered by a test hook `getFile(-777)` from a request handler.
5. Its TL record loses "#" (persistent file_id changes, measured) and `PartialRemoteFileLocation::ready_size_`: its `is_idle` did not exclude remote partials.
6. It uses `#define private public`.
7. The file backend is rejected.
8. It covered only FromUser getRemoteFile nodes of 4 types (crit_tdlib §4).

---

## 8. Integration, options, metrics, tests

**Patch layout.**
* A new td-patch 0003 owns FileManager.{h,cpp} (S0 draft + Stage 3) and one new header-only file under `td/telegram/files/`, included only by FM.cpp, so CMakeLists stays untouched.
* 0001's FileManager.h hunk (`friend class Requests`, FM.h:398) must move into 0003, or be dropped once S0's `get_memory_object_counts` is used. README rule: patches change different files.
* Merge the S0 draft first, or fold it in.

**Options.** x-prefixed TDLib options (OptionManager.cpp:1081-1102), set by the server for every bot and reset to empty when the flag is absent:
* `x_file_spill_delay` (seconds; 0/empty = off);
* `x_file_spill_min_nodes` (1000);
* `x_file_spill_budget_us` (1000 per 100 ms per thread);
* `x_file_spill_stress` (test only: every eligible node is spilled on every tick).
* Verify is always on.
* Server flags: `--tdlib-file-spill-delay-seconds`, `--tdlib-file-spill-min-nodes`, hidden `--tdlib-file-spill-stress`.
* FileManager re-reads the options at each pass start.

**Metrics** (through S0's getFileRegistryStatistics and memoryObjectCounts; ClientManager accumulates deltas across graceful restarts):
* `file_node_cold`, cold record, block and dead bytes, block count;
* spills, restores and restore time;
* the largest restore burst per minute (restores <100 µs apart);
* rejects by reason, `verify_failures`, compacted records;
* sweep time per thread.
* Alerts: `verify_failures > 0`; burst > 0.5 ms; a regression in `tgbotapi_scheduler_max_lag_seconds{scheduler="0"}`.

**Tests.**
1. Codec unit test: the 22 cases of rt.cpp plus randomized nodes for every variant and field; must equal the oracle.
2. Oracle mutation test.
3. Slot tests: move and growth across a WaitFreeVector chunk; destroy with cold slots; ASan.
4. Offline driver, stress mode, ≥700k nodes:
   * getRemoteFile, getFile, `--local` paths, url and `#file_id#` generates, profile photos, sticker-set thumbnails, legacy file_ids, merges in register_local;
   * dump `td_api::file` before and after: 0 mismatches;
   * close and graceful restart with cold nodes.
5. Compaction liveness: restore, re-spill and compact cycles, with the live-count audit.
6. latency_ab gate with a file-heavy load (cold getStickerSet of 120-200 stickers, sends by file_id) and N ≥ 10 large instances.

---

## 9. What could crash, serve a wrong file, lose a file_id or leak (and the guard)

* **Crash:**
  * a slot move that does not zero its source (double free on WaitFreeVector growth) → noexcept move + test;
  * a destructor deleting a tagged value (D4) → custom destructor + test;
  * a sweep run synchronously (S0 init path) → arm with set_timeout;
  * the S0 hit path dereferencing null → keep the CHECK;
  * the S0 sampler reading a cold slot as a pointer → cold-aware;
  * a restore decode failure → LOG(FATAL) by design, only after memory corruption.
* **Wrong file or changed file_id string:**
  * a lossy codec accepted by `operator==` (D1) → oracle;
  * an oracle that misses a field → mutation test + static_assert;
  * "#" lost → flag + `delete_file_reference("")` decode;
  * a stale locator after compaction (D2) → exact tag + node-id check;
  * block id reuse → live counts + audit;
  * the prototype's address-keyed global state → not carried over.
* **Lost or forgotten FileId:** `file_ids_` order and content are stored exactly; `file_id_info_` is untouched. Wrong order would change `file_ids_[0]` and `.back()` semantics (FM.cpp:3839/3847/5150) → verified by the oracle.
* **Leak:**
  * cold store not in the destructor → add to `destroy_on_scheduler`;
  * `live == 0` blocks not freed → freed in a slice;
  * thread budget `active` not decremented → decrement in hangup/destructor;
  * `spill_rejected_` growth → bounded by the node count, expected empty;
  * garbage from re-spills → compaction at 50%.

---

## 10. Remaining unknowns

1. C2+ size on production data: file_reference length, out-of-order share, flag defaults. Settled by the Stage-0 census; add counts by location kind to the S0 sampler.
2. C2+ restore latency inside TDLib and the cold getStickerSet burst against 1 ms per event: measure in the acceptance test.
3. How many idle nodes stay ineligible (upload_pause_, leftover partials, keys): reject counters.
4. Cold share and R(T): Stage 0.
5. glibc vs jemalloc RSS in production: canary.
6. If Stage 2 (FpIndex) is built too, D3 applies there, not here.
7. Upstream churn: any new FileNode field needs codec and oracle updates; the guards catch size changes and a missing oracle field, not changes of meaning.

Not verified by me:
* the C2 numbers (taken from compression/runs);
* the HeapSampler sampling statistics;
* the jemalloc measurements (taken from crit_perf).

The one-line answer was not written by the agent; reconstruct in the parent from the content below.

# Stages 1-2 of the file-registry spill: implementation specification (label index-stages-1-2)

Directory with evidence and prototypes: `$SCRATCH/spillspec/index-stages-1-2/` (called **E** below). Unless a path says otherwise, code paths are in `src-pr3/td/td/telegram/`, and `FM.cpp` / `FM.h` stand for `files/FileManager.cpp` / `.h`. Line numbers refer to the src-pr3 baseline: fork master plus TDLib bc9c263 with td-patches 0001 and 0002. "(est.)" marks an estimate. Every other number was measured by me (files in E) or comes from the cited research file.

## 0. Verdict

* **The reports survived.** `spill/results/design.md` §3.11 and §4, `crit_tdlib.md`, `crit_perf.md`, `design/idx_bench*` and `arch/results/design.md` §3 S1-S7 are all present. For Stages 1-2 they contained about 80% of what an implementer needs.
* **Gaps I found.** They are fixed and verified here:
  1. The design's fingerprint field list was incomplete. It lacked dc_id_ of web locations and DcId::is_external_.
  2. The hash was not specified as a keyed PRF. idx_bench used fmix64, which is not one.
  3. The in-place references held across merge() (crit_tdlib D3) had no concrete rewrite.
  4. The dead FileInfo classes block an 8-byte FileIdInfo.
  5. The S0 draft's statistics would silently become wrong after Stage 2.
* **Stages 1-2 can be implemented now, with no critical open problem.** What I did:
  * Wrote the real patch (Stage 1a and Stage 2): `E/stages-1-2.diff`, +467/-47 lines. 368 of the added lines are the new header `files/FileLocationIndex.h`; FileManager.{h,cpp} change by +57/-47 and FileLocation.h by +42.
  * Compiled it with the full warning flags of build-pr3: 0 warnings.
  * Ran it inside a real offline TDLib instance (fake-auth driver):
    * 300k remote files, 150k merges, 60k+30k URLs, 2k+1k local files, 2k+1k generated files, then getFile on all 364k;
    * output identical to baseline, 0 request errors, clean close;
    * heap -72 MiB (365.3-366.2 → 293.7-293.8 MiB, i.e. -206 B per file);
    * wall time of all requests -14 to -19% (2 runs each).
  * Ran an exhaustive differential test against the real comparators: 0 mismatches over 13.5M remote pairs and 6.8M local/generate pairs, plus 7.8M random map operations. The test catches 5 deliberate encoding errors (mutation tests).
* **Stages 1-2 are not required for Stage 3 to be correct.** The prototype spilled with the std::maps in place. **They are required for the memory forecast.** Registry left after Stage 3 on the reference workload (est. from measured components):

  | Stages applied | Registry |
  |---|---:|
  | 3 alone | ≈236 MiB |
  | 1a + 3 | ≈214 MiB |
  | 2 + 3 | ≈93 MiB |
  | 1a + 2 + 3 | ≈72 MiB |

  Recommended order: S0 → 1a → 2 → 3, all in the one td-patch 0003. **Skip Stage 1b** (stripping file_reference_ from the map key): Stage 2 removes stored keys entirely.

## 1. Facts verified in the code

### 1.1 FileIdInfo pointers and references held across a push_back

* **Where file_id_info_ grows.** It grows only in `next_file_id` (FM.cpp:4755-4766; push_back at 4764). Forgotten ids are recycled through `empty_file_ids_` (4757-4760, 1649).
* **How WaitFreeVector grows.** It appends into the inner `std::vector`, which reallocates (tdutils/td/utils/WaitFreeVector.h:16-29, MAX_VECTOR_SIZE = 32758). So `WaitFreeVector<FileIdInfo>` would not be pointer-stable within its last chunk.

| Site | What is held | Across next_file_id()? |
|---|---|---|
| try_forget_file_id FM.cpp:1634-1648 | `info` across get_file_node / td::remove; pushes only to empty_file_ids_ | no |
| register_empty 1668-1671 | taken after next_file_id (1658) | no |
| register_local 1713-1715; 1725-1727; 1736; 1742 | taken after next_file_id (1704); 1725 is used before try_forget, which does not push file_id_info_; 1736 and 1742 are temporaries | no |
| register_remote 1800-1802; 1807 | taken after next_file_id (1783) | no |
| do_register_generate 1857-1860 | taken after next_file_id (1846) | no |
| register_file 1944-1945; 1970; 2022 | taken after next_file_id (1933); the others are temporaries | no |
| merge 2250 (node_ids values); 2414-2418 (loop) | copies, or used at once | no |
| try_flush_node_info 2594 | temporary | no |
| get_file_node_raw 2686 | value | no |
| 4176 | temporary | no |
| dead FileInfoLocal/Generate/Remote (141-550) | `FileIdInfo *` members at 145, 248 and 414 that are never assigned | dead (STORE_FILE_INFO = false, FM.h:651) |
| Requests.cpp:3004 (td-patch 0001) | `file_id_info_.size()` | n/a |

Result: no current code needs pointer stability. Stage 1a still uses pointer-stable chunks, so that future upstream code cannot introduce a silent use-after-free. It costs nothing measurable.

### 1.2 What the map comparators compare

**FullRemoteFileLocation** (FileLocation.h:528-540). `operator<` compares variant_, then file_type_, then dc_id_; `operator==` compares the same three. file_reference_ is ignored. `Variant` compares its offset first (tdutils/td/utils/Variant.h:132-158). The offsets are 0 web, 1 photo, 2 common. `DcId` compares {dc_id_, is_external_} in both `==` and `<` (net/DcId.h:75-80).

| Variant | Fields compared | Ignored |
|---|---|---|
| Web (FileLocation.h:140-145) | url_ only, **plus file_type_ and dc_id_ from the outer class** | access_hash_ |
| Common (171-176) | id_ | access_hash_ |
| Photo (104-114) | id_, then `PhotoSizeSource::unique_less` / `unique_equal` (PhotoSizeSource.cpp:158-186) | access_hash_, dialog id and access hash, sticker-set access hash, secret |

**Compare type** of a PhotoSizeSource (`get_compare_type`, PhotoSizeSource.cpp:86-122):

| Source type | Compare type | Extra compared fields |
|---|---|---|
| Thumbnail 'a' | 0 | none |
| Thumbnail 'c' | 1 | none |
| Thumbnail with any other letter t | t+5 | none |
| DialogPhotoSmall | 0 | none |
| DialogPhotoBig | 1 | none |
| FullLegacy, DialogPhotoSmallLegacy, DialogPhotoBigLegacy, StickerSetThumbnailLegacy | 3 | volume_id, local_id |
| StickerSetThumbnailVersion | 2 | sticker_set_id, version (as the "volume_id, local_id" pair) |
| StickerSetThumbnail | LOG(FATAL) | n/a |
| Legacy | UNREACHABLE | n/a |

Details:
* Compare types coincide across kinds: thumbnail 'a' equals DialogPhotoSmall, and 'c' equals DialogPhotoBig. Only file_type_ separates them.
* `PhotoSizeSource::get_unique()` (PhotoSizeSource.cpp:66-84, public) is an injective encoding of exactly this equivalence. It is 1 byte for compare types other than 2 and 3, 12 bytes for type 3, and 13 bytes for type 2.
* Legacy and StickerSetThumbnail never reach a registered location. PhotoRemoteFileLocation::parse converts them to FullLegacy / StickerSetThumbnailLegacy (FileLocation.hpp:76-97). PhotoSizeSource::parse rejects them for new versions (PhotoSizeSource.hpp:186-197). So hashing get_unique() adds no crash path.
* **Web dc.** Web locations parsed from persistent ids take dc_id_ from the data (FileLocation.hpp:209-211, `DcId::from_value`), and operator== compares it. **A fingerprint must therefore include dc_id_ for web locations too.** `get_dc_id()` CHECKs `!is_web()`, so the code must live inside FileLocation.h.
* **Don't reuse as_key or as_unique.** `FullRemoteFileLocation::AsKey` is not the comparison: it omits dc_id_ (FileLocation.hpp:276-283) and, for StickerSetThumbnailVersion, the photo id (FileLocation.hpp:129-132). `AsUnique` is coarser still.

**FullLocalFileLocation** (FileLocation.h:714-720): mtime_nsec_, file_type_, path_. **FullGenerateFileLocation** (FileLocation.h:863-870): file_type_, original_path_, conversion_.

For every type, `<` is a strict weak order consistent with `==`, so map equivalence equals `operator==`. This was measured: 0 pairs where "map-equivalent ≠ operator==" in E/fp_diff.txt.

**Specified canonical encoding.** Length-prefixed strings, little-endian integers, hashed with SipHash-2-4-128 under a per-instance key and truncated to 96 bits:
* remote: offset, file_type_, dc_id_.get_value(), is_external, then url_ (web), or id_ plus get_unique() (photo), or id_ (common);
* local: mtime, type, path;
* generate: type, original path, conversion.

### 1.3 Every call site of the three maps

There is **no erase and no iteration** anywhere. Uses outside FM.cpp: `.size()` only (Requests.cpp:3007, tear_down log FM.cpp:5434-5435).

| Site (FM.cpp) | Operation today | Reachable for the bot server | Stage-2 rewrite |
|---|---|---|---|
| 1334-1337 destructor | moves the maps to destroy_on_scheduler (GC scheduler) | yes | unchanged; the new types are move-only and leave the source empty. Destroying one 806k-key std::map took 230-254 ms; FpIndex takes 0.04-0.06 ms (fp_bench_run1/2) |
| 1581-1585 on_recheck_full_local_location | find(local) | rare (FromDatabase recheck) | `find(key)` returns FileId (empty if absent) |
| 1655-1659 register_empty | `auto &id = local[loc]`; if valid return; `id = next_file_id()` | rare | find; if absent, next_file_id() then insert(key, id) |
| 1677-1681 on_file_unlink | find(local) | yes | find |
| 1700-1745 register_local | `auto &file_id = local[loc]`, kept across merge() (1720) and try_forget (1727); **written at 1731 (`file_id = main_file_id`), also for existing entries**; read at 1736, 1742, 1747 | yes (uploads, downloads 4885, generation 5042) | local FileId; insert at creation; `assign(key, main_file_id)` at 1731. The key value is kept and the slot looked up again, so no reference survives |
| 1776-1788 register_remote | `auto &other_id = remote[loc]`; FromServer early return (1777); `other_id = file_id` if empty | yes, the main path (incoming media FromServer, file_id strings FromUser) | find; FromServer check unchanged; insert(key, file_id) if empty, otherwise merge_file_id = other_id |
| 1844-1846 do_register_generate | `auto &file_id = generate[*gen]` | yes (register_url for URLs, inputFileGenerated, thumbnails) | find; insert. The key is computed before `std::move(generate)` |
| 1950-1958 register_location lambda, used at 1981, 1988, 1993; write-back 2009-2018 | returns `FileId*` into the std::map, kept across merge() (2004) and try_flush_node (2007) | **no: only from load_from_pmc (2750), which returns early without a FileDb (2710-2711); the server has no FileDb** | the lambda returns bool and stores the key; write-back is `assign(key, main_file_id)` |
| register_remote 1762-1774, register_file 1964-1979 | users: `remote_location_info_` (Enumerator) | no: keep_exact is `!is_bot` (Td.cpp:1126-1128), and the server has no user mode | unchanged |

**`operator[]` default entries.** Every `[]` site assigns a valid FileId before anything else reads the entry, or returns because the entry is already valid. Error returns in register_local (TRY_RESULT, bad_paths) happen before `[]`. So no FileId(0) entry persists, which makes "value 0 = empty slot" sound, and `std::map::size() == index.size()`. The in-situ run confirmed the sizes: remote 60000/60000, local 2000/2000, generate 14000/14000.

**Values.**
* Every inserted value comes from next_file_id() or a node's main_file_id_ (remote part 0). `insert`/`assign` CHECK `get_remote() == 0`.
* Index values never refer to a forgotten (recyclable) FileId. Every forget site first rewrites the entries made by the same call: register_local 1727 → 1731; register_file 2010-2018 → 2019. register_remote forgets only a file_id it never inserted (1784-1788, 1813-1816). The rewrite keeps this order.

### 1.4 Merges, node deletion, users and bots, destruction

* **merge never touches the location maps.** It changes FileIdInfo::node_id_ at 2414-2418 and frees the losing node at 2442.
  * Entries keep "key → FileId" even when that FileId's node now holds a different location. This is the "exact map semantics" the index must reproduce. FpIndex stores FileIds, never node ids, so it does.
  * The register_remote FromServer check reads the current node of `other_id`, as today.
* **Re-entrancy.** I spot-checked merge's synchronous callees and found no call back into register_*:
  * on_merge_files → FileReferenceManager::merge;
  * on_file_updated → get_file_object plus send_closure;
  * finish_downloads / finish_uploads callbacks: Messages, Stickers, User, BusinessConnection and MessageQuery managers use send_closure_later; DownloadManagerCallback uses send_closure.

  This was not exhaustive. The rewrite holds no reference, so it does not depend on it.
* **Users vs bots.** Users never use the remote map. Local and generate indexes serve both.
* **Destruction on the GC scheduler.** destroy_on_scheduler moves the containers into a tuple (tdactor Scheduler.h:171-176). FileLocationIndex and StableChunkedVector have move constructors that empty the source. The real-patch run closed cleanly.

### 1.5 Collisions

* **Probability.** Keyed SipHash-2-4 with a per-instance 128-bit key from `Random::secure_uint64()`, truncated to 96 bits:
  * all pairs: P ≈ n²/2^97, which is 6.3e-18 at n = 1M keys per instance lifetime;
  * a lookup of an absent key: ≤ n/2^96 (1.3e-23 at 1M);
  * fleet-wide (1000 instances, a restart every day, 10 years): ≈2e-11 (est.).
* **Why a PRF.** URL and path keys can be chosen by a bot's users (a bot forwards a user's URL to sendDocument → register_url FM.cpp:3995-4005). Unkeyed or weak mixers allow seed-independent collisions. The design's n²/2^97 bound holds only for a PRF.
* **Consequence of a collision.** The wrong FileId is returned. On register_remote with a FromServer node, the bot sends another file, possibly from another chat. Otherwise two different files are merged.
* **Detection is impossible without keys.** Verifying a hit against the node is not exact either: after merges, the node's location legitimately differs from the key.
* **Mitigation.** Exact field set, tested; keyed PRF; check-mode canary (§4.6).

### 1.6 Measurements

idx_bench (design, valid runs 2 and 3; document keys only; fmix fingerprint; set without find): 806,063 keys.

| Index | B/key | insert p50 | hit p50 | miss p50 |
|---|---:|---:|---:|---:|
| std::map, today | 208.0 | 1.03-1.32 µs | 1.67 µs | 1.32 µs |
| std::map, key without file_reference_ | 160.0 | | | |
| WaitFreeHashMap<Fp96,int32> | 41.7 | | | |
| FpIndex | 22.1-22.4 | 0.08-0.11 µs | 0.24 µs | 0.09 µs |

Mine, with the specified SipHash fingerprint: `taskset -c 2|3 ./fp_bench 806063` under the bench lock; E/fp_bench_run1.txt and run2.txt.

| Keys | std::map B/key | FpIndex B/key | find+insert p50 (map → FpIndex) | hit p50 | miss p50 |
|---|---:|---:|---|---|---|
| documents | 208.0 | 22.3-22.4 | 1183-1672 → 125-161 ns | 1848-2124 → 353-415 ns | 2096-2125 → 120-143 ns |
| mixed (55% common, 35% photo sizes, 5% profile photos, 5% web) | 204.2-204.3 | 21.3 | 1036-1073 → 157-178 ns | 1615-2017 → 424-470 ns | 1657-1937 → 148-181 ns |

* **Fingerprint cost.** 32-72 ns in the experiment's block implementation. In the proposed byte-wise header (E/key_cost.txt): document 17.4 ns, photo 24.2 ns, web 73.7 ns, local path of 101 B 92.2 ns, #url# 63.4 ns. SipHash known-answer test passes.
* **False hits.** 0 of 200,000; all 400,000 hits found.
* **Worst single insert.** It is a rehash of one shard (E/grow_bench.txt):

  | Keys | Max shard | p99.99 | Top values |
  |---|---|---|---|
  | 806k | 4,931 slots, 77 KiB | 54-58 µs | 78-213 µs |
  | 8M | 45,902 slots, 717 KiB | 0.27-0.33 ms | 0.8-2.9 ms |

  The std::map runs showed outliers of 1.6-5.1 ms on the same VM, so some top values are VM noise. 1024 shards did not remove the ms outliers at 8M (E/grow_bench10.txt). Keep 256.
* **Small instances** (E/small_mem.txt):

  | Keys | FpIndex | std::map |
  |---:|---:|---:|
  | 10 | 4.7 KiB | ~2 KiB |
  | 100 | 9.2 KiB | 20.8 KiB |
  | 1000 | 33 KiB | 208 KiB |

* **FileIdInfo** (715,835 ids, a 464 B node allocated after each; E/fp_bench_run*.txt):

  | Layout | B/id | Random node_id lookup | push+node |
  |---|---:|---:|---:|
  | today | 40.2 | 17.4-25.7 ns | 237 ns |
  | inline, chunked | 8.0 | 4.1-6.0 ns | 75-86 ns |

  That saves 22.0 MiB, and get_file_node_raw, which every FileNodePtr access goes through, loses a dependent cache miss.

## 2. Stage 1 specification

### 2.1 Stage 1a: inline FileIdInfo (required)

* **FM.h:830-834.**
  * Change to `struct FileIdInfo { FileNodeId node_id_{0}; bool pin_flag_{false}; };` (8 B).
  * Add `static_assert(!STORE_FILE_INFO, ...)` after FM.h:651.
  * FM.h:898 becomes `StableChunkedVector<FileIdInfo> file_id_info_;`.
  * **Keep the name.** td-patch 0001 reads `.size()` (Requests.cpp:3004).
* **StableChunkedVector** (in the new header): chunks of 64, 128, …, 32768 elements, then 32768 each, each allocated at full size.
  * Index: one branch plus count_leading_zeroes64.
  * 24 B object; move constructor empties the source.
  * `size()` and `get_memory_size()`.
* **FM.cpp:**
  * get_file_id_info (1620-1623): `return &file_id_info_[file_id.get()];`
  * next_file_id 4764: `file_id_info_.push_back(FileIdInfo());`
  * get_file_node_raw 2686: `file_id_info_[file_id.get()].node_id_`
  * delete the four `auto file_info = STORE_FILE_INFO ? ... : nullptr;` lines (1662, 1706, 1792-1793, 1851) and the four `file_id_info->file_info_ = std::move(file_info);` lines (1670, 1715, 1802, 1859);
  * wrap the unused FileInfoLocal / FileInfoGenerate / FileInfoRemote classes (FM.cpp:141-550) in `#if 0 … #endif`. That is a 2-line hunk.
* **Why `#if 0` rather than deletion.** Deleting 410 + 82 lines also works, but the patch is regenerated at every TDLib update (td-patches/README.md). Upstream still has STORE_FILE_INFO = false at HEAD d18edaa2 (2026-11-29). The last commits adding or removing FileInfo identifiers are from 2024-09/10 (git log -S in spill/feasibility/tdlib-git). If upstream ever enables FileInfo, the static_assert fires.
* **Saving.** 32.2 B per FileId (measured), 21.9-22.0 MiB at 716k ids.
* **Rollout.** No behaviour change, no runtime switch needed. sizeof(FileManager) goes from 832 to 752 B; sizeof(FileNode) stays 464 B (E/layout.txt).

### 2.2 Stage 1b: remote map key without file_reference_ (optional; skip if Stage 2 follows)

* **Mechanism.** Insert with a copy on which `delete_file_reference(get_file_reference())` was called: file_reference_ becomes "#", which fits SSO. Use `lower_bound` plus `emplace_hint` in register_remote (1776) and in the remote branch of the register_file lambda. Lookups need no change, because the comparator ignores the reference.
* **Saving.** 48 B per key at 29 B references (208 → 160 B/key, measured). It is 0 for references of 15 B or less.
* **Why skip it.** Stage 2 stores no keys, so this work becomes dead code.

## 3. Stage 2 specification: FileLocationIndex (FpIndex)

### 3.1 New header td/telegram/files/FileLocationIndex.h (header-only, so td/CMakeLists.txt is not touched)

Full text in E/clean/b/td/telegram/files/FileLocationIndex.h.

* **`FileLocationHasher`.** Streaming SipHash-2-4-128: byte-wise, endian-independent, with `add_int`, `add_long` and `add_string` (length-prefixed).
* **`FileLocationIndex`.**
  * `struct Key {uint32 a, b, c;}` and `struct Seed {uint64 key0, key1;}`.
  * `static Key get_key(const LocationT &, const Seed &)` calls the ADL function `hash_location_key`.
  * `FileId find(const Key &) const` returns an empty FileId if the key is absent.
  * `void insert(const Key &, FileId)` CHECKs that the key is absent, the id is valid and the remote part is 0.
  * `void assign(const Key &, FileId)` CHECKs that the key is present.
  * `size()`, `empty()`, `get_memory_size()`, move-only.
  * **No method returns a reference, and there is no `operator[]`.** This resolves crit_tdlib D3, and any new upstream map site fails to compile, which is loud.
* **Table.** 256 shards chosen by `c >> 24`, allocated on the first insert (4 KiB). Slots are 16 B `{a, b, c, int32 file_id}`; file_id 0 marks an empty slot. Linear probing.
  * Per-shard growth: 4 → 8 → 16 slots, then ×1.25 when the load would exceed 0.8.
  * Position: in the prototype, a 128-bit multiply on a:b. **For portability (MSVC) use `(uint64(a) * capacity) >> 32`.**
  * Allocation goes through new[], which HeapSampler intercepts. Memory is attributed to the bot, because the calls run in FileManager's actor context.

### 3.2 FileLocation.h (+42 lines, next to the comparison operators)

* `FullRemoteFileLocation::hash_key(HasherT &)`, a member that needs private access, placed right after operator== (538-540). It hashes offset, file_type_, dc_id_ value, is_external_, then url_ / id_ + `source_.get_unique()` / id_.
* A free `hash_location_key` overload for each of the three types: local after FileLocation.h:722, generate after 870, remote before its operator<<.

Each carries a comment "must be changed together with operator< / operator==". Putting them next to the operators means an upstream change to a comparison conflicts with the patch exactly there. td-patches 0001 and 0002 do not touch FileLocation.h, so 0003 may own it.

### 3.3 FileManager.h

Change the three map members to `FileLocationIndex`, **keeping the names**: 0001 reads `local_location_to_file_id_.size()`, and the S0 draft's get_memory_object_counts compiles unchanged. Add `FileLocationIndex::Seed location_index_seed_;`, and include the new header.

### 3.4 FileManager.cpp (the diff is in E/stages-1-2.diff)

* **Constructor** (1309-1320): `location_index_seed_ = {Random::secure_uint64(), Random::secure_uint64()};` plus `#include "td/utils/Random.h"`.
* **Keys are computed before the location is moved into the node:** register_local, register_remote (before the `std::move(location)` near 1794) and do_register_generate (before `std::move(generate)`).
* **Each insert happens immediately after next_file_id()**, at the point where the reference write happened before. No call can intervene, so insert's CHECK(absent) cannot fire through re-entrancy.
* **register_local 1731: `local_location_to_file_id_.assign(location_key, main_file_id);`** This is required for exact semantics: the old code rewrote the map value through the reference, for new and for existing entries.
* **register_file:** the lambda becomes `[&](const auto &location, FileLocationIndex &index, FileLocationIndex::Key &key) -> bool`. new_cnt uses the booleans. Write-back at 2009-2018 is `assign(key, main_file_id)` for each new key, before try_forget_file_id (2019).
* **Unchanged:** the destructor and tear_down. They use only move and size().

### 3.5 Statistics (the S0 draft, `s0-patchgen/p0003.diff`, unmerged)

* `get_memory_object_counts`: no change (`.size()`).
* `get_file_registry_statistics` **must change**:
  * `location_index_size` = sum of the three `get_memory_size()` values, plus the existing terms for remote_location_info_ and file_hash_to_file_id_. The `get_map_node_size<std::pair<const …>>` terms would still compile but report sizes of maps that no longer exist.
  * Drop the scaled `remote_key_size`, `local_key_size` and `generate_key_size` for the indexes; keep them only for remote_location_info_, which is always empty here.
  * `file_ids` = `file_id_info_.get_memory_size() + empty_file_ids_.size() * sizeof(int32)`.
* The S0 hunks in register_* (the `last_access_` stamping) sit next to the lines Stage 1a deletes, and its `find_file_node(other_id)` sits next to the Stage-2 register_remote change. Author S0 → 1a → 2 in that order in the one td-patch 0003. The README rule that "patches change different files" forbids splitting FileManager.cpp across patches.

### 3.6 Tests and rollout (resolves crit_perf §5)

1. **`file-index-test`** (EXCLUDE_FROM_ALL, linked to tdcore, added to test/run_all.sh). It is a port of E/fp_diff_prod.cpp:
   * an all-pairs check that "map-equivalent ⟺ equal key", over pools covering every remote variant and every PhotoSizeSource kind, external dc, web dc ≠ 0 (built by parse), FullLegacy (built by parse) and random ignored fields;
   * random find / insert / assign sequences against std::map;
   * the five mutation cases as explicit pairs;
   * the SipHash known-answer vector.
2. **An in-situ driver test** (E/idx_driver.cpp with fake auth), as in §0.
3. **Optional compile-time check mode** (`TD_FILE_INDEX_CHECK`): the old std::maps are kept beside the index (prototype: E/make_idx.py, 114,000 checks, 0 mismatches). On a mismatch it logs, counts and uses the std::map result. Run it on one canary shard or process for ≥7 days. This covers paths the offline driver cannot reach: the FromServer early return, the merge path of register_local after downloads, on_file_unlink and recheck.
4. **Rollback** is the previous binary. Index state is per instance and in memory only (bots have no FileDb), so a restart rebuilds it.
5. **No runtime switch.** It would keep both implementations in production.

## 4. Interaction with Stage 3 (cold nodes, the FromServer bit)

* **The index holds FileIds, never nodes.** Spilling, restoring, compaction and merges never touch it. A cold node does not need its keys in its record.
* **register_remote's hit path is index → FileId → `file_id_info_[id].node_id_` (inline after 1a) → slot.**
  * Stage 3 must replace `get_file_node(other_id)->remote_.full_source` (in S0: `find_file_node`) with a non-restoring peek of the FromServer bit cached in the tagged slot.
  * The bit is exact, because a cold node is frozen.
  * Stage 2 does not change which node is consulted.
* **Stage 3's ≈76-78 B per cold file assumes FpIndex** (≈22 B/key × 1.15 keys per file) and inline FileIdInfo (8 B). Without them a cold file keeps ≈324 B (est.). Registries after each combination are in §0.
* **No coupling in code.** Stages 1-2 add no timer and no scheduler-0 sweep (arch crit_perf defects 19-20 are unaffected), and they lower CPU per lookup. Stage 3's D4 slot type is independent of the new containers.

## 5. Savings on the reference workload (est. from measured components)

| Stage | Before | After | Saving |
|---|---|---|---:|
| 1a | FileIdInfo chunks | inline | -21.9 MiB |
| 2, with 1b skipped | remote map 106.8 + key refs 32.0 + local 20.3 = 159.1 MiB | 806,063 keys × 21.3-22.4 B = 16.4-17.2 MiB | -142 MiB |
| 1a + 2 together | 606 MiB registry | ≈442 MiB | -27% |

Measured whole-instance effect in the driver: -206 B per file (-19.6% heap growth).

RSS: the binary deploy restarts every instance, so the structures never grow at all. The "used heap ≠ RSS" caveat (crit_perf §1.4) concerns Stage 3's runtime freeing, not Stages 1-2.

## 6. Risks and unknowns

* **A wrong field set** would send the wrong file to users. This is now covered by the exact encoding, differential and mutation tests and the in-situ run. Keep the test in CI and run the check-mode canary.
* **A new kind of stall:** a shard rehash costs about 0.1-0.2 ms at 0.8M keys per instance and about ≥0.8 ms at 8M. Production per-instance key counts are unknown; S0 metrics give them. If any instance exceeds ~4M keys, raise SHARD_BITS or make rehash incremental.
* **Small instances:** +2.7 KiB at 10 keys per index. Negligible (est.).
* **Not verified:**
  * a full TDLib build with the real (unpadded) layout. Only FileManager.cpp was compile-checked with it; the run used a layout-identical padded variant, with Requests.cpp recompiled;
  * the call sites the offline driver cannot reach (listed in §3.6);
  * exhaustive re-entrancy analysis (made irrelevant by the rewrite);
  * production key lengths: the fingerprint costs 17-92 ns at the measured lengths.

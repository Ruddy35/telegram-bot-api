// ss.cpp -- label savings-measured: Stage 3 (cold RAM tier) ALONE on the fm_mem reference workload.
// Node construction and registry are copied verbatim from spill/memory/fm_mem.cpp (same RNG, same order), so the
// baseline must reproduce runs/default.txt (606.2 MiB). Then cold nodes are replaced by records:
//   --store=malloc : one malloc per record (slot holds the record pointer, tag bit 0)
//   --store=block  : records packed into malloc(4080) slotted blocks (16 B header, u16 offsets), block table 32 B/block
//   --store=none   : only measure record-size distributions of all codecs
// Codecs (real bytes produced from each real FileNode):
//   tl       : the feasibility prototype's TL record of a whole node (proto_record.inc store_node)
//   var      : C2+ grammar with every trick off (absolute ids, literal paths, literal names, no same-as-previous)
//   c1lit    : standalone C2+ record (anchor), files-dir prefix table, literal remote_name (spec v1, D-17)
//   c1canon  : same, remote_name stored as canonical stem + ext code when it has TDLib's canonical form
//   c2p      : C2+ in blocks: chains of 16, SAME_REMOTE / SAME_OWNER, prefix table, literal remote_name (spec v1)
//   c2pcanon : c2p with canonical remote_name (what the spec's 37-49 B estimate implicitly assumes)
//   const:N  : N bytes per record
// `#define private public` is used ONLY in this scratch harness (emulates FileManager's friend access).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>

#include "td/actor/actor.h"
#include "td/utils/common.h"
#include "td/utils/ObjectPool.h"
#include "td/utils/Variant.h"
#include "td/utils/Container.h"
#include "td/utils/Enumerator.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/WaitFreeVector.h"
#include "td/utils/Promise.h"
#include "td/utils/optional.h"
#include "td/utils/buffer.h"
#include "td/utils/Status.h"
#include "td/utils/algorithm.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#define private public
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/Version.h"
#include "td/telegram/files/FileManager.h"
#undef private
// ---------------- allocation accounting (all operator new in the process) ----------------
static size_t g_allocs = 0;
static size_t g_chunk = 0;
static inline size_t chunk_of(const void *p) {
  return p ? malloc_usable_size(const_cast<void *>(p)) + 8 : 0;
}
void *operator new(std::size_t n) {
  void *p = std::malloc(n ? n : 1);
  if (!p) std::abort();
  g_allocs++;
  g_chunk += chunk_of(p);
  return p;
}
void *operator new[](std::size_t n) {
  return operator new(n);
}
void *operator new(std::size_t n, const std::nothrow_t &) noexcept {
  void *p = std::malloc(n ? n : 1);
  if (p) {
    g_allocs++;
    g_chunk += chunk_of(p);
  }
  return p;
}
void *operator new[](std::size_t n, const std::nothrow_t &t) noexcept {
  return operator new(n, t);
}
void operator delete(void *p) noexcept {
  if (p) {
    g_allocs--;
    g_chunk -= chunk_of(p);
    std::free(p);
  }
}
void operator delete[](void *p) noexcept {
  operator delete(p);
}
void operator delete(void *p, std::size_t) noexcept {
  operator delete(p);
}
void operator delete[](void *p, std::size_t) noexcept {
  operator delete(p);
}

using namespace td;

// ---------------- legal access to private members (explicit instantiation ignores access) ----------------
template <class Tag, typename Tag::type M>
struct Rob {
  friend typename Tag::type get(Tag) {
    return M;
  }
};
#define ROB(NAME, Cls, mem, ...)                \
  struct NAME {                                 \
    using type = __VA_ARGS__ Cls::*;            \
    friend type get(NAME);                      \
  };                                            \
  template struct Rob<NAME, &Cls::mem>;

ROB(N_local, FileNode, local_, LocalFileLocation)
ROB(N_remote, FileNode, remote_, NewRemoteFileLocation)
ROB(N_size, FileNode, size_, int64)
ROB(N_expected, FileNode, expected_size_, int64)
ROB(N_rname, FileNode, remote_name_, string)
ROB(N_url, FileNode, url_, string)
ROB(N_owner, FileNode, owner_dialog_id_, DialogId)
ROB(N_key, FileNode, encryption_key_, FileEncryptionKey)
ROB(N_ids, FileNode, file_ids_, vector<FileId>)
ROB(N_main, FileNode, main_file_id_, FileId)
ROB(N_mainprio, FileNode, main_file_id_priority_, int8)
ROB(N_gen, FileNode, generate_, unique_ptr<FullGenerateFileLocation>)
ROB(N_reupload, FileNode, last_successful_force_reupload_time_, double)
ROB(E_keyiv, FileEncryptionKey, key_iv_, string)

#define F(node, tag) ((node).*get(tag{}))

// sizes of private nested types
static size_t g_size_fileidinfo, g_size_gdoc, g_size_dummy;
template <class T, size_t *Out>
struct SizeReporter {
  static const bool reg;
};
template <class T, size_t *Out>
const bool SizeReporter<T, Out>::reg = (*Out = sizeof(T), true);
template struct SizeReporter<FileManager::FileIdInfo, &g_size_fileidinfo>;

// replica of FileManager::FileIdInfo (FileManager.h:830)
struct FileInfoStub {
  virtual ~FileInfoStub() = default;
};
struct FileIdInfoRep {
  int32 node_id_{0};
  unique_ptr<FileInfoStub> file_info_;  // always nullptr: STORE_FILE_INFO == false (FileManager.h:651)
  bool pin_flag_{false};
};

using NodesVec = WaitFreeVector<unique_ptr<FileNode>>;
using InfosVec = WaitFreeVector<unique_ptr<FileIdInfoRep>>;
using IntVec = WaitFreeVector<int32>;
ROB(W_nodes, NodesVec, storage_, std::vector<std::vector<unique_ptr<FileNode>>>)
ROB(W_infos, InfosVec, storage_, std::vector<std::vector<unique_ptr<FileIdInfoRep>>>)
ROB(W_ints, IntVec, storage_, std::vector<std::vector<int32>>)

template <class V, class Tag>
size_t wfv_bytes(V &v, Tag) {
  auto &st = v.*get(Tag{});
  size_t r = chunk_of(st.data());
  for (auto &inner : st) r += chunk_of(inner.data());
  return r;
}

// ---------------- measurement ----------------
struct Snap {
  size_t used, arena, mmap, fre, rss, anon, allocs, chunk;
};
static size_t read_status_kb(const char *key) {
  FILE *f = std::fopen("/proc/self/status", "r");
  char line[256];
  size_t v = 0, kl = std::strlen(key);
  while (f && std::fgets(line, sizeof line, f)) {
    if (std::strncmp(line, key, kl) == 0) {
      v = std::strtoull(line + kl, nullptr, 10);
      break;
    }
  }
  if (f) std::fclose(f);
  return v * 1024;
}
static Snap snap() {
  struct mallinfo2 mi = mallinfo2();
  Snap s;
  s.used = mi.uordblks + mi.hblkhd;
  s.arena = mi.arena;
  s.mmap = mi.hblkhd;
  s.fre = mi.fordblks;
  s.rss = read_status_kb("VmRSS:");
  s.anon = read_status_kb("RssAnon:");
  s.allocs = g_allocs;
  s.chunk = g_chunk;
  return s;
}
static double MiB(double x) {
  return x / 1048576.0;
}
static void print_snap(const char *what, const Snap &s) {
  std::printf("  [%s] used(uordblks+hblkhd)=%.1f MiB arena=%.1f free_in_arena=%.1f mmap=%.1f RSS=%.1f RssAnon=%.1f live_new_allocs=%zu live_new_chunks=%.1f MiB\n",
              what, MiB(s.used), MiB(s.arena), MiB(s.fre), MiB(s.mmap), MiB(s.rss), MiB(s.anon), s.allocs, MiB(s.chunk));
}
static void print_delta(const char *what, const Snap &a, const Snap &b, size_t n) {
  double du = (double)b.used - (double)a.used, dr = (double)b.rss - (double)a.rss;
  long long dalloc = (long long)b.allocs - (long long)a.allocs;
  std::printf("  delta %-44s used %+9.1f MiB (%+7.1f B/node)  RSS %+9.1f MiB  allocs %+lld (%+.2f/node)\n", what,
              MiB(du), du / (double)n, MiB(dr), dalloc, (double)dalloc / (double)n);
}
static double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static size_t str_heap(const string &s) {
  return s.capacity() > 15 ? chunk_of(s.data()) : 0;
}

// ---------------- workload generator ----------------
enum Cat { C_PHOTO, C_THUMB, C_DOC, C_VIDEO, C_AUDIO, C_VOICE, C_ANIM, C_STICKER, C_VNOTE, C_COUNT };
static const char *cat_name[C_COUNT] = {"photo_size", "thumbnail", "document", "video", "audio",
                                        "voice", "animation", "sticker", "video_note"};
static const char *cat_dir[C_COUNT] = {"photos", "thumbnails", "documents", "videos", "music",
                                       "voice", "animations", "stickers", "video_notes"};
static const FileType cat_type[C_COUNT] = {FileType::Photo,     FileType::Thumbnail, FileType::Document,
                                           FileType::Video,     FileType::Audio,     FileType::VoiceNote,
                                           FileType::Animation, FileType::Sticker,   FileType::VideoNote};
// message media mix (per received message with media), thumbnail probability per media type
static const double msg_w[C_COUNT] = {0.30, 0, 0.15, 0.12, 0.04, 0.10, 0.06, 0.20, 0.03};
static const double thumb_p[C_COUNT] = {0, 0, 0.30, 1.0, 0.50, 0, 1.0, 0.90, 1.0};

struct Options {
  size_t n = 700056;
  double download = 0.30;  // probability that the bot calls getFile for the main file of a received message
  double upload = 0.05;    // probability that a media message was uploaded by the bot (multipart) instead of received
  double url = 0.0;        // probability that a media message was sent by the bot by HTTP URL (register_url)
  bool noise = false;      // interleave transient and long-lived foreign allocations (closer to a real heap)
  bool oldest = false;     // spill the oldest 95% instead of a random 95%
  double cold = 0.95;
  string disk = "spill.bin";
  int zlevel = 3;
  bool blobs = true;
};

struct Rng {
  std::mt19937_64 g;
  explicit Rng(uint64 s) : g(s) {
  }
  uint64 u64() {
    return g();
  }
  double d() {
    return std::uniform_real_distribution<double>(0, 1)(g);
  }
  int64 range(int64 a, int64 b) {
    return std::uniform_int_distribution<int64>(a, b)(g);
  }
  string bytes(size_t n) {
    string r(n, '\0');
    for (auto &c : r) c = static_cast<char>(g() & 255);
    return r;
  }
  string alnum(size_t n) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    string r(n, 'a');
    for (auto &c : r) c = a[g() % 64];
    return r;
  }
};

struct Dialog {
  int64 id;
  bool channel;
};

// ---------------- registry (FileManager members) ----------------
struct Registry {
  InfosVec file_id_info_;
  IntVec empty_file_ids_;
  NodesVec file_nodes_;
  std::map<FullRemoteFileLocation, FileId> remote_location_to_file_id_;
  std::map<FullLocalFileLocation, FileId> local_location_to_file_id_;
  std::map<FullGenerateFileLocation, FileId> generate_location_to_file_id_;
  WaitFreeHashMap<string, FileId> file_hash_to_file_id_;

  Registry() {
    next_file_id();
    next_file_node_id();
  }
  FileId next_file_id() {  // FileManager.cpp:4756
    if (!empty_file_ids_.empty()) {
      auto res = empty_file_ids_.back();
      empty_file_ids_.pop_back();
      return FileId{res, 0};
    }
    FileId res(static_cast<int32>(file_id_info_.size()), 0);
    file_id_info_.push_back(make_unique<FileIdInfoRep>());
    return res;
  }
  int32 next_file_node_id() {  // FileManager.cpp:4768
    auto res = static_cast<int32>(file_nodes_.size());
    file_nodes_.emplace_back(nullptr);
    return res;
  }
  FileIdInfoRep *info(FileId id) {
    return file_id_info_[id.get()].get();
  }
  FileNode *node(FileId id) {
    return file_nodes_[info(id)->node_id_].get();
  }

  // FileManager::register_remote (FileManager.cpp:1747) for a location not seen before, bots: map branch
  FileId register_remote(FullRemoteFileLocation location, DialogId owner, int64 size, string remote_name) {
    auto &other_id = remote_location_to_file_id_[location];
    if (other_id.is_valid()) {
      return other_id;  // already received from server: no new FileId (FileManager.cpp:1777-1781)
    }
    auto url = location.get_url();
    FileId file_id = next_file_id();
    other_id = file_id;
    auto node_id = next_file_node_id();
    file_nodes_[node_id] = td::make_unique<FileNode>(
        LocalFileLocation(), NewRemoteFileLocation(RemoteFileLocation(std::move(location)), FileLocationSource::FromServer),
        nullptr, size, 0, std::move(remote_name), std::move(url), owner, FileEncryptionKey(), file_id,
        static_cast<int8>(1));
    auto *fi = info(file_id);
    fi->node_id_ = node_id;
    fi->pin_flag_ = true;
    return file_id;
  }

  // register_local (FileManager.cpp:1690) of a new path; returns new pinned FileId when merge_into is invalid
  FileId register_local_new(FullLocalFileLocation location, int64 size, FileId merge_into) {
    auto &file_id = local_location_to_file_id_[location];
    file_id = next_file_id();
    auto x_id = file_id;
    auto node_id = next_file_node_id();
    file_nodes_[node_id] = td::make_unique<FileNode>(LocalFileLocation(std::move(location)), NewRemoteFileLocation(),
                                                     nullptr, size, 0, string(), string(), DialogId(),
                                                     FileEncryptionKey(), x_id, static_cast<int8>(0));
    info(x_id)->node_id_ = node_id;
    if (!merge_into.is_valid()) {
      info(x_id)->pin_flag_ = true;
      return x_id;
    }
    // merge(x = new local, y = remote): y survives (main_file_id_priority 1 > 0), local copied into it
    auto main = merge_keep_y(x_id, merge_into);
    // try_forget_file_id(x) (FileManager.cpp:1633): unpinned and not main
    td::remove(F(*node(main), N_ids), x_id);
    *info(x_id) = FileIdInfoRep();
    empty_file_ids_.push_back(x_id.get());
    file_id = main;
    return main;
  }

  // FileManager::register_url -> do_register_generate (FileManager.cpp:1821-1862)
  FileId register_url(string url, FileType file_type, DialogId owner) {
    auto generate = td::make_unique<FullGenerateFileLocation>(file_type, url, "#url#");
    auto &file_id = generate_location_to_file_id_[*generate];
    file_id = next_file_id();
    auto node_id = next_file_node_id();
    file_nodes_[node_id] = td::make_unique<FileNode>(LocalFileLocation(), NewRemoteFileLocation(), std::move(generate), 0,
                                                     0, string(), std::move(url), owner, FileEncryptionKey(), file_id,
                                                     static_cast<int8>(0));
    info(file_id)->node_id_ = node_id;
    info(file_id)->pin_flag_ = true;
    return file_id;
  }
  // merge(received remote x, url node y): x survives (priority 1), generate_ moved, url_ copied (merge_choose_name)
  void merge_url_into_remote(FileId url_id, FileId remote_id) {
    auto u_node_id = info(url_id)->node_id_;
    auto r_node_id = info(remote_id)->node_id_;
    FileNode *u = file_nodes_[u_node_id].get();
    FileNode *r = file_nodes_[r_node_id].get();
    r->set_generate_location(std::move(F(*u, N_gen)));
    r->set_url(F(*u, N_url));
    append(F(*r, N_ids), F(*u, N_ids));
    for (auto id : F(*u, N_ids)) info(id)->node_id_ = r_node_id;
    file_nodes_[u_node_id] = nullptr;
  }

  // the parts of FileManager::merge (FileManager.cpp:2193-2442) that touch memory when y keeps its node
  FileId merge_keep_y(FileId x_id, FileId y_id) {
    auto x_node_id = info(x_id)->node_id_;
    auto y_node_id = info(y_id)->node_id_;
    FileNode *x = file_nodes_[x_node_id].get();
    FileNode *y = file_nodes_[y_node_id].get();
    if (F(*x, N_local).type() == LocalFileLocation::Type::Full) {
      y->set_local_location(F(*x, N_local), -1, -1);
    }
    append(F(*y, N_ids), F(*x, N_ids));
    for (auto id : F(*x, N_ids)) {
      info(id)->node_id_ = y_node_id;
    }
    file_nodes_[x_node_id] = nullptr;
    return F(*y, N_main);
  }
};

// ---------------- node accounting ----------------
struct NodeCost {
  size_t node = 0, fref = 0, rname = 0, url = 0, path = 0, ids = 0, other = 0, gen = 0;
  size_t total() const {
    return node + fref + rname + url + path + ids + other + gen;
  }
};
static NodeCost node_cost(FileNode &n) {
  NodeCost c;
  c.node = chunk_of(&n);
  auto &rem = F(n, N_remote);
  if (rem.full) {
    auto &full = rem.full.value();
    // file_reference_ is private; get_file_reference() returns a Slice of it
    auto fr = full.get_file_reference();
    if (fr.size() > 15) c.fref = chunk_of(fr.data());
    if (full.is_web()) c.url += 0;  // url_ of WebRemoteFileLocation: no web files in this model
  }
  if (rem.partial) c.other += chunk_of(rem.partial.get());
  c.rname = str_heap(F(n, N_rname));
  c.url = str_heap(F(n, N_url));
  auto &loc = F(n, N_local);
  if (loc.type() == LocalFileLocation::Type::Full) c.path = str_heap(loc.full().path_);
  auto &ids = F(n, N_ids);
  c.ids = ids.capacity() ? chunk_of(ids.data()) : 0;
  c.other += str_heap(F(F(n, N_key), E_keyiv));
  if (auto *g = F(n, N_gen).get()) c.gen = chunk_of(g) + str_heap(g->original_path_) + str_heap(g->conversion_);
  return c;
}


// ---------------- prototype TL record of a whole node ----------------
namespace td {
namespace spill_proto {
#include "proto_record.inc"
}  // namespace spill_proto
namespace tlmin {
#include "cold_codec.inc"
}  // namespace tlmin
namespace tlidp {
#include "cold_codec_idp.inc"
}  // namespace tlidp
}  // namespace td
static bool g_tlmin = false;
static bool g_tlidp = false;
static bool g_idprefix = false;  // synthesis: remote_name stored as suffix when it starts with the decimal location id (flag bit, lossless)  // synthesis: design-tl-minimal record (uint32 length + presence-flag TL dump)

static void encode_tl(const FileNode &n, string &out) {
  if (g_tlmin) {
    TlStorerCalcLength c2;
    if (g_tlidp) td::tlidp::cold_store(n, c2); else td::tlmin::cold_store(n, c2);
    out.assign(4 + c2.get_length(), '\0');
    uint32 len32 = static_cast<uint32>(c2.get_length());
    std::memcpy(&out[0], &len32, 4);
    TlStorerUnsafe s2(MutableSlice(out).ubegin() + 4);
    if (g_tlidp) td::tlidp::cold_store(n, s2); else td::tlmin::cold_store(n, s2);
    CHECK(td::tlmin::cold_can_spill(n));
    return;
  }
  TlStorerCalcLength calc;
  td::spill_proto::store_node(n, calc);
  out.assign(calc.get_length(), '\0');
  TlStorerUnsafe st(MutableSlice(out).ubegin());
  td::spill_proto::store_node(n, st);
}

// ---------------- C2+ encoder (spec §7.5.2), size-exact; decoder not needed for the memory model ----------------
struct Codec {
  bool chain;   // same-as-previous refs and deltas against the previous record (blocks only)
  bool prefix;  // files-dir prefix table for local paths
  bool canon;   // canonical remote_name (stem + ext code), NOT in spec v1 (D-17)
  bool deltas;  // node_delta / main_delta; false = absolute varints ("varints and flags only")
};
struct Prev {
  int32 node_id = 0, main_id = 0;
  int K = 0, dc = 0;
  int64 id = 0, ah = 0;
  string fref;
  bool inv = false;
  bool has_owner = false;
  int64 owner = 0;
};
static vector<string> g_prefixes;  // longest first
static const char *kExt[] = {"jpg", "webp", "png", "mp4", "oga", "pdf", "tgs", "webm", "mp3", "gif", "jpeg", "zip",
                             "docx", "xlsx", "txt", "csv"};

struct Out {
  string &s;
  void u8(uint32 v) {
    s.push_back(static_cast<char>(v & 255));
  }
  void raw64(uint64 v) {
    s.append(reinterpret_cast<const char *>(&v), 8);
  }
  void var(uint64 v) {
    while (v >= 0x80) {
      s.push_back(static_cast<char>((v & 0x7f) | 0x80));
      v >>= 7;
    }
    s.push_back(static_cast<char>(v));
  }
  void zz(int64 v) {
    var((static_cast<uint64>(v) << 1) ^ static_cast<uint64>(v >> 63));
  }
  void str(Slice v) {
    var(v.size());
    s.append(v.data(), v.size());
  }
  void dialog(int64 id) {  // §7.5.1 with escape tag 3
    if (id > 0 && id < (int64(1) << 62)) {
      var(static_cast<uint64>(id) << 2);
    } else if (id < -1000000000000LL && id > -2000000000000LL) {
      var((static_cast<uint64>(-1000000000000LL - id) << 2) | 1);
    } else if (id > -(int64(1) << 61) && id < (int64(1) << 61)) {
      uint64 z = (static_cast<uint64>(id) << 1) ^ static_cast<uint64>(id >> 63);
      var((z << 2) | 2);
    } else {
      var(3);
      raw64(static_cast<uint64>(id));
    }
  }
};

// remote kind per §7.5.3 (only the branches the synthetic population can reach are exact; others -> 7)
static int remote_kind(const FileNode &n) {
  if (!n.remote_.full) return 0;
  const auto &L = n.remote_.full.value();
  if (L.is_web()) return 7;
  if (L.is_common()) return 1;
  if (L.is_photo()) {
    const auto &src = L.photo().source_;
    if (src.get_type("ss") == PhotoSizeSource::Type::Thumbnail && src.thumbnail().file_type == L.file_type_) return 2;
    return 7;
  }
  return 7;
}
static string canonical_stem(const FileNode &n, int K) {
  const auto &L = n.remote_.full.value();
  if (K == 1) return std::to_string(static_cast<uint64>(L.common().id_));
  if (K == 2)
    return std::to_string(static_cast<uint64>(L.photo().id_)) + "_" +
           std::to_string(L.photo().source_.thumbnail().thumbnail_type.type);
  return string();
}

// encodes one record; `anchor` = no reference to prev; base_node_id = node id of record 0 of the block (anchors)
static void encode_c2p(const FileNode &n, int32 node_id, bool anchor, int32 base_node_id, const Prev &prev,
                       const Codec &c, string &dst, Prev &ctx) {
  dst.clear();
  Out o{dst};
  int K = remote_kind(n);
  const FullRemoteFileLocation *L = n.remote_.full ? &n.remote_.full.value() : nullptr;
  int dc = 0;
  int64 id = 0, ah = 0;
  Slice fref;
  bool inv = false;
  if (L != nullptr && K >= 1 && K <= 5) {
    dc = L->dc_id_.get_raw_id();
    fref = L->file_reference_;
    inv = fref == Slice("#");
    if (inv) fref = Slice();
    if (K == 1) id = L->common().id_, ah = L->common().access_hash_;
    else id = L->photo().id_, ah = L->photo().access_hash_;
  }
  bool same_remote = c.chain && !anchor && K >= 1 && K <= 5 && prev.K >= 1 && prev.K <= 5 &&
                     ((K == 3 || K == 4) == (prev.K == 3 || prev.K == 4)) && prev.dc == dc && prev.id == id &&
                     prev.ah == ah && prev.inv == inv && Slice(prev.fref) == fref;
  bool has_owner = n.owner_dialog_id_.is_valid();
  int64 owner = n.owner_dialog_id_.get();
  bool same_owner = c.chain && !anchor && has_owner && prev.has_owner && prev.owner == owner;
  bool local = n.local_.type() == LocalFileLocation::Type::Full;
  bool gen = n.generate_ != nullptr;
  int expected_mode = n.expected_size_ == 0 ? 0 : n.expected_size_ == n.size_ ? 1 : 2;
  bool rname = !n.remote_name_.empty();
  int url_mode = n.url_.empty() ? 0 : (gen && n.url_ == n.generate_->original_path_) ? 1 : 2;
  bool ids = !(n.file_ids_.size() == 1 && n.file_ids_[0] == n.main_file_id_);
  uint64 flags = (n.is_download_offset_dirty_ ? 1 : 0) | (n.is_download_limit_dirty_ ? 2 : 0) |
                 (n.get_by_hash_ ? 4 : 0) | (!n.can_search_locally_ ? 8 : 0) | (n.need_reload_photo_ ? 16 : 0) |
                 (n.pmc_changed_flag_ ? 32 : 0) | (n.info_changed_flag_ ? 64 : 0) |
                 (n.upload_prefer_small_ ? 128 : 0) | (n.ignore_download_limit_ ? 256 : 0);
  bool dlstate = n.download_offset_ != 0 || n.private_download_limit_ != 0 || n.local_ready_prefix_size_ != 0;
  double frt_default = -1e10;
  bool frtime = std::memcmp(&n.last_successful_force_reupload_time_, &frt_default, 8) != 0;
  bool full = L != nullptr;
  bool state = n.remote_.full_source != (full ? FileLocationSource::FromServer : FileLocationSource::None) ||
               n.remote_.is_full_alive != full || n.main_file_id_priority_ != (full ? 1 : 0);
  uint32 ext = (ids ? 1 : 0) | (flags ? 2 : 0) | (dlstate ? 4 : 0) | (frtime ? 8 : 0) | (state ? 16 : 0);
  // node_delta
  if (!c.deltas) o.var(static_cast<uint64>(node_id));
  else o.zz(anchor ? int64(node_id) - base_node_id : int64(node_id) - prev.node_id);
  o.u8(static_cast<uint32>(K) | (local ? 8 : 0) | (gen ? 16 : 0) | (same_remote ? 32 : 0) | (has_owner ? 64 : 0) |
       (same_owner ? 128 : 0));
  o.u8(static_cast<uint32>(expected_mode) | (rname ? 4 : 0) | (static_cast<uint32>(url_mode) << 3) | (inv ? 32 : 0) |
       (n.need_load_from_pmc_ ? 64 : 0) | (ext ? 128 : 0));
  if (ext) o.u8(ext);
  if (K >= 1 && K <= 5) {
    int code = (dc >= 0 && dc <= 6 && !same_remote) ? dc : (same_remote ? 0 : 7);
    o.u8(static_cast<uint32>(L->file_type_) | (static_cast<uint32>(code) << 5));
    if (code == 7) o.zz(L->dc_id_.get_value());
  }
  if (K >= 1 && K <= 5 && !same_remote) {
    o.str(fref);
    o.raw64(static_cast<uint64>(id));
    o.raw64(static_cast<uint64>(ah));
  }
  if (K == 2) o.u8(static_cast<uint32>(L->photo().source_.thumbnail().thumbnail_type.type));
  if (K == 7) o.str(td::serialize(*L));
  if (local) {
    const auto &f = n.local_.full();
    size_t pid = 0;
    Slice rest = f.path_;
    if (c.prefix) {
      for (size_t i = 0; i < g_prefixes.size(); i++) {
        if (begins_with(f.path_, g_prefixes[i])) {
          pid = i + 1;
          rest = Slice(f.path_).substr(g_prefixes[i].size());
          break;
        }
      }
    }
    o.u8(static_cast<uint32>(f.file_type_));
    o.u8(static_cast<uint32>(pid));
    o.str(rest);
    o.raw64(f.mtime_nsec_);
  }
  if (gen) {
    o.u8(static_cast<uint32>(n.generate_->file_type_));
    o.str(n.generate_->original_path_);
    if (n.generate_->conversion_ == "#url#") o.u8(1);
    else o.u8(0), o.str(n.generate_->conversion_);
  }
  if (has_owner && !same_owner) o.dialog(owner);
  o.zz(n.size_);
  if (expected_mode == 2) o.zz(n.expected_size_);
  if (rname) {
    bool done = false;
    if (c.canon && (K == 1 || K == 2)) {
      string stem = canonical_stem(n, K);
      const string &nm = n.remote_name_;
      if (nm.size() > stem.size() + 1 && nm.compare(0, stem.size(), stem) == 0 && nm[stem.size()] == '.') {
        for (const char *e : kExt) {
          if (nm.compare(stem.size() + 1, string::npos, e) == 0) {
            o.u8(0);  // canonical marker + ext code in one byte (as compact.h)
            done = true;
            break;
          }
        }
      }
    }
    if (!done && g_idprefix && L != nullptr && K >= 1 && K <= 5) {
      string ids = std::to_string(static_cast<uint64>(K == 1 ? L->common().id_ : L->photo().id_));
      const string &nm = n.remote_name_;
      if (nm.size() >= ids.size() && nm.compare(0, ids.size(), ids) == 0) {
        o.str(Slice(nm).substr(ids.size()));  // the presence of the prefix is one spare flag bit (not counted)
        done = true;
      }
    }
    if (!done) o.str(n.remote_name_);
  }
  if (url_mode == 2) o.str(n.url_);
  int32 main = n.main_file_id_.get();
  if (!c.deltas) o.var(static_cast<uint64>(main));
  else o.zz(anchor ? int64(main) - node_id : int64(main) - prev.main_id);
  if (ids) {
    o.var(n.file_ids_.size());
    size_t mi = 0;
    for (size_t i = 0; i < n.file_ids_.size(); i++)
      if (n.file_ids_[i] == n.main_file_id_) mi = i;
    o.var(mi);
    for (size_t i = 0; i < n.file_ids_.size(); i++)
      if (i != mi) o.zz(int64(n.file_ids_[i].get()) - main);
  }
  if (flags) o.var(flags);
  if (dlstate) o.zz(n.download_offset_), o.zz(n.private_download_limit_), o.zz(n.local_ready_prefix_size_);
  if (frtime) {
    uint64 bits;
    std::memcpy(&bits, &n.last_successful_force_reupload_time_, 8);
    o.raw64(bits);
  }
  if (state) {
    o.u8(static_cast<uint32>(n.remote_.full_source));
    o.u8(n.remote_.is_full_alive ? 1 : 0);
    o.u8(static_cast<uint32>(static_cast<uint8>(n.main_file_id_priority_)));
  }
  ctx.node_id = node_id;
  ctx.main_id = main;
  ctx.K = K;
  ctx.dc = dc;
  ctx.id = id;
  ctx.ah = ah;
  ctx.fref.assign(fref.data(), fref.size());
  ctx.inv = inv;
  ctx.has_owner = has_owner;
  ctx.owner = owner;
}

// ---------------- eligibility (spec §7.6 conditions 1-8; condition 9 "idle" is the cold selection itself) ----------------
static const char *spill_rejection(const FileNode &n) {
  if (n.upload_id_ != 0 || n.download_id_ != 0 || n.generate_id_ != 0) return "busy";
  if (n.upload_priority_ != 0 || n.download_priority_ != 0 || n.generate_priority_ != 0 ||
      n.generate_download_priority_ != 0 || n.generate_upload_priority_ != 0)
    return "busy";
  if (n.is_download_started_ || n.generate_was_update_ || n.upload_was_update_file_reference_ ||
      n.download_was_update_file_reference_)
    return "busy";
  if (n.upload_pause_.is_valid()) return "upload_pause";
  if (n.local_.type() == LocalFileLocation::Type::Partial) return "partial_local";
  if (n.remote_.partial != nullptr) return "partial_remote";
  if (!n.encryption_key_.empty()) return "encryption_key";
  if (!n.pmc_id_.empty()) return "pmc";
  bool main_found = false;
  for (auto id : n.file_ids_) {
    if (id.get_remote() != 0) return "requests";
    main_found |= id == n.main_file_id_;
  }
  if (!main_found) return "requests";
  if (n.remote_.full) {
    const auto &L = n.remote_.full.value();
    if (!L.is_web() && L.dc_id_.is_external()) return "external_dc";
    if (L.is_photo()) {
      auto t = L.photo().source_.get_type("ss");
      if (t == PhotoSizeSource::Type::Legacy || t == PhotoSizeSource::Type::StickerSetThumbnail)
        return "unsupported_source";
    }
  }
  return nullptr;
}

static inline size_t glibc_chunk(size_t n) {
  size_t c = (n + 8 + 15) & ~size_t(15);
  return c < 32 ? 32 : c;
}

// ---------------- slotted 4080-B blocks (spec §7.4) ----------------
constexpr size_t BLOCK_BYTES = 4080;
struct ColdBlock {  // 32 B as in spec §7.2
  char *data = nullptr;
  uint16 count = 0, live = 0;
  uint32 dead_bytes = 0, last_access_bound = 0;
  uint32 prev = 0, next = 0;
  uint8 list = 0;
  bool uncompactable = false;
};
static_assert(sizeof(ColdBlock) == 32, "");
struct BlockPacker {
  // simulation state; when `alloc` is true real blocks are malloc'ed and records copied
  bool alloc = false;
  vector<ColdBlock> *table = nullptr;
  size_t blocks = 0, records = 0, record_bytes = 0, anchors = 0, rollovers = 0, tail_waste = 0;
  uint32 count = 0, data_end = 16;
  int32 base = 0;
  bool open = false;
  Prev ctx;
  char *cur = nullptr;
  int64 free_space() const {  // spec §7.4: bytes available for the NEXT record (its offset entry included)
    return static_cast<int64>(BLOCK_BYTES) - data_end - 2 * (static_cast<int64>(count) + 2);
  }
  void open_block() {
    blocks++;
    count = 0;
    data_end = 16;
    open = true;
    if (alloc) {
      cur = static_cast<char *>(std::malloc(BLOCK_BYTES));
      CHECK(cur != nullptr);
      std::memset(cur, 0, 16);
      ColdBlock b;
      b.data = cur;
      table->push_back(b);
    }
  }
  void close_block() {
    tail_waste += static_cast<size_t>(std::max<int64>(0, free_space() + 2));  // + the unused offset slot
    open = false;
  }
  // returns tag (block id, index)
  template <class EncodeF>
  uint64 add(int32 node_id, EncodeF &&encode, string &scratch) {
    for (;;) {
      if (!open) open_block();
      uint32 index = count;
      bool anchor = index % 16 == 0;
      if (index == 0) base = node_id;
      Prev nctx;
      encode(node_id, anchor, base, ctx, scratch, nctx);
      if (static_cast<int64>(scratch.size()) > free_space()) {
        CHECK(index > 0);
        close_block();
        rollovers++;
        continue;
      }
      if (alloc) {
        std::memcpy(cur + data_end, scratch.data(), scratch.size());
        uint16 off = static_cast<uint16>(data_end);
        std::memcpy(cur + BLOCK_BYTES - 2 * (index + 1), &off, 2);
        auto &b = (*table)[blocks - 1];
        b.count++;
        b.live++;
      }
      data_end += static_cast<uint32>(scratch.size());
      count++;
      records++;
      anchors += anchor;
      record_bytes += scratch.size();
      ctx = std::move(nctx);
      return 1 | (uint64(index) << 2) | (uint64(blocks - 1) << 14);
    }
  }
};

static bool parse_codec(const string &name, Codec &c, bool &is_tl, size_t &const_n) {
  is_tl = false;
  const_n = 0;
  if (name == "tl") return is_tl = true;
  if (name == "tlmin") return g_tlmin = true, is_tl = true;
  if (name == "tlidp") return g_tlmin = true, g_tlidp = true, is_tl = true;
  if (name.compare(0, 6, "const:") == 0) return (const_n = std::strtoull(name.c_str() + 6, nullptr, 10)) > 0;
  if (name == "var") return c = Codec{false, false, false, false}, true;
  if (name == "c1lit") return c = Codec{false, true, false, true}, true;
  if (name == "c1idp") return g_idprefix = true, c = Codec{false, true, false, true}, true;
  if (name == "c1canon") return c = Codec{false, true, true, true}, true;
  if (name == "c2p") return c = Codec{true, true, false, true}, true;
  if (name == "c2pcanon") return c = Codec{true, true, true, true}, true;
  return false;
}

struct XOpts {
  string store = "none";
  string codec = "c2p";
  size_t batch = 1;  // 0 = all records first, then all frees
  int wait = 0;
  bool s1a = false, stats = true, trim = true, jemalloc = false;
  double progressive = 0;
  bool shuffle_spill = false;  // stats only: spill order fully random (worst case for chained records)  // > 0: spill during the build, keeping this share of the newest slots hot
} X;
static inline FileNode *hot_node(unique_ptr<FileNode> &p) {  // tagged (cold) slots read as empty
  FileNode *n = p.get();
  return (reinterpret_cast<uintptr_t>(n) & 1) != 0 ? nullptr : n;
}
// ---------------- main ----------------
int main(int argc, char **argv) {
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  Options o;
  for (int i = 1; i < argc; i++) {
    string a = argv[i];
    auto val = [&](const char *k) -> const char * {
      size_t kl = std::strlen(k);
      return a.compare(0, kl, k) == 0 ? a.c_str() + kl : nullptr;
    };
    if (auto v = val("--n=")) o.n = std::strtoull(v, nullptr, 10);
    else if (auto v = val("--download=")) o.download = std::atof(v);
    else if (auto v = val("--upload=")) o.upload = std::atof(v);
    else if (auto v = val("--url=")) o.url = std::atof(v);
    else if (auto v = val("--cold=")) o.cold = std::atof(v);
    else if (auto v = val("--disk=")) o.disk = v;
    else if (auto v = val("--zlevel=")) o.zlevel = std::atoi(v);
    else if (a == "--noise") o.noise = true;
    else if (a == "--oldest") o.oldest = true;
    else if (a == "--no-blobs") o.blobs = false;
    else if (auto v = val("--store=")) X.store = v;
    else if (auto v = val("--codec=")) X.codec = v;
    else if (auto v = val("--batch=")) X.batch = std::strtoull(v, nullptr, 10);
    else if (auto v = val("--wait=")) X.wait = std::atoi(v);
    else if (a == "--s1a") X.s1a = true;
    else if (a == "--no-stats") X.stats = false;
    else if (a == "--no-trim") X.trim = false;
    else if (a == "--jemalloc") X.jemalloc = true;
    else if (auto v = val("--progressive=")) X.progressive = std::atof(v);
    else if (a == "--shuffle-spill") X.shuffle_spill = true;
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  CHECK(g_size_fileidinfo == sizeof(FileIdInfoRep));
  std::printf("config: n=%zu download=%.2f upload=%.2f url=%.2f noise=%d select=%s cold=%.2f\n", o.n, o.download, o.upload, o.url,
              o.noise, o.oldest ? "oldest" : "random", o.cold);
  std::printf("sizeof: FileNode=%zu FileIdInfo=%zu (replica %zu) FullRemoteFileLocation=%zu FullLocalFileLocation=%zu "
              "map<FullRemote> value=%zu map<FullLocal> value=%zu\n",
              sizeof(FileNode), g_size_fileidinfo, sizeof(FileIdInfoRep), sizeof(FullRemoteFileLocation),
              sizeof(FullLocalFileLocation), sizeof(std::pair<const FullRemoteFileLocation, FileId>),
              sizeof(std::pair<const FullLocalFileLocation, FileId>));

  Rng rng(20261128);
  // chats: Zipf-like popularity over 20000 chats; 40% supergroups/channels (29-byte file references)
  vector<Dialog> dialogs(20000);
  for (auto &dg : dialogs) {
    dg.channel = rng.d() < 0.40;
    dg.id = dg.channel ? -(1000000000000LL + rng.range(1000000000LL, 2500000000LL))
                       : (rng.d() < 0.8 ? rng.range(100000000LL, 8000000000LL) : -rng.range(100000000LL, 999999999LL));
  }
  std::discrete_distribution<int> msg_dist(msg_w, msg_w + C_COUNT);
  string token = PSTRING() << rng.range(1000000000LL, 8999999999LL) << ":AA" << rng.alnum(33);
  string files_dir = "/var/lib/telegram-bot-api/" + token + "/";
  int64 perm_file_id = 0;

  // foreign allocations (noise): ring of transient blocks + long-lived per-media objects (e.g. DocumentsManager)
  vector<void *> ring(256, nullptr);
  size_t ring_pos = 0;
  vector<void *> foreign;
  auto noise_step = [&](bool media_object) {
    if (!o.noise) return;
    for (int k = 0; k < 3; k++) {
      size_t sz = static_cast<size_t>(48 << rng.range(0, 6));  // 48 B .. 3 KiB
      std::free(ring[ring_pos]);
      ring[ring_pos] = std::malloc(sz);
      ring_pos = (ring_pos + 1) % ring.size();
    }
    if (media_object) foreign.push_back(std::malloc(static_cast<size_t>(rng.range(120, 320))));
  };

  Registry reg;
  vector<uint8> node_cat;  // by node id
  vector<uint8> node_kind;  // 0 remote only, 1 downloaded, 2 uploaded, 3 sent by URL
  node_cat.reserve(o.n * 2 + 16);
  node_kind.reserve(o.n * 2 + 16);
  // harness vectors, reserved before the baseline snapshot so that they never count as registry
  vector<int32> cold_ids;
  cold_ids.reserve(o.n * 2 + 16);
  vector<FileNode *> pending;
  pending.reserve(o.n * 2 + 16);
  static const char *codec_names[] = {"tl", "var", "c1lit", "c1canon", "c2p", "c2pcanon"};
  constexpr int NCODEC = 6;
  vector<uint16> rec_len[NCODEC];
  for (auto &v : rec_len) v.reserve(o.n * 2 + 16);
  auto set_meta = [&](size_t node_id, int cat, int kind) {
    if (node_cat.size() <= node_id) {
      node_cat.resize(node_id + 1, 255);
      node_kind.resize(node_id + 1, 255);
    }
    node_cat[node_id] = static_cast<uint8>(cat);
    node_kind[node_id] = static_cast<uint8>(kind);
  };

  // ---- progressive mode: spill while the registry grows (keep the newest X.progressive share of slots hot) ----
  {
    static const char *more_dirs[] = {"profile_photos", "secret", "secret_thumbnails", "wallpapers", "passport", "temp"};
    for (auto *d : cat_dir) g_prefixes.push_back(files_dir + d + "/");
    for (auto *d : more_dirs) g_prefixes.push_back(files_dir + d + "/");
    g_prefixes.push_back(files_dir);
    std::sort(g_prefixes.begin(), g_prefixes.end(), [](const string &a, const string &b) { return a.size() > b.size(); });
  }
  Codec pcodec{};
  bool p_tl = false;
  size_t p_const = 0;
  vector<ColdBlock> ptable;
  BlockPacker ppacker;
  ppacker.alloc = true;
  ppacker.table = &ptable;
  string pscratch;
  pscratch.reserve(4096);
  size_t p_spilled = 0, p_rec_chunks = 0, p_next = 0, p_cursor = 1;
  bool p_block = X.store == "block";
  if (X.progressive > 0) {
    CHECK(parse_codec(X.codec, pcodec, p_tl, p_const));
    CHECK(X.store == "malloc" || X.store == "block");
    CHECK(p_block || !pcodec.chain);
  }
  auto p_encode = [&](FileNode &n, int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
    if (p_tl) encode_tl(n, out);
    else if (p_const) out.assign(p_const, '\x5a');
    else if (pcodec.chain) encode_c2p(n, id, anchor, base, p, pcodec, out, c2);
    else encode_c2p(n, id, true, id, Prev(), pcodec, out, c2);
  };
  auto p_spill_upto = [&](size_t limit_slot) {
    for (; p_cursor < limit_slot; p_cursor++) {
      auto &up = reg.file_nodes_[p_cursor];
      FileNode *n = up.get();
      if (n == nullptr || (reinterpret_cast<uintptr_t>(n) & 1) != 0) continue;
      if (spill_rejection(*n) != nullptr) continue;
      uint64 tag;
      int32 nid = static_cast<int32>(p_cursor);
      if (p_block) {
        tag = ppacker.add(nid, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
          p_encode(*n, id, anchor, base, p, out, c2);
        }, pscratch);
      } else {
        Prev c2;
        p_encode(*n, nid, true, nid, Prev(), pscratch, c2);
        char *q = static_cast<char *>(std::malloc(pscratch.size()));
        CHECK(q != nullptr);
        std::memcpy(q, pscratch.data(), pscratch.size());
        p_rec_chunks += chunk_of(q);
        tag = reinterpret_cast<uint64>(q) | 1;
      }
      up.release();
      delete n;
      up.reset(reinterpret_cast<FileNode *>(tag));
      p_spilled++;
    }
  };
  malloc_trim(0);
  Snap s0 = snap();
  print_snap("start", s0);
  double t_build = now_s();
  size_t live_nodes = 0;
  size_t messages = 0, downloads = 0, uploads = 0;
  int64 msg_counter = 1;
  while (live_nodes < o.n) {
    messages++;
    int mc = msg_dist(rng.g);
    auto &dg = dialogs[static_cast<size_t>(std::min<double>(19999.0, std::pow(rng.d(), 3.0) * 20000))];
    DialogId owner(dg.id);
    int64 msg_id = msg_counter++;
    // file reference of message media: 0x01 + int32 + 20 bytes (25) or 0x02 + 2 x int32 + 20 bytes (29)
    string fref;
    fref.push_back(dg.channel ? '\x02' : '\x01');
    for (int k = 0; k < (dg.channel ? 8 : 4); k++) fref.push_back(static_cast<char>((msg_id >> (8 * (k % 4))) & 255));
    fref += rng.bytes(20);
    int dc_pick = static_cast<int>(rng.d() * 100);
    int dc = dc_pick < 10 ? 1 : dc_pick < 45 ? 2 : dc_pick < 50 ? 3 : dc_pick < 90 ? 4 : 5;
    int64 id = static_cast<int64>((rng.u64() >> 2) | (1ULL << 62));  // 19 decimal digits
    int64 access_hash = static_cast<int64>(rng.u64());
    bool uploaded = rng.d() < o.upload;
    bool by_url = !uploaded && rng.d() < o.url;
    bool download = !uploaded && !by_url && rng.d() < o.download;
    FileId url_file;
    if (by_url) {
      string u = PSTRING() << "https://cdn.example.org/" << rng.alnum(static_cast<size_t>(rng.range(30, 170))) << ".jpg";
      url_file = reg.register_url(std::move(u), cat_type[mc], owner);
      live_nodes++;
    }
    FileId main_file;
    int main_cat = mc;
    FileId upload_local;
    auto make_local_path = [&](int c, const char *ext) {
      return PSTRING() << files_dir << cat_dir[c] << "/file_" << perm_file_id++ << '.' << ext;
    };
    if (uploaded) {  // register_local of the HTTP temp file first (FileManager.cpp:4268)
      string tmp = PSTRING() << "/tmp/tdlib-server-tmp" << rng.alnum(6) << '/'
                             << (mc == C_PHOTO ? string("photo.jpg") : rng.alnum(static_cast<size_t>(rng.range(6, 28))) + ".dat");
      upload_local = reg.register_local_new(FullLocalFileLocation(cat_type[mc], tmp, 1732780800000000000ULL + msg_id),
                                            rng.range(10000, 5000000), FileId());
      set_meta(static_cast<size_t>(reg.info(upload_local)->node_id_), mc, 2);
      if (mc == C_PHOTO) reg.file_hash_to_file_id_.set(rng.bytes(32), upload_local);
      live_nodes++;
    }
    if (mc == C_PHOTO) {
      static const int types3[] = {'m', 'x', 'y'};
      static const int types4[] = {'s', 'm', 'x', 'y'};
      static const int types2[] = {'m', 'x'};
      double r = rng.d();
      const int *t = r < 0.6 ? types4 : r < 0.9 ? types3 : types2;
      int cnt = r < 0.6 ? 4 : r < 0.9 ? 3 : 2;
      for (int k = 0; k < cnt; k++) {
        string name = PSTRING() << id << '_' << t[k] << ".jpg";  // PhotoSize.cpp:130, PhotoSizeSource.cpp:193
        int64 sz = (t[k] == 's' ? 1500 : t[k] == 'm' ? 20000 : t[k] == 'x' ? 70000 : 150000) + rng.range(0, 20000);
        auto fid = reg.register_remote(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, t[k]), id,
                                                              access_hash, DcId::internal(dc), fref),
                                       owner, sz, std::move(name));
        set_meta(static_cast<size_t>(reg.info(fid)->node_id_), C_PHOTO, 0);
        live_nodes++;
        main_file = fid;  // the largest size
        noise_step(false);
      }
    } else {
      string name;
      int64 sz = static_cast<int64>(std::exp(9.0 + 3.0 * rng.d()) * (mc == C_VIDEO ? 50 : 1));
      auto id_name = [&](const char *ext) { return PSTRING() << static_cast<uint64>(id) << '.' << ext; };
      double r = rng.d();
      switch (mc) {  // DocumentsManager.cpp:512-526: real file name, or "<id>.<ext>"
        case C_DOC:
          name = r < 0.7 ? rng.alnum(static_cast<size_t>(rng.range(4, 40))) + ".pdf" : id_name("pdf");
          break;
        case C_VIDEO:
          name = r < 0.2 ? string("IMG_") + rng.alnum(4) + ".MP4"
                         : r < 0.4 ? string("video_2026-11-28_12-34-") + rng.alnum(2) + ".mp4" : id_name("mp4");
          break;
        case C_AUDIO:
          name = rng.alnum(static_cast<size_t>(rng.range(10, 50))) + ".mp3";
          break;
        case C_VOICE:
          name = id_name("oga");
          break;
        case C_ANIM:
          name = r < 0.5 ? string("giphy.mp4") : id_name("mp4");
          break;
        case C_STICKER:
          name = r < 0.5 ? string("sticker.webp") : r < 0.8 ? string("AnimatedSticker.tgs") : string("sticker.webm");
          break;
        case C_VNOTE:
          name = id_name("mp4");
          break;
      }
      main_file = reg.register_remote(
          FullRemoteFileLocation(cat_type[mc], id, access_hash, DcId::internal(dc), fref), owner, sz, std::move(name));
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), mc, 0);
      live_nodes++;
      noise_step(true);
      if (rng.d() < thumb_p[mc]) {  // document thumbnail: PhotoSize with the document's id and file reference
        string tname = PSTRING() << id << '_' << static_cast<int>('m') << (mc == C_STICKER ? ".webp" : ".jpg");
        auto tid = reg.register_remote(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id,
                                                              access_hash, DcId::internal(dc), fref),
                                       owner, 5000 + rng.range(0, 10000), std::move(tname));
        set_meta(static_cast<size_t>(reg.info(tid)->node_id_), C_THUMB, 0);
        live_nodes++;
      }
    }
    if (by_url) {
      reg.merge_url_into_remote(url_file, main_file);
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), main_cat, 3);
      live_nodes--;
    }
    if (uploaded) {  // merge(uploaded local, received remote): remote node survives (FileManager.cpp:2193)
      reg.merge_keep_y(upload_local, main_file);
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), main_cat, 2);
      live_nodes--;
      uploads++;
    }
    if (download) {  // getFile: downloadFile -> on_download_ok -> register_local(merge) (FileManager.cpp:4885)
      static const char *ext[C_COUNT] = {"jpg", "jpg", "pdf", "mp4", "mp3", "oga", "mp4", "webp", "mp4"};
      auto *mn = reg.node(main_file);
      reg.register_local_new(FullLocalFileLocation(cat_type[main_cat], make_local_path(main_cat, ext[main_cat]),
                                                   1732780800000000000ULL + msg_id),
                             F(*mn, N_size), main_file);
      set_meta(static_cast<size_t>(reg.info(main_file)->node_id_), main_cat, 1);
      downloads++;
    }
    if (X.progressive > 0 && live_nodes >= p_next) {
      size_t sl = reg.file_nodes_.size();
      size_t keep = static_cast<size_t>(X.progressive * static_cast<double>(sl));
      if (sl > keep) p_spill_upto(sl - keep);
      p_next += o.n / 200;
    }
  }
  if (X.progressive > 0) {
    size_t sl = reg.file_nodes_.size();
    size_t keep = static_cast<size_t>(X.progressive * static_cast<double>(sl));
    p_spill_upto(sl - keep);
  }
  t_build = now_s() - t_build;
  Snap s1 = snap();
  print_snap("built", s1);
  size_t slots = reg.file_nodes_.size(), ids = reg.file_id_info_.size();
  std::printf("built %zu live FileNodes from %zu messages in %.2fs: %zu FileIdInfo, %zu node slots (%zu null), "
              "%zu empty_file_ids, remote map %zu, local map %zu, hash map %zu; downloads %zu uploads %zu\n",
              live_nodes, messages, t_build, ids, slots, slots - live_nodes, reg.empty_file_ids_.size(),
              reg.remote_location_to_file_id_.size(), reg.local_location_to_file_id_.size(),
              reg.file_hash_to_file_id_.calc_size(), downloads, uploads);

  // ---- per-component accounting ----
  NodeCost cat_cost[C_COUNT][4];
  size_t cat_cnt[C_COUNT][4] = {};
  NodeCost all;
  for (size_t i = 1; i < slots; i++) {
    auto *n = hot_node(reg.file_nodes_[i]);
    if (!n) continue;
    auto c = node_cost(*n);
    int ct = node_cat[i], kd = node_kind[i];
    auto &cc = cat_cost[ct][kd];
    cc.node += c.node, cc.fref += c.fref, cc.rname += c.rname, cc.url += c.url, cc.path += c.path, cc.ids += c.ids,
        cc.other += c.other, cc.gen += c.gen;
    cat_cnt[ct][kd]++;
    all.node += c.node, all.fref += c.fref, all.rname += c.rname, all.url += c.url, all.path += c.path,
        all.ids += c.ids, all.other += c.other, all.gen += c.gen;
  }
  size_t infos_bytes = 0;
  for (size_t i = 1; i < ids; i++) infos_bytes += chunk_of(reg.file_id_info_[i].get());
  size_t rmap_nodes = 0, rmap_keys = 0, lmap_nodes = 0, lmap_keys = 0;
  for (auto &kv : reg.remote_location_to_file_id_) {
    rmap_nodes += chunk_of(reinterpret_cast<const char *>(&kv) - 32);
    auto fr = kv.first.get_file_reference();
    if (fr.size() > 15) rmap_keys += chunk_of(fr.data());
  }
  for (auto &kv : reg.local_location_to_file_id_) {
    lmap_nodes += chunk_of(reinterpret_cast<const char *>(&kv) - 32);
    lmap_keys += str_heap(kv.first.path_);
  }
  size_t gmap_nodes = 0, gmap_keys = 0;
  for (auto &kv : reg.generate_location_to_file_id_) {
    gmap_nodes += chunk_of(reinterpret_cast<const char *>(&kv) - 32);
    gmap_keys += str_heap(kv.first.original_path_) + str_heap(kv.first.conversion_);
  }
  size_t wfv = wfv_bytes(reg.file_nodes_, W_nodes{}) + wfv_bytes(reg.file_id_info_, W_infos{}) +
               wfv_bytes(reg.empty_file_ids_, W_ints{});
  double N = static_cast<double>(live_nodes);
  std::printf("\n== Component breakdown (glibc chunk bytes = malloc_usable_size + 8), per live FileNode ==\n");
  auto row = [&](const char *name, size_t b) {
    std::printf("  %-52s %9.1f MiB  %7.1f B/node\n", name, MiB(static_cast<double>(b)), static_cast<double>(b) / N);
  };
  row("FileNode objects (464 B -> 480 B chunk)", all.node);
  row("  file_reference_ strings in nodes", all.fref);
  row("  remote_name_ strings in nodes", all.rname);
  row("  url_ strings in nodes", all.url);
  row("  local path strings in nodes", all.path);
  row("  file_ids_ vector buffers", all.ids);
  row("  other (partial locations, key strings)", all.other);
  row("  generate_ locations (URL sends) with strings", all.gen);
  size_t nodes_total = all.total();
  row("= FileNode with owned heap", nodes_total);
  row("FileIdInfo objects (24 B -> 32 B chunk)", infos_bytes);
  row("WaitFreeVector storage (file_nodes_, file_id_info_, empty_file_ids_)", wfv);
  row("remote_location_to_file_id_ nodes (152 B -> 160 B)", rmap_nodes);
  row("  file_reference_ copies in remote keys", rmap_keys);
  row("local_location_to_file_id_ nodes (88 B -> 96 B)", lmap_nodes);
  row("  path copies in local keys", lmap_keys);
  row("generate_location_to_file_id_ nodes (112 B -> 128 B)", gmap_nodes);
  row("  URL copies in generate keys", gmap_keys);
  size_t registry_total = nodes_total + infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys;
  row("= registry (excluding file_hash_to_file_id_)", registry_total);
  std::printf("  measured used-heap delta for the build (includes hash map, noise if any): %.1f MiB (%.1f B/node)\n",
              MiB(static_cast<double>(s1.used - s0.used)), static_cast<double>(s1.used - s0.used) / N);
  std::printf("  measured live operator-new allocations: %.2f per node; chunk bytes %.1f MiB\n",
              static_cast<double>(s1.allocs - s0.allocs) / N, MiB(static_cast<double>(s1.chunk - s0.chunk)));
  std::printf("  per file_node slot (metric file_node = file_nodes_.size() = %zu, td-patch 0001): node+heap %.1f B, "
              "registry %.1f B; per file_id (%zu): registry %.1f B\n",
              slots, static_cast<double>(nodes_total) / static_cast<double>(slots),
              static_cast<double>(registry_total) / static_cast<double>(slots), ids,
              static_cast<double>(registry_total) / static_cast<double>(ids));
  // allocation-site view: what a heap profile would attribute to FileManager code (register_*/merge) versus
  // strings created by callers (DocumentsManager/PhotoSize create file_reference and remote_name, then move them in)
  size_t fm_sites = all.node + all.ids + all.path + infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys;
  std::printf("  allocated inside FileManager code: %.1f B/node; allocated by callers and moved into nodes "
              "(file_reference_, remote_name_): %.1f B/node\n",
              static_cast<double>(fm_sites) / N, static_cast<double>(all.fref + all.rname) / N);

  std::printf("\n== Per category: nodes, bytes per node (node+owned heap) ==\n");
  static const char *kind_name[4] = {"remote", "downloaded", "uploaded", "by_url"};
  for (int ct = 0; ct < C_COUNT; ct++) {
    for (int kd = 0; kd < 4; kd++) {
      if (!cat_cnt[ct][kd]) continue;
      auto &cc = cat_cost[ct][kd];
      double k = static_cast<double>(cat_cnt[ct][kd]);
      std::printf("  %-11s %-10s %7zu (%4.1f%%)  node %5.1f fref %4.1f rname %4.1f path %5.1f ids %4.1f url %5.1f gen %5.1f = %6.1f B\n",
                  cat_name[ct], kind_name[kd], cat_cnt[ct][kd], 100.0 * k / N, cc.node / k, cc.fref / k, cc.rname / k,
                  cc.path / k, cc.ids / k, cc.url / k, cc.gen / k, cc.total() / k);
    }
  }

  // ---- rounding: requested vs chunk ----
  {
    size_t req = 0, chk = 0;
    for (size_t i = 1; i < slots; i++) {
      auto *n = hot_node(reg.file_nodes_[i]);
      if (!n) continue;
      req += sizeof(FileNode);
      chk += chunk_of(n);
      auto &s = F(*n, N_rname);
      if (s.capacity() > 15) req += s.capacity() + 1, chk += chunk_of(s.data());
      auto &ids2 = F(*n, N_ids);
      req += ids2.capacity() * sizeof(FileId);
      chk += chunk_of(ids2.data());
      auto &rem = F(*n, N_remote);
      if (rem.full) {
        auto fr = rem.full.value().get_file_reference();
        if (fr.size() > 15) req += fr.size() + 1, chk += chunk_of(fr.data());
      }
    }
    std::printf("\n  malloc rounding for nodes+rname+fref+ids: requested %.1f MiB, chunks %.1f MiB (+%.1f%%)\n",
                MiB(static_cast<double>(req)), MiB(static_cast<double>(chk)), 100.0 * (static_cast<double>(chk) / static_cast<double>(req) - 1));
  }


  // ================= Stage 3 alone =================
  if (X.progressive > 0) {
    size_t store = p_block ? ppacker.blocks * 4096 + chunk_of(ptable.data()) : p_rec_chunks;
    std::printf("\n== PROGRESSIVE Stage 3 during the build: spilled %zu of %zu live nodes (%.1f%%), store=%s codec=%s, "
                "store %.1f MiB = %.1f B/rec ==\n",
                p_spilled, live_nodes, 100.0 * static_cast<double>(p_spilled) / N, X.store.c_str(), X.codec.c_str(),
                MiB(static_cast<double>(store)), static_cast<double>(store) / static_cast<double>(p_spilled));
    std::printf("  REGISTRY (used-heap delta of the build): %.1f MiB = %.1f B per node; RSS %.1f MiB (start %.1f), arena %.1f "
                "MiB, free in arena %.1f MiB\n",
                MiB(static_cast<double>(s1.used - s0.used)), static_cast<double>(s1.used - s0.used) / N, MiB(static_cast<double>(s1.rss)),
                MiB(static_cast<double>(s0.rss)), MiB(static_cast<double>(s1.arena)), MiB(static_cast<double>(s1.fre)));
    double tt = now_s();
    malloc_trim(0);
    tt = now_s() - tt;
    Snap t1 = snap();
    print_snap("after malloc_trim(0)", t1);
    std::printf("  malloc_trim(0) took %.1f ms, returned %.1f MiB\n", tt * 1e3, MiB(static_cast<double>(s1.rss) - static_cast<double>(t1.rss)));
    std::fflush(stdout);
    std::_Exit(0);
  }
  std::printf("\n== Residual per FILE kept resident by Stage 3 alone (measured component chunks / live nodes) ==\n");
  std::printf("  slot (8 B x %zu slots incl. %zu null)          %6.1f B\n", slots, slots - live_nodes,
              8.0 * static_cast<double>(slots) / N);
  std::printf("  FileIdInfo chunk 32 B x %zu ids                 %6.1f B\n", ids, static_cast<double>(infos_bytes) / N);
  std::printf("  WaitFreeVector storage (both vectors)           %6.1f B\n", static_cast<double>(wfv) / N);
  std::printf("  remote map node 160 B                           %6.1f B\n", static_cast<double>(rmap_nodes) / N);
  std::printf("  remote map key file_reference_ copy             %6.1f B\n", static_cast<double>(rmap_keys) / N);
  std::printf("  local map node + path copy                      %6.1f B\n",
              static_cast<double>(lmap_nodes + lmap_keys) / N);
  std::printf("  = residual without the record                   %6.1f B (index/table part of the registry %.1f MiB)\n",
              static_cast<double>(infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys) / N,
              MiB(static_cast<double>(infos_bytes + wfv + rmap_nodes + rmap_keys + lmap_nodes + lmap_keys + gmap_nodes + gmap_keys)));

  // ---- optional Stage 1a: FileIdInfo inline (8 B) in pointer-stable chunks 64, 128, ..., 32768, then 32768 ----
  vector<void *> s1a_chunks;
  s1a_chunks.reserve(64);
  if (X.s1a) {
    Snap a0 = snap();
    size_t cap = 0, csz = 64;
    while (cap < ids) {
      auto *p = static_cast<uint64 *>(std::malloc(csz * 8));
      CHECK(p != nullptr);
      size_t lim = std::min(csz, ids - cap);
      for (size_t k = 0; k < lim; k++) {
        auto *fi = reg.file_id_info_[cap + k].get();
        p[k] = fi ? (static_cast<uint64>(static_cast<uint32>(fi->node_id_)) | (fi->pin_flag_ ? (uint64(1) << 32) : 0)) : 0;
      }
      s1a_chunks.push_back(p);
      cap += csz;
      if (csz < 32768) csz *= 2;
    }
    reg.file_id_info_ = InfosVec();  // frees the 24 B FileIdInfo objects and the pointer storage
    Snap a1 = snap();
    print_delta("Stage 1a emulation (inline 8 B FileIdInfo)", a0, a1, live_nodes);
  }

  // ---- eligibility and the cold set ----
  vector<int32> live_ids;
  size_t inel = 0;
  std::map<string, size_t> inel_by;
  for (size_t i = 1; i < slots; i++) {
    auto *n = hot_node(reg.file_nodes_[i]);
    if (!n) continue;
    if (auto *why = spill_rejection(*n)) {
      inel++;
      inel_by[why]++;
      continue;
    }
    live_ids.push_back(static_cast<int32>(i));
  }
  size_t n_cold = static_cast<size_t>(o.cold * static_cast<double>(live_nodes));
  if (n_cold > live_ids.size()) n_cold = live_ids.size();
  if (!o.oldest) std::shuffle(live_ids.begin(), live_ids.end(), rng.g);
  cold_ids.assign(live_ids.begin(), live_ids.begin() + static_cast<std::ptrdiff_t>(n_cold));
  std::sort(cold_ids.begin(), cold_ids.end());
  if (X.shuffle_spill) std::shuffle(cold_ids.begin(), cold_ids.end(), rng.g);
  vector<int32>().swap(live_ids);
  std::printf("\n== Cold set: %.0f%% of %zu live nodes (%s), ineligible %zu (%.2f%%)", o.cold * 100, live_nodes,
              o.oldest ? "oldest first" : "random", inel, 100.0 * static_cast<double>(inel) / N);
  for (auto &kv : inel_by) std::printf(" %s=%zu", kv.first.c_str(), kv.second);
  std::printf("; cold %zu ==\n", cold_ids.size());

  // ---- record-size distributions of every codec over the cold set, in spill order (ascending node id) ----
  string scratch;
  scratch.reserve(4096);
  if (X.stats) {
    double t0 = now_s();
    Codec cs[NCODEC];
    bool tlx;
    size_t cn;
    for (int k = 1; k < NCODEC; k++) parse_codec(codec_names[k], cs[k], tlx, cn);
    BlockPacker pk[NCODEC];
    for (auto nid : cold_ids) {
      FileNode &n = *reg.file_nodes_[nid];
      encode_tl(n, scratch);
      rec_len[0].push_back(static_cast<uint16>(scratch.size()));
      pk[0].add(nid, [&](int32, bool, int32, const Prev &, string &out, Prev &) { encode_tl(n, out); }, scratch);
      for (int k = 1; k < NCODEC; k++) {
        if (!cs[k].chain) {
          Prev ctx;
          encode_c2p(n, nid, true, nid, Prev(), cs[k], scratch, ctx);
          rec_len[k].push_back(static_cast<uint16>(scratch.size()));
          pk[k].add(nid, [&](int32 id, bool, int32, const Prev &, string &out, Prev &c2) {
            encode_c2p(n, id, true, id, Prev(), cs[k], out, c2);
          }, scratch);
        } else {
          pk[k].add(nid, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
            encode_c2p(n, id, anchor, base, p, cs[k], out, c2);
          }, scratch);
          rec_len[k].push_back(static_cast<uint16>(scratch.size()));
        }
      }
    }
    for (auto &p : pk)
      if (p.open) p.close_block();
    double dt = now_s() - t0;
    std::printf("  encoded %zu nodes x %d codecs in %.2fs\n", cold_ids.size(), NCODEC, dt);
    std::printf("  %-9s %7s %5s %5s %5s %5s | %-26s | %-46s\n", "codec", "mean", "p50", "p90", "p99", "max",
                "one malloc per record", "4080-B blocks (4096-B chunk + 32-B table entry)");
    for (int k = 0; k < NCODEC; k++) {
      auto v = rec_len[k];
      std::sort(v.begin(), v.end());
      double sum = 0, chunk = 0;
      for (auto x : rec_len[k]) sum += x, chunk += static_cast<double>(glibc_chunk(x));
      double cnt = static_cast<double>(v.size());
      auto pct = [&](double q) { return v[std::min(v.size() - 1, static_cast<size_t>(q * cnt))]; };
      auto &p = pk[k];
      double eff = (static_cast<double>(p.blocks) * (4096.0 + 32.0)) / static_cast<double>(p.records);
      std::printf("  %-9s %7.1f %5u %5u %5u %5u | chunk %6.1f B = %6.1f MiB | %6zu blocks, %5.1f rec/blk, %6.1f B/rec = %5.1f MiB, waste %4.1f%%\n",
                  codec_names[k], sum / cnt, pct(0.5), pct(0.9), pct(0.99), v.back(), chunk / cnt, MiB(chunk), p.blocks,
                  static_cast<double>(p.records) / static_cast<double>(p.blocks), eff, MiB(eff * cnt),
                  100.0 * static_cast<double>(p.tail_waste) / (static_cast<double>(p.blocks) * BLOCK_BYTES));
    }
    // per category (node kind) means for tl / c1lit / c2p
    std::printf("  per category, mean record bytes [tl | var | c1lit | c1canon | c2p | c2pcanon] (count):\n");
    static const char *kind_name[4] = {"remote", "downloaded", "uploaded", "by_url"};
    for (int ct = 0; ct < C_COUNT; ct++) {
      for (int kd = 0; kd < 4; kd++) {
        double s[NCODEC] = {};
        size_t c = 0;
        for (size_t i = 0; i < cold_ids.size(); i++) {
          if (node_cat[cold_ids[i]] != ct || node_kind[cold_ids[i]] != kd) continue;
          c++;
          for (int k = 0; k < NCODEC; k++) s[k] += rec_len[k][i];
        }
        if (!c) continue;
        double cc = static_cast<double>(c);
        std::printf("    %-11s %-10s %7zu: %6.1f %6.1f %6.1f %6.1f %6.1f %6.1f\n", cat_name[ct], kind_name[kd], c, s[0] / cc,
                    s[1] / cc, s[2] / cc, s[3] / cc, s[4] / cc, s[5] / cc);
      }
    }
  }

  if (X.store == "none") {
    std::fflush(stdout);
    std::_Exit(0);
  }

  // ---- the emulation: records replace the cold nodes, slots keep a tagged value ----
  Codec codec{};
  bool is_tl = false;
  size_t const_n = 0;
  CHECK(parse_codec(X.codec, codec, is_tl, const_n));
  CHECK(X.store == "malloc" || X.store == "block");
  bool block = X.store == "block";
  CHECK(block || !codec.chain);  // chains need a block context
  vector<ColdBlock> table;
  BlockPacker packer;
  packer.alloc = true;
  packer.table = &table;
  string cbuf;
  auto encode_one = [&](FileNode &n, int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
    if (is_tl) {
      encode_tl(n, out);
    } else if (const_n) {
      out.assign(const_n, '\x5a');
      std::memcpy(&out[0], &id, std::min<size_t>(4, const_n));
    } else if (codec.chain) {
      encode_c2p(n, id, anchor, base, p, codec, out, c2);
    } else {
      encode_c2p(n, id, true, id, Prev(), codec, out, c2);
    }
  };
  {
    FILE *f = std::fopen("/proc/self/clear_refs", "w");  // resets VmHWM to the current RSS
    if (f) std::fputs("5", f), std::fclose(f);
  }
  Snap e0 = snap();
  print_snap("before Stage 3", e0);
  size_t rec_chunks = 0, rec_bytes = 0;
  size_t base_acc = g_chunk;
  size_t peak_acc = 0;
  double te = now_s();
  size_t batch = X.batch == 0 ? cold_ids.size() : X.batch;
  auto flush = [&]() {
    for (auto *p : pending) delete p;
    pending.clear();
  };
  for (auto nid : cold_ids) {
    FileNode &n = *reg.file_nodes_[nid];
    uint64 tag;
    if (block) {
      tag = packer.add(nid, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
        encode_one(n, id, anchor, base, p, out, c2);
      }, scratch);
      rec_bytes += scratch.size();
    } else {
      Prev c2;
      encode_one(n, nid, true, nid, Prev(), scratch, c2);
      char *p = static_cast<char *>(std::malloc(scratch.size()));
      CHECK(p != nullptr);
      std::memcpy(p, scratch.data(), scratch.size());
      rec_chunks += chunk_of(p);
      rec_bytes += scratch.size();
      tag = reinterpret_cast<uint64>(p) | 1;
    }
    pending.push_back(reg.file_nodes_[nid].release());
    reg.file_nodes_[nid].reset(reinterpret_cast<FileNode *>(tag));
    size_t acc = g_chunk + rec_chunks + packer.blocks * 4096;
    if (acc > peak_acc) peak_acc = acc;
    if (pending.size() >= batch) flush();
  }
  flush();
  if (packer.open) packer.close_block();
  te = now_s() - te;
  Snap e1 = snap();
  print_snap("after Stage 3 (no trim)", e1);
  double cold = static_cast<double>(cold_ids.size());
  size_t store_bytes = block ? packer.blocks * 4096 + chunk_of(table.data()) : rec_chunks;
  std::printf("  store=%s codec=%s batch=%zu: %zu records, payload %.1f B/rec, store %.1f MiB = %.1f B/rec%s; %.2f us/node\n",
              X.store.c_str(), X.codec.c_str(), batch, cold_ids.size(), static_cast<double>(rec_bytes) / cold,
              MiB(static_cast<double>(store_bytes)), static_cast<double>(store_bytes) / cold,
              block ? (PSTRING() << " (" << packer.blocks << " blocks, " << packer.rollovers << " rollovers, table "
                                 << chunk_of(table.data()) << " B)").c_str()
                    : "",
              1e6 * te / cold);
  print_delta("Stage 3 (free cold nodes, add records)", e0, e1, cold_ids.size());
  std::printf("  transient peak of live chunks during the emulation: +%.1f MiB over the start (%s), VmHWM %.1f MiB "
              "(RSS at start %.1f)\n",
              MiB(static_cast<double>(peak_acc) - static_cast<double>(base_acc)), batch == 1 ? "per-node free" : "batched",
              MiB(static_cast<double>(read_status_kb("VmHWM:"))), MiB(static_cast<double>(e0.rss)));
  size_t reg_after = X.jemalloc ? 0 : e1.used - s0.used;
  if (!X.jemalloc) {
    std::printf("  REGISTRY after Stage 3: %.1f MiB (before %.1f MiB): saving %.1f MiB = %.1f%%; per original node %.1f B\n",
                MiB(static_cast<double>(reg_after)), MiB(static_cast<double>(s1.used - s0.used)),
                MiB(static_cast<double>(s1.used - s0.used) - static_cast<double>(reg_after)),
                100.0 * (1.0 - static_cast<double>(reg_after) / static_cast<double>(s1.used - s0.used)),
                static_cast<double>(reg_after) / N);
  } else {
    std::printf("  operator-new chunks %.1f MiB + record store %.1f MiB (jemalloc: mallinfo2 is not available)\n",
                MiB(static_cast<double>(g_chunk)), MiB(static_cast<double>(store_bytes)));
  }
  if (X.wait > 0) {  // light allocation activity, lets jemalloc decay purge
    vector<void *> tmp(64, nullptr);
    for (int sec = 1; sec <= X.wait; sec++) {
      double end = now_s() + 1.0;
      size_t it = 0;
      while (now_s() < end) {
        for (auto &p : tmp) std::free(p), p = std::malloc(64 + (it % 7) * 64);
        it++;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (sec == 1 || sec % 5 == 0) std::printf("  t=%2ds RSS=%.1f MiB\n", sec, MiB(static_cast<double>(read_status_kb("VmRSS:"))));
    }
    for (auto p : tmp) std::free(p);
  }
  if (X.trim) {
    double tt = now_s();
    malloc_trim(0);
    tt = now_s() - tt;
    Snap e2 = snap();
    print_snap("after malloc_trim(0)", e2);
    std::printf("  malloc_trim(0) took %.1f ms; RSS returned by trim %.1f MiB; RSS vs. before Stage 3 %+.1f MiB\n", tt * 1e3,
                MiB(static_cast<double>(e1.rss) - static_cast<double>(e2.rss)),
                MiB(static_cast<double>(e2.rss) - static_cast<double>(e0.rss)));
  }
  // growth after the spill: 5% new nodes (as fm_mem's reuse test) and, for blocks, their records
  {
    Snap r0 = snap();
    vector<unique_ptr<FileNode>> fresh;
    size_t m = o.n / 20;
    fresh.reserve(m);
    for (size_t i = 0; i < m; i++) {
      string fref = string("\x01", 1) + rng.bytes(24);
      fresh.push_back(td::make_unique<FileNode>(
          LocalFileLocation(),
          NewRemoteFileLocation(RemoteFileLocation(FullRemoteFileLocation(
                                    FileType::Document, static_cast<int64>(rng.u64() >> 1), 1, DcId::internal(2), fref)),
                                FileLocationSource::FromServer),
          nullptr, 1000, 0, PSTRING() << rng.u64() << ".pdf", string(), DialogId(), FileEncryptionKey(), FileId(1, 0),
          static_cast<int8>(1)));
    }
    Snap r1 = snap();
    std::printf("  growth test: %zu new hot nodes after Stage 3: used %+.1f MiB, RSS %+.1f MiB, arena %+.1f MiB\n", m,
                MiB(static_cast<double>(r1.used) - static_cast<double>(r0.used)),
                MiB(static_cast<double>(r1.rss) - static_cast<double>(r0.rss)),
                MiB(static_cast<double>(r1.arena) - static_cast<double>(r0.arena)));
    // spill them too (same store), then free them: does the store reuse the holes?
    Snap r2 = snap();
    size_t idx = 0;
    for (auto &fn : fresh) {
      int32 fake_id = static_cast<int32>(slots + idx++);
      if (block) {
        packer.add(fake_id, [&](int32 id, bool anchor, int32 base, const Prev &p, string &out, Prev &c2) {
          encode_one(*fn, id, anchor, base, p, out, c2);
        }, scratch);
      } else {
        Prev c2;
        encode_one(*fn, fake_id, true, fake_id, Prev(), scratch, c2);
        char *p = static_cast<char *>(std::malloc(scratch.size()));
        std::memcpy(p, scratch.data(), scratch.size());
        (void)p;  // leaked on purpose (the store would own it)
      }
      fn.reset();
    }
    Snap r3 = snap();
    std::printf("  ...and spilled: used %+.1f MiB, RSS %+.1f MiB, arena %+.1f MiB (records of new nodes %s)\n",
                MiB(static_cast<double>(r3.used) - static_cast<double>(r2.used)),
                MiB(static_cast<double>(r3.rss) - static_cast<double>(r2.rss)),
                MiB(static_cast<double>(r3.arena) - static_cast<double>(r2.arena)), block ? "in new blocks" : "malloc'ed");
  }
  std::fflush(stdout);
  std::_Exit(0);
}

// fm_mem.cpp -- memory model of TDLib (bc9c263) FileManager's file registry for a Bot API bot.
//
// Builds N real td::FileNode objects (public constructor, linked against libtdcore.a) plus the registry
// structures exactly as FileManager declares them (FileManager.h:830-900):
//   WaitFreeVector<unique_ptr<FileIdInfo>> file_id_info_, WaitFreeVector<unique_ptr<FileNode>> file_nodes_,
//   WaitFreeVector<int32> empty_file_ids_, std::map<FullRemoteFileLocation, FileId> remote_location_to_file_id_,
//   std::map<FullLocalFileLocation, FileId> local_location_to_file_id_, WaitFreeHashMap<string, FileId>
//   file_hash_to_file_id_.
// FileIdInfo is private, so it is replicated (FileIdInfoRep) and its size is checked against the real type.
// Allocation order follows FileManager::register_remote / register_local / merge / try_forget_file_id.
// Then: spill 95% of nodes (serialize FileData + extra fields, write to disk, read back and verify, free),
// compact hash index instead of std::map, and in-RAM blob variants (plain arena, per-blob malloc, zstd).
#include "td/telegram/files/FileData.h"
#include "td/telegram/files/FileData.hpp"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileManager.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/Version.h"

#include "td/utils/algorithm.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/WaitFreeVector.h"

#include <fcntl.h>
#include <lz4.h>
#include <malloc.h>
#include <unistd.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <random>
#include <string>
#include <vector>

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

// ---------------- serialization of a node (FileDb's FileData + fields FileData lacks) ----------------
using VParser = log_event::WithVersion<log_event::WithContext<TlParser, Global *>>;
static string serialize_node(FileNode &n) {
  FileData d;
  d.owner_dialog_id_ = F(n, N_owner);
  d.pmc_id_ = 0;
  auto &rem = F(n, N_remote);
  if (rem.full) {
    d.remote_ = RemoteFileLocation(rem.full.value());
  }
  d.local_ = F(n, N_local);
  if (auto *g = F(n, N_gen).get()) d.generate_ = td::make_unique<FullGenerateFileLocation>(*g);
  d.size_ = F(n, N_size);
  d.expected_size_ = F(n, N_expected);
  d.remote_name_ = F(n, N_rname);
  d.url_ = F(n, N_url);
  d.encryption_key_ = F(n, N_key);
  auto &ids = F(n, N_ids);
  auto store_all = [&](auto &storer) {
    d.store(storer);
    td::store(F(n, N_main).get(), storer);
    td::store(static_cast<int32>(ids.size()), storer);
    for (auto id : ids) td::store(id.get(), storer);
    int32 flags = static_cast<int32>(rem.full_source) | (rem.is_full_alive ? 0x100 : 0) |
                  (static_cast<int32>(F(n, N_mainprio)) << 16);
    td::store(flags, storer);
  };
  TlStorerCalcLength calc;
  store_all(calc);
  string out(calc.get_length(), '\0');
  TlStorerUnsafe st(MutableSlice(out).ubegin());
  store_all(st);
  return out;
}
struct Restored {
  FileData d;
  int32 main = 0;
  vector<int32> ids;
  int32 flags = 0;
};
static bool parse_blob(Slice blob, Restored &r) {
  VParser p(blob);
  r.d.parse(p, false);
  td::parse(r.main, p);
  int32 cnt = 0;
  td::parse(cnt, p);
  if (cnt < 0 || cnt > 1000) return false;
  r.ids.resize(cnt);
  for (auto &x : r.ids) td::parse(x, p);
  td::parse(r.flags, p);
  p.fetch_end();
  return p.get_error() == nullptr;
}
static bool same_as_node(const Restored &r, FileNode &n) {
  auto &rem = F(n, N_remote);
  bool has_full = r.d.remote_.type() == RemoteFileLocation::Type::Full;
  if (has_full != static_cast<bool>(rem.full)) return false;
  if (has_full) {
    auto &a = r.d.remote_.full();
    auto &b = rem.full.value();
    if (!(a == b) || a.get_access_hash() != b.get_access_hash() || a.get_file_reference() != b.get_file_reference())
      return false;
  }
  if (!(r.d.local_ == F(n, N_local))) return false;
  auto *g = F(n, N_gen).get();
  if ((g == nullptr) != (r.d.generate_ == nullptr) || (g != nullptr && !(*g == *r.d.generate_))) return false;
  if (r.d.size_ != F(n, N_size) || r.d.remote_name_ != F(n, N_rname) || r.d.url_ != F(n, N_url)) return false;
  if (r.d.owner_dialog_id_ != F(n, N_owner)) return false;
  if (r.main != F(n, N_main).get()) return false;
  auto &ids = F(n, N_ids);
  if (r.ids.size() != ids.size()) return false;
  for (size_t i = 0; i < ids.size(); i++)
    if (r.ids[i] != ids[i].get()) return false;
  return true;
}

// ---------------- size of a hypothetical compact encoding (estimate only) ----------------
static size_t varint_len(uint64 v) {
  size_t r = 1;
  while (v >= 128) v >>= 7, r++;
  return r;
}
static uint64 zigzag(int64 v) {
  return (static_cast<uint64>(v) << 1) ^ static_cast<uint64>(v >> 63);
}
static size_t compact_size(FileNode &n, const string &files_dir) {
  size_t r = 1;  // header: has_remote, has_local, is_photo, name_derived, path_derived, source, is_full_alive
  auto &rem = F(n, N_remote);
  string derived;
  if (rem.full) {
    auto &l = rem.full.value();
    r += 1 + 1 + 8 + 8;  // file_type, dc_id, id, access_hash
    r += 1 + l.get_file_reference().size();
    if (l.is_photo()) {
      r += 1;  // thumbnail type
      auto src = l.get_source();
      derived = PSTRING() << l.get_id() << '_' << static_cast<int>(src.thumbnail().thumbnail_type.type);
    } else {
      derived = PSTRING() << static_cast<uint64>(l.get_id());
    }
  }
  r += varint_len(static_cast<uint64>(F(n, N_size)));
  r += varint_len(zigzag(F(n, N_owner).get()));
  auto &name = F(n, N_rname);
  if (!derived.empty() && name.compare(0, derived.size(), derived) == 0 && name.size() <= derived.size() + 6 &&
      name[derived.size()] == '.') {
    r += 1;  // extension code
  } else {
    r += varint_len(name.size()) + name.size();
  }
  auto &loc = F(n, N_local);
  if (loc.type() == LocalFileLocation::Type::Full) {
    auto &p = loc.full().path_;
    auto pos = p.find("/file_");
    if (p.compare(0, files_dir.size(), files_dir) == 0 && pos != string::npos) {
      r += 1 + 4 + 1;  // directory code, file number, extension code
    } else {
      r += varint_len(p.size()) + p.size();
    }
    r += 8;  // mtime_nsec_
  }
  auto &ids = F(n, N_ids);
  r += varint_len(static_cast<uint64>(F(n, N_main).get())) + 1;
  for (auto id : ids)
    if (id != F(n, N_main)) r += varint_len(static_cast<uint64>(id.get()));
  return r;
}

// ---------------- compact hash index: 64-bit hash of the location key -> FileId ----------------
static inline uint64 mix64(uint64 x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}
static uint64 hash_remote(const FullRemoteFileLocation &l) {
  unsigned char buf[256];
  TlStorerCalcLength calc;
  td::store(l.as_key(), calc);
  CHECK(calc.get_length() + 8 <= sizeof(buf));
  TlStorerUnsafe st(buf);
  td::store(l.as_key(), st);
  size_t len = calc.get_length();
  int32 dc = l.is_web() ? 0 : l.get_dc_id().get_raw_id();
  std::memcpy(buf + len, &dc, 4);
  return mix64(std::_Hash_bytes(buf, len + 4, 0x52454d4fULL)) | 1;  // 0 = empty slot
}
static uint64 hash_generate(const FullGenerateFileLocation &l) {
  string tmp;
  TlStorerCalcLength calc;
  td::store(l, calc);
  tmp.resize(calc.get_length());
  TlStorerUnsafe st(MutableSlice(tmp).ubegin());
  td::store(l, st);
  return mix64(std::_Hash_bytes(tmp.data(), tmp.size(), 0x47454eULL)) | 1;
}
static uint64 hash_local(const FullLocalFileLocation &l) {
  string tmp;
  TlStorerCalcLength calc;
  td::store(l, calc);
  tmp.resize(calc.get_length());
  TlStorerUnsafe st(MutableSlice(tmp).ubegin());
  td::store(l, st);
  return mix64(std::_Hash_bytes(tmp.data(), tmp.size(), 0x4c4f43ULL)) | 1;
}
struct CompactIndex {  // open addressing, linear probing, SoA: 12 bytes per slot
  vector<uint64> h;
  vector<int32> id;
  size_t mask = 0, size = 0;
  explicit CompactIndex(size_t n) {
    size_t cap = 16;
    while (cap * 4 < n * 5) cap <<= 1;  // max load 0.8
    h.assign(cap, 0);
    id.assign(cap, 0);
    mask = cap - 1;
  }
  bool insert(uint64 key, int32 v) {
    for (size_t i = key & mask;; i = (i + 1) & mask) {
      if (h[i] == 0) {
        h[i] = key;
        id[i] = v;
        size++;
        return true;
      }
      if (h[i] == key) return false;  // hash collision between two present keys
    }
  }
  int32 find(uint64 key) const {
    for (size_t i = key & mask;; i = (i + 1) & mask) {
      if (h[i] == 0) return 0;
      if (h[i] == key) return id[i];
    }
  }
  size_t bytes() const {
    return chunk_of(h.data()) + chunk_of(id.data());
  }
};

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
  auto set_meta = [&](size_t node_id, int cat, int kind) {
    if (node_cat.size() <= node_id) {
      node_cat.resize(node_id + 1, 255);
      node_kind.resize(node_id + 1, 255);
    }
    node_cat[node_id] = static_cast<uint8>(cat);
    node_kind[node_id] = static_cast<uint8>(kind);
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
    auto *n = reg.file_nodes_[i].get();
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
      auto *n = reg.file_nodes_[i].get();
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

  // ---- spill ----
  std::printf("\n== Spill %.0f%% of nodes (%s) ==\n", o.cold * 100, o.oldest ? "oldest first" : "random");
  vector<int32> live_ids;
  for (size_t i = 1; i < slots; i++)
    if (reg.file_nodes_[i]) live_ids.push_back(static_cast<int32>(i));
  size_t n_cold = static_cast<size_t>(o.cold * static_cast<double>(live_ids.size()));
  if (!o.oldest) {
    std::shuffle(live_ids.begin(), live_ids.end(), rng.g);
  }
  vector<int32> cold_ids(live_ids.begin(), live_ids.begin() + static_cast<std::ptrdiff_t>(n_cold));
  std::sort(cold_ids.begin(), cold_ids.end());
  vector<int32>().swap(live_ids);

  int fd = ::open(o.disk.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
  CHECK(fd >= 0);
  Snap s2a = snap();
  // compact handle: 4-byte timestamp + 8-byte blob reference per node slot (parallel arrays)
  vector<uint32> cold_ts(slots, 0);
  vector<uint64> cold_ref(slots, 0);
  Snap s2b = snap();
  double t_ser = 0, t_parse = 0;
  size_t ser_bytes = 0, verified = 0;
  string wbuf;
  uint64 file_off = 0;
  vector<size_t> blob_len_hist(16, 0);
  size_t compact_total = 0;
  double t0 = now_s();
  for (auto nid : cold_ids) {
    auto *n = reg.file_nodes_[nid].get();
    double a = now_s();
    string blob = serialize_node(*n);
    t_ser += now_s() - a;
    ser_bytes += blob.size();
    blob_len_hist[std::min<size_t>(15, blob.size() / 32)]++;
    compact_total += compact_size(*n, files_dir);
    cold_ref[nid] = (file_off << 16) | blob.size();
    cold_ts[nid] = 1;
    file_off += blob.size();
    wbuf += blob;
    if (wbuf.size() > (1 << 20)) {
      CHECK(::write(fd, wbuf.data(), wbuf.size()) == static_cast<ssize_t>(wbuf.size()));
      wbuf.clear();
    }
  }
  if (!wbuf.empty()) CHECK(::write(fd, wbuf.data(), wbuf.size()) == static_cast<ssize_t>(wbuf.size()));
  string().swap(wbuf);
  CHECK(::fsync(fd) == 0);
  double t_write = now_s() - t0;
  // read back every record and compare with the live node, then free the node
  t0 = now_s();
  string rbuf;
  for (auto nid : cold_ids) {
    uint64 ref = cold_ref[nid];
    size_t len = ref & 0xffff;
    rbuf.resize(len);
    CHECK(::pread(fd, &rbuf[0], len, static_cast<off_t>(ref >> 16)) == static_cast<ssize_t>(len));
    Restored r;
    double a = now_s();
    bool ok = parse_blob(rbuf, r);
    t_parse += now_s() - a;
    if (ok && same_as_node(r, *reg.file_nodes_[nid])) verified++;
  }
  double t_verify = now_s() - t0;
  std::printf("  serialized %zu records, %.1f MiB, avg %.1f B/record (FileData + main id + file ids + flags); "
              "serialize %.2f us/rec, parse %.2f us/rec, write+fsync %.2fs, read-back+verify %.2fs; verified %zu/%zu\n",
              cold_ids.size(), MiB(static_cast<double>(ser_bytes)), static_cast<double>(ser_bytes) / static_cast<double>(cold_ids.size()),
              1e6 * t_ser / static_cast<double>(cold_ids.size()), 1e6 * t_parse / static_cast<double>(cold_ids.size()), t_write, t_verify, verified,
              cold_ids.size());
  std::printf("  record size histogram (32-B buckets): ");
  for (size_t b = 0; b < 16; b++)
    if (blob_len_hist[b]) std::printf("%zu-%zu:%zu ", b * 32, b * 32 + 31, blob_len_hist[b]);
  std::printf("\n");
  std::printf("  ESTIMATE: hypothetical compact varint encoding (derived names/paths elided, no decoder written): "
              "%.1f B/record\n", static_cast<double>(compact_total) / static_cast<double>(cold_ids.size()));
  // per-node freed estimate
  size_t freed_est = 0;
  for (auto nid : cold_ids) freed_est += node_cost(*reg.file_nodes_[nid]).total();
  Snap s3a = snap();
  for (auto nid : cold_ids) reg.file_nodes_[nid].reset();
  Snap s3 = snap();
  print_snap("after spill (no trim)", s3);
  print_delta("handles (12 B x node slots)", s2a, s2b, cold_ids.size());
  print_delta("free spilled nodes", s3a, s3, cold_ids.size());
  std::printf("  analytic chunk bytes of the freed nodes: %.1f MiB (%.1f B/spilled node)\n", MiB(static_cast<double>(freed_est)),
              static_cast<double>(freed_est) / static_cast<double>(cold_ids.size()));
  double tt = now_s();
  malloc_trim(0);
  tt = now_s() - tt;
  Snap s4 = snap();
  print_snap("after malloc_trim(0)", s4);
  std::printf("  malloc_trim(0) took %.1f ms; RSS returned by trim %.1f MiB\n", tt * 1e3, MiB(static_cast<double>(s3.rss) - static_cast<double>(s4.rss)));
  size_t remaining = (s4.used - s0.used);
  std::printf("  remaining registry used-heap: %.1f MiB = %.1f B per original node (registry before: %.1f MiB)\n",
              MiB(static_cast<double>(remaining)), static_cast<double>(remaining) / N, MiB(static_cast<double>(s1.used - s0.used)));

  // ---- reuse test: allocate 5% new nodes after the spill ----
  {
    Snap r0 = snap();
    vector<unique_ptr<FileNode>> fresh;
    size_t m = o.n / 20;
    for (size_t i = 0; i < m; i++) {
      string fref = string("\x01", 1) + rng.bytes(24);
      fresh.push_back(td::make_unique<FileNode>(
          LocalFileLocation(),
          NewRemoteFileLocation(RemoteFileLocation(FullRemoteFileLocation(
                                    FileType::Document, static_cast<int64>(rng.u64() >> 1), 1, DcId::internal(2), fref)),
                                FileLocationSource::FromServer),
          nullptr, 1000, 0, PSTRING() << rng.u64() << ".pdf", string(), DialogId(), FileEncryptionKey(),
          FileId(1, 0), static_cast<int8>(1)));
    }
    Snap r1 = snap();
    std::printf("  reuse test: %zu new nodes after trim: used %+.1f MiB, RSS %+.1f MiB, arena %+.1f MiB\n", m,
                MiB(static_cast<double>(r1.used) - static_cast<double>(r0.used)),
                MiB(static_cast<double>(r1.rss) - static_cast<double>(r0.rss)),
                MiB(static_cast<double>(r1.arena) - static_cast<double>(r0.arena)));
  }

  // ---- compact hash index instead of the std::map indexes ----
  std::printf("\n== Compact index: 64-bit hash of location key -> FileId (verified on hit) ==\n");
  {
    Snap c0 = snap();
    CompactIndex idx(reg.remote_location_to_file_id_.size() + reg.local_location_to_file_id_.size() +
                     reg.generate_location_to_file_id_.size());
    size_t collisions = 0;
    for (auto &kv : reg.remote_location_to_file_id_)
      if (!idx.insert(hash_remote(kv.first), kv.second.get())) collisions++;
    for (auto &kv : reg.local_location_to_file_id_)
      if (!idx.insert(hash_local(kv.first), kv.second.get())) collisions++;
    for (auto &kv : reg.generate_location_to_file_id_)
      if (!idx.insert(hash_generate(kv.first), kv.second.get())) collisions++;
    Snap c1 = snap();
    // verify each key: hash -> FileId -> node (hot) or blob (cold, pread + parse) -> compare full key
    size_t ok = 0, total = 0, cold_reads = 0;
    double tl = now_s();
    auto check = [&](int32 fid, auto &&match) {
      auto *fi = reg.info(FileId(fid, 0));
      auto nid = fi->node_id_;
      auto *n = reg.file_nodes_[nid].get();
      if (n) return match(F(*n, N_remote), F(*n, N_local));
      uint64 ref = cold_ref[nid];
      size_t len = ref & 0xffff;
      rbuf.resize(len);
      CHECK(::pread(fd, &rbuf[0], len, static_cast<off_t>(ref >> 16)) == static_cast<ssize_t>(len));
      cold_reads++;
      Restored r;
      if (!parse_blob(rbuf, r)) return false;
      NewRemoteFileLocation nr;
      if (r.d.remote_.type() == RemoteFileLocation::Type::Full) nr.full = r.d.remote_.full();
      return match(nr, r.d.local_);
    };
    for (auto &kv : reg.remote_location_to_file_id_) {
      total++;
      int32 fid = idx.find(hash_remote(kv.first));
      if (fid == kv.second.get() &&
          check(fid, [&](const NewRemoteFileLocation &r, const LocalFileLocation &) { return r.full && r.full.value() == kv.first; }))
        ok++;
    }
    for (auto &kv : reg.local_location_to_file_id_) {
      total++;
      int32 fid = idx.find(hash_local(kv.first));
      if (fid == kv.second.get() && check(fid, [&](const NewRemoteFileLocation &, const LocalFileLocation &l) {
            return l.type() == LocalFileLocation::Type::Full && l.full() == kv.first;
          }))
        ok++;
    }
    for (auto &kv : reg.generate_location_to_file_id_) {  // generate keys: compare with generate_ of node or record
      total++;
      int32 fid = idx.find(hash_generate(kv.first));
      if (fid != kv.second.get()) continue;
      auto nid = reg.info(FileId(fid, 0))->node_id_;
      if (auto *n = reg.file_nodes_[nid].get()) {
        ok += F(*n, N_gen) != nullptr && *F(*n, N_gen) == kv.first;
      } else {
        uint64 ref = cold_ref[nid];
        size_t len = ref & 0xffff;
        rbuf.resize(len);
        CHECK(::pread(fd, &rbuf[0], len, static_cast<off_t>(ref >> 16)) == static_cast<ssize_t>(len));
        cold_reads++;
        Restored r;
        ok += parse_blob(rbuf, r) && r.d.generate_ != nullptr && *r.d.generate_ == kv.first;
      }
    }
    tl = now_s() - tl;
    size_t neg_hits = 0;
    for (int k = 0; k < 1000000; k++) {
      FullRemoteFileLocation l(FileType::Document, static_cast<int64>(rng.u64() >> 1), 0, DcId::internal(2), string());
      if (idx.find(hash_remote(l)) != 0) neg_hits++;
    }
    std::printf("  index: %zu keys, %zu slots, %.1f MiB (%.1f B/key); hash collisions among present keys %zu; "
                "verified %zu/%zu (%zu via disk records) in %.2fs; false hits for 1e6 absent keys: %zu\n",
                idx.size, idx.mask + 1, MiB(static_cast<double>(idx.bytes())), static_cast<double>(idx.bytes()) / static_cast<double>(idx.size),
                collisions, ok, total, cold_reads, tl, neg_hits);
    Snap c2 = snap();
    reg.remote_location_to_file_id_.clear();
    reg.local_location_to_file_id_.clear();
    reg.generate_location_to_file_id_.clear();
    Snap c3 = snap();
    print_delta("build compact index", c0, c1, cold_ids.size());
    print_delta("destroy the std::map indexes", c2, c3, cold_ids.size());
    malloc_trim(0);
    Snap c4 = snap();
    print_snap("spill + compact index, after trim", c4);
    std::printf("  remaining registry used-heap: %.1f MiB = %.1f B per original node\n",
                MiB(static_cast<double>(c4.used - s0.used)), static_cast<double>(c4.used - s0.used) / N);

    // ---- why RSS does not drop: 4 KiB pages pinned by surviving small chunks ----
    std::vector<uint8> page_info, page_node;
    uintptr_t base = ~uintptr_t(0), top = 0;
    auto span = [&](const void *p, size_t &lo, size_t &hi) {
      auto a = reinterpret_cast<uintptr_t>(p) - 16;  // glibc chunk header
      lo = a >> 12;
      hi = (a + chunk_of(p) - 1) >> 12;
    };
    vector<std::pair<const void *, int>> live;  // 0 FileIdInfo, 1 hot node and its heap
    for (size_t i = 1; i < ids; i++) live.emplace_back(reg.file_id_info_[i].get(), 0);
    for (size_t i = 1; i < slots; i++) {
      auto *n = reg.file_nodes_[i].get();
      if (!n) continue;
      live.emplace_back(n, 1);
      auto &rn = F(*n, N_rname);
      if (rn.capacity() > 15) live.emplace_back(rn.data(), 1);
      auto &ids2 = F(*n, N_ids);
      if (ids2.capacity()) live.emplace_back(ids2.data(), 1);
      auto &rem = F(*n, N_remote);
      if (rem.full && rem.full.value().get_file_reference().size() > 15)
        live.emplace_back(rem.full.value().get_file_reference().data(), 1);
      auto &loc = F(*n, N_local);
      if (loc.type() == LocalFileLocation::Type::Full && loc.full().path_.capacity() > 15)
        live.emplace_back(loc.full().path_.data(), 1);
    }
    for (auto &x : live) {
      size_t lo, hi;
      span(x.first, lo, hi);
      base = std::min<uintptr_t>(base, lo);
      top = std::max<uintptr_t>(top, hi);
    }
    size_t np = top - base + 1;
    page_info.assign(np, 0);
    page_node.assign(np, 0);
    for (auto &x : live) {
      size_t lo, hi;
      span(x.first, lo, hi);
      for (size_t q = lo; q <= hi; q++) (x.second == 0 ? page_info : page_node)[q - base] = 1;
    }
    size_t pi = 0, pn = 0, pu = 0;
    for (size_t q = 0; q < np; q++) pi += page_info[q], pn += page_node[q], pu += (page_info[q] | page_node[q]);
    std::printf("  pages pinned in the %.1f MiB address range: by FileIdInfo chunks %zu (%.1f MiB), by hot nodes %zu "
                "(%.1f MiB), by either %zu (%.1f MiB)\n",
                MiB(static_cast<double>(np) * 4096), pi, MiB(static_cast<double>(pi) * 4096), pn,
                MiB(static_cast<double>(pn) * 4096), pu, MiB(static_cast<double>(pu) * 4096));
    vector<std::pair<const void *, int>>().swap(live);
    std::vector<uint8>().swap(page_info);
    std::vector<uint8>().swap(page_node);
    // compaction experiment: FileIdInfo stored inline in one array instead of one heap chunk per FileId
    {
      Snap k0 = snap();
      vector<FileIdInfoRep> inline_infos(ids);
      for (size_t i = 1; i < ids; i++) {
        inline_infos[i].node_id_ = reg.file_id_info_[i]->node_id_;
        inline_infos[i].pin_flag_ = reg.file_id_info_[i]->pin_flag_;
        reg.file_id_info_[i].reset();
      }
      double tk = now_s();
      malloc_trim(0);
      tk = now_s() - tk;
      Snap k1 = snap();
      print_snap("+ FileIdInfo inline (24 B each, one array), after trim", k1);
      std::printf("  inline FileIdInfo: used %+.1f MiB, RSS %+.1f MiB (trim %.0f ms)\n",
                  MiB(static_cast<double>(k1.used) - static_cast<double>(k0.used)),
                  MiB(static_cast<double>(k1.rss) - static_cast<double>(k0.rss)), tk * 1e3);
    }
  }

  // ---- in-RAM blob variants ----
  if (o.blobs) {
    std::printf("\n== Cold records kept in RAM instead of disk (%zu records) ==\n", cold_ids.size());
    // read all records sequentially
    string all_blobs(file_off, '\0');
    CHECK(::pread(fd, &all_blobs[0], file_off, 0) == static_cast<ssize_t>(file_off));
    vector<uint32> off(cold_ids.size() + 1);
    {
      uint64 pos = 0;
      for (size_t i = 0; i < cold_ids.size(); i++) {
        off[i] = static_cast<uint32>(pos);
        pos += cold_ref[cold_ids[i]] & 0xffff;
      }
      off[cold_ids.size()] = static_cast<uint32>(pos);
    }
    auto rec = [&](size_t i) { return Slice(all_blobs.data() + off[i], off[i + 1] - off[i]); };
    std::printf("  plain arena (one buffer): %.1f MiB = %.1f B/record (+8 B ref already counted)\n", MiB(static_cast<double>(file_off)),
                static_cast<double>(file_off) / static_cast<double>(cold_ids.size()));
    {
      Snap b0 = snap();
      vector<string> per;
      per.reserve(cold_ids.size());
      for (size_t i = 0; i < cold_ids.size(); i++) per.push_back(rec(i).str());
      Snap b1 = snap();
      std::printf("  plain, one malloc per record (std::string): used %+.1f MiB = %.1f B/record incl. 32 B string object\n",
                  MiB(static_cast<double>(b1.used - b0.used)), static_cast<double>(b1.used - b0.used) / static_cast<double>(cold_ids.size()));
    }
    // zstd with a trained dictionary, one frame per record
    for (size_t dict_size : {size_t(16384), size_t(65536)}) {
      size_t ns = std::min<size_t>(cold_ids.size(), 50000);
      string samples;
      vector<size_t> sizes;
      for (size_t i = 0; i < ns; i++) {
        size_t j = i * (cold_ids.size() / ns);
        samples += rec(j).str();
        sizes.push_back(rec(j).size());
      }
      string dict(dict_size, '\0');
      double td0 = now_s();
      size_t dl = ZDICT_trainFromBuffer(&dict[0], dict.size(), samples.data(), sizes.data(), static_cast<unsigned>(sizes.size()));
      td0 = now_s() - td0;
      if (ZDICT_isError(dl)) {
        std::printf("  dict training failed: %s\n", ZDICT_getErrorName(dl));
        continue;
      }
      dict.resize(dl);
      for (int level : {1, o.zlevel, 19}) {
        ZSTD_CDict *cd = ZSTD_createCDict(dict.data(), dict.size(), level);
        ZSTD_DDict *dd = ZSTD_createDDict(dict.data(), dict.size());
        ZSTD_CCtx *cc = ZSTD_createCCtx();
        ZSTD_DCtx *dc = ZSTD_createDCtx();
        ZSTD_CCtx_refCDict(cc, cd);
        ZSTD_CCtx_setParameter(cc, ZSTD_c_format, ZSTD_f_zstd1_magicless);
        ZSTD_CCtx_setParameter(cc, ZSTD_c_dictIDFlag, 0);
        ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
        ZSTD_DCtx_refDDict(dc, dd);
        ZSTD_DCtx_setParameter(dc, ZSTD_d_format, ZSTD_f_zstd1_magicless);
        string arena;
        arena.reserve(file_off);
        vector<uint32> zoff;
        zoff.reserve(cold_ids.size() + 1);
        char tmp[4096];
        double tc = now_s();
        for (size_t i = 0; i < cold_ids.size(); i++) {
          auto r = rec(i);
          zoff.push_back(static_cast<uint32>(arena.size()));
          size_t z = ZSTD_compress2(cc, tmp, sizeof tmp, r.data(), r.size());
          CHECK(!ZSTD_isError(z));
          arena.append(tmp, z);
        }
        zoff.push_back(static_cast<uint32>(arena.size()));
        tc = now_s() - tc;
        size_t bad = 0;
        double tdz = now_s();
        for (size_t i = 0; i < cold_ids.size(); i++) {
          size_t z = ZSTD_decompressDCtx(dc, tmp, sizeof tmp, arena.data() + zoff[i], zoff[i + 1] - zoff[i]);
          if (ZSTD_isError(z) || Slice(tmp, z) != rec(i)) bad++;
        }
        tdz = now_s() - tdz;
        std::printf("  zstd dict %5zu B (train %.2fs) level %2d, frame per record: %.1f MiB = %.1f B/record (ratio %.2f); "
                    "compress %.2f us/rec, decompress %.2f us/rec, bad %zu\n",
                    dict.size(), td0, level, MiB(static_cast<double>(arena.size())), static_cast<double>(arena.size()) / static_cast<double>(cold_ids.size()),
                    static_cast<double>(file_off) / static_cast<double>(arena.size()), 1e6 * tc / static_cast<double>(cold_ids.size()),
                    1e6 * tdz / static_cast<double>(cold_ids.size()), bad);
        ZSTD_freeCCtx(cc);
        ZSTD_freeDCtx(dc);
        ZSTD_freeCDict(cd);
        ZSTD_freeDDict(dd);
      }
    }
    // zstd blocks of K consecutive records, no dictionary
    for (size_t K : {size_t(16), size_t(64), size_t(256)}) {
      for (int level : {1, o.zlevel}) {
        string arena;
        vector<uint32> boff;
        vector<char> out(ZSTD_compressBound(K * 512));
        double tc = now_s();
        for (size_t i = 0; i < cold_ids.size(); i += K) {
          size_t e = std::min(cold_ids.size(), i + K);
          boff.push_back(static_cast<uint32>(arena.size()));
          size_t z = ZSTD_compress(out.data(), out.size(), all_blobs.data() + off[i], off[e] - off[i], level);
          CHECK(!ZSTD_isError(z));
          arena.append(out.data(), z);
        }
        boff.push_back(static_cast<uint32>(arena.size()));
        tc = now_s() - tc;
        vector<char> dec(K * 512);
        double tdz = now_s();
        size_t nb = boff.size() - 1;
        for (size_t b = 0; b < nb; b++) {
          size_t z = ZSTD_decompress(dec.data(), dec.size(), arena.data() + boff[b], boff[b + 1] - boff[b]);
          CHECK(!ZSTD_isError(z));
        }
        tdz = now_s() - tdz;
        std::printf("  zstd level %2d, block of %3zu records: %.1f MiB = %.1f B/record (ratio %.2f); decompress %.1f us/block (= one random access)\n",
                    level, K, MiB(static_cast<double>(arena.size())), static_cast<double>(arena.size()) / static_cast<double>(cold_ids.size()),
                    static_cast<double>(file_off) / static_cast<double>(arena.size()), 1e6 * tdz / static_cast<double>(nb));
      }
    }
    {  // LZ4 per record (no dictionary) for reference
      size_t total = 0;
      char tmp[4096];
      for (size_t i = 0; i < cold_ids.size(); i++) {
        auto r = rec(i);
        total += static_cast<size_t>(LZ4_compress_default(r.data(), tmp, static_cast<int>(r.size()), sizeof tmp));
      }
      std::printf("  lz4 per record, no dictionary: %.1f B/record (ratio %.2f)\n", static_cast<double>(total) / static_cast<double>(cold_ids.size()),
                  static_cast<double>(file_off) / static_cast<double>(total));
    }
  }
  ::close(fd);
  ::unlink(o.disk.c_str());
  for (auto p : ring) std::free(p);
  for (auto p : foreign) std::free(p);
  return 0;
}

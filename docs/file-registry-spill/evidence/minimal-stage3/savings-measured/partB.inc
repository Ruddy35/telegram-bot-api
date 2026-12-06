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


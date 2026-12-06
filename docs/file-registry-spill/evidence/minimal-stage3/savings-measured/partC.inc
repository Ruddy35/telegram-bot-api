
// ---------------- prototype TL record of a whole node ----------------
namespace td {
namespace spill_proto {
#include "proto_record.inc"
}  // namespace spill_proto
}  // namespace td

static void encode_tl(const FileNode &n, string &out) {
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
  if (name.compare(0, 6, "const:") == 0) return (const_n = std::strtoull(name.c_str() + 6, nullptr, 10)) > 0;
  if (name == "var") return c = Codec{false, false, false, false}, true;
  if (name == "c1lit") return c = Codec{false, true, false, true}, true;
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

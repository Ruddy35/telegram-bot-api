// Option-1 codec ("M1"): standalone compact record of one td::FileNode.
// C2+ grammar (spec 7.5) minus every cross-record reference: no node_delta, no anchors, no SAME_REMOTE, no SAME_OWNER.
// The record is self-delimiting (varint length prefix) and needs only (bytes, node_id, prefix table) to decode.
// Location types are used through their PUBLIC API only (FileManager has no friend access to them, SYN-2);
// FileNode members are accessed directly (FileManager is a friend of FileNode; the harness emulates that).
//
// Production placement: private static members of FileManager in FileManager.cpp (spec 7.5.5 rule 6).
// The block between the CODEC-BEGIN / CODEC-END markers is what would be ported; it is counted in the report.
#pragma once

namespace mcodec {
using namespace td;

// ---- variants for the ablation runs (production would hard-wire one choice) ----
struct Options {
  bool id_name = true;    // remote_name == to_string(id) + suffix  ->  store only the suffix (lossless by construction)
  bool force_tl = false;  // ablation: remote location always as kind 7 (TL), no compact kinds
  bool no_kind5 = false;  // ablation: the four "photo-other" sources go to kind 7
  bool prefixes = true;   // local path prefix table
};
static Options g_opt;

// CODEC-BEGIN
enum : int { K_NONE = 0, K_COMMON = 1, K_THUMB = 2, K_DSMALL = 3, K_DBIG = 4, K_PHOTO = 5, K_TL = 7 };

struct Out {
  string &s;
  void u8(uint32 v) {
    s.push_back(static_cast<char>(v));
  }
  void raw64(uint64 v) {
    s.append(reinterpret_cast<const char *>(&v), 8);
  }
  void var(uint64 v) {
    while (v >= 0x80) {
      s.push_back(static_cast<char>(v | 0x80));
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
  void dialog(int64 id) {  // spec 7.5.1, with the tag-3 escape (RV-21)
    if (id > 0 && id < (int64(1) << 62)) {
      var(static_cast<uint64>(id) << 2);
    } else if (id < -1000000000000LL && id > -2000000000000LL) {
      var((static_cast<uint64>(-1000000000000LL - id) << 2) | 1);
    } else if (id > -(int64(1) << 61) && id < (int64(1) << 61)) {
      var((((static_cast<uint64>(id) << 1) ^ static_cast<uint64>(id >> 63)) << 2) | 2);
    } else {
      var(3);
      raw64(static_cast<uint64>(id));
    }
  }
};

struct In {
  const unsigned char *p, *e;
  bool bad = false;
  uint32 u8() {
    if (p >= e) {
      bad = true;
      return 0;
    }
    return *p++;
  }
  uint64 raw64() {
    if (e - p < 8) {
      bad = true;
      p = e;
      return 0;
    }
    uint64 v;
    std::memcpy(&v, p, 8);
    p += 8;
    return v;
  }
  uint64 var() {
    uint64 v = 0;
    for (int sh = 0; sh < 64; sh += 7) {
      if (p >= e)
        break;
      uint32 b = *p++;
      v |= static_cast<uint64>(b & 0x7f) << sh;
      if ((b & 0x80) == 0)
        return v;
    }
    bad = true;
    return 0;
  }
  int64 zz() {
    uint64 v = var();
    return static_cast<int64>(v >> 1) ^ -static_cast<int64>(v & 1);
  }
  Slice str() {
    uint64 n = var();
    if (bad || n > static_cast<uint64>(e - p)) {
      bad = true;
      p = e;
      return Slice();
    }
    Slice r(reinterpret_cast<const char *>(p), static_cast<size_t>(n));
    p += n;
    return r;
  }
  int64 dialog() {
    uint64 v = var();
    switch (v & 3) {
      case 0:
        return static_cast<int64>(v >> 2);
      case 1:
        return static_cast<int64>(static_cast<uint64>(-1000000000000LL) - (v >> 2));
      case 2: {
        uint64 z = v >> 2;
        return static_cast<int64>(z >> 1) ^ -static_cast<int64>(z & 1);
      }
      default:
        if (v != 3)
          bad = true;
        return static_cast<int64>(raw64());
    }
  }
};

inline bool is_thumbnail_file_type(FileType t) {  // FileLocation.hpp:238-243
  return t == FileType::Photo || t == FileType::PhotoStory || t == FileType::SelfDestructingPhoto ||
         t == FileType::Thumbnail || t == FileType::EncryptedThumbnail;
}
inline uint64 double_bits(double d) {
  uint64 r;
  std::memcpy(&r, &d, 8);
  return r;
}

// Spill-time eligibility of the node's own fields (spec 7.6 conditions 1-5, 6 without the FileManager query sets, 7, 8).
// Returns nullptr if eligible. Must run before choose_kind / oracle / encode (Legacy sources crash td::serialize).
inline const char *node_rejection(const FileNode &n) {
  if (n.upload_id_ != 0 || n.download_id_ != 0 || n.generate_id_ != 0)
    return "busy";
  if (n.upload_priority_ != 0 || n.download_priority_ != 0 || n.generate_priority_ != 0 ||
      n.generate_download_priority_ != 0 || n.generate_upload_priority_ != 0)
    return "busy";
  if (n.is_download_started_ || n.generate_was_update_ || n.upload_was_update_file_reference_ ||
      n.download_was_update_file_reference_)
    return "busy";
  if (n.upload_pause_.is_valid())
    return "upload_pause";
  if (n.local_.type() == LocalFileLocation::Type::Partial)
    return "partial_local";
  if (n.remote_.partial != nullptr)
    return "partial_remote";
  if (!n.encryption_key_.empty())
    return "encryption_key";
  if (!n.pmc_id_.empty())
    return "pmc";
  bool has_main = false;
  for (auto id : n.file_ids_) {
    if (id.get_remote() != 0 || id.get() <= 0)
      return "requests";
    has_main |= id == n.main_file_id_;
  }
  if (!has_main || n.main_file_id_.get_remote() != 0)
    return "requests";
  if (n.remote_.full) {
    const auto &l = n.remote_.full.value();
    if (!l.is_web() && l.get_dc_id().is_external())
      return "external_dc";
    if (l.is_photo()) {
      auto t = l.get_source().get_type("spill");
      if (t == PhotoSizeSource::Type::Legacy || t == PhotoSizeSource::Type::StickerSetThumbnail)
        return "unsupported_source";
    }
  }
  return nullptr;
}

// spec 7.5.3; never calls a function that can CHECK-fail on an eligible node
inline int preferred_kind(const FileNode &n) {
  if (!n.remote_.full)
    return K_NONE;
  const auto &l = n.remote_.full.value();
  if (l.is_web() || g_opt.force_tl)
    return K_TL;
  if (l.is_common())
    return K_COMMON;
  if (!l.is_photo())
    return K_TL;
  auto src = l.get_source();
  switch (src.get_type("spill")) {
    case PhotoSizeSource::Type::Thumbnail: {
      auto &t = src.thumbnail();
      return t.file_type == l.file_type_ && is_thumbnail_file_type(t.file_type) && t.thumbnail_type.type >= 0 &&
                     t.thumbnail_type.type <= 255
                 ? K_THUMB
                 : K_TL;
    }
    case PhotoSizeSource::Type::DialogPhotoSmall:
      return l.file_type_ == FileType::ProfilePhoto ? K_DSMALL : K_TL;
    case PhotoSizeSource::Type::DialogPhotoBig:
      return l.file_type_ == FileType::ProfilePhoto ? K_DBIG : K_TL;
    case PhotoSizeSource::Type::DialogPhotoSmallLegacy:
    case PhotoSizeSource::Type::DialogPhotoBigLegacy:
    case PhotoSizeSource::Type::StickerSetThumbnailLegacy:
    case PhotoSizeSource::Type::StickerSetThumbnailVersion:
      return !g_opt.no_kind5 && src.get_file_type("spill") == l.file_type_ ? K_PHOTO : K_TL;
    default:  // FullLegacy (get_file_type is UNREACHABLE for it, SYN-5) and anything unexpected
      return K_TL;
  }
}

// prefixes: sorted longest first, at most 255 entries, never changed after the first spill
inline void encode(const FileNode &n, uint32 node_id, int kind, const vector<string> &prefixes, string &out) {
  string &b = out;
  b.clear();
  b.push_back('\0');  // length placeholder (1 byte; widened below when the body is >= 128 bytes)
  Out o{b};
  const FullRemoteFileLocation *l = n.remote_.full ? &n.remote_.full.value() : nullptr;
  int k = l != nullptr ? kind : K_NONE;
  PhotoSizeSource src;
  if (k >= K_THUMB && k <= K_PHOTO)
    src = l->get_source();
  bool has_local = n.local_.type() == LocalFileLocation::Type::Full;
  bool has_gen = n.generate_ != nullptr;
  bool has_owner = n.owner_dialog_id_.get() != 0;
  int expected_mode = n.expected_size_ == 0 ? 0 : n.expected_size_ == n.size_ ? 1 : 2;
  bool has_rname = !n.remote_name_.empty();
  bool id_name = false;
  string id_str;
  if (has_rname && g_opt.id_name &&
      ((k >= K_COMMON && k <= K_PHOTO) || (k == K_TL && !l->is_web() && (l->is_common() || l->is_photo())))) {
    id_str = to_string(l->get_id());
    id_name = begins_with(n.remote_name_, id_str);
  }
  int url_mode = n.url_.empty() ? 0 : has_gen && n.url_ == n.generate_->original_path_ ? 1 : 2;
  bool invalid_fref = l != nullptr && !l->is_web() && !l->has_file_reference();
  uint32 flags = (n.is_download_offset_dirty_ ? 1 : 0) | (n.is_download_limit_dirty_ ? 2 : 0) |
                 (n.get_by_hash_ ? 4 : 0) | (!n.can_search_locally_ ? 8 : 0) | (n.need_reload_photo_ ? 16 : 0) |
                 (n.pmc_changed_flag_ ? 32 : 0) | (n.info_changed_flag_ ? 64 : 0) | (n.upload_prefer_small_ ? 128 : 0) |
                 (n.ignore_download_limit_ ? 256 : 0);
  bool has_ids = !(n.file_ids_.size() == 1 && n.file_ids_[0] == n.main_file_id_);
  bool has_dl = n.download_offset_ != 0 || n.private_download_limit_ != 0 || n.local_ready_prefix_size_ != 0;
  bool has_frtime = double_bits(n.last_successful_force_reupload_time_) != double_bits(-1e10);
  bool has_state = n.remote_.full_source != (l ? FileLocationSource::FromServer : FileLocationSource::None) ||
                   n.remote_.is_full_alive != (l != nullptr) || n.main_file_id_priority_ != (l ? 1 : 0);
  uint32 ext =
      (has_ids ? 1 : 0) | (flags != 0 ? 2 : 0) | (has_dl ? 4 : 0) | (has_frtime ? 8 : 0) | (has_state ? 16 : 0);
  o.u8(static_cast<uint32>(k) | (has_local ? 8 : 0) | (has_gen ? 16 : 0) | (has_owner ? 32 : 0) | (id_name ? 64 : 0));
  o.u8(static_cast<uint32>(expected_mode) | (has_rname ? 4 : 0) | static_cast<uint32>(url_mode << 3) |
       (invalid_fref ? 32 : 0) | (n.need_load_from_pmc_ ? 64 : 0) | (ext != 0 ? 128 : 0));
  if (ext != 0)
    o.u8(ext);
  if (k >= K_COMMON && k <= K_PHOTO) {
    int32 dc = l->get_dc_id().get_value();
    uint32 code = dc >= 0 && dc < 7 ? static_cast<uint32>(dc) : 7;
    o.u8(static_cast<uint32>(l->file_type_) | (code << 5));
    if (code == 7)
      o.zz(dc);
    o.str(invalid_fref ? Slice() : l->get_file_reference());
    o.raw64(static_cast<uint64>(l->get_id()));
    if (k == K_DSMALL || k == K_DBIG) {
      o.zz(l->get_access_hash());
      o.dialog(src.dialog_photo().dialog_id.get());
      o.raw64(static_cast<uint64>(src.dialog_photo().dialog_access_hash));
    } else {
      o.raw64(static_cast<uint64>(l->get_access_hash()));
    }
    if (k == K_THUMB)
      o.u8(static_cast<uint32>(src.thumbnail().thumbnail_type.type));
    if (k == K_PHOTO)
      o.str(serialize(src));
  } else if (k == K_TL) {
    o.str(serialize(*l));
  }
  if (has_local) {
    const auto &f = n.local_.full();
    size_t pid = 0;
    for (size_t i = 0; i < prefixes.size() && pid == 0; i++) {
      if (begins_with(f.path_, prefixes[i]))
        pid = i + 1;
    }
    o.u8(static_cast<uint32>(f.file_type_));
    o.u8(static_cast<uint32>(pid));
    o.str(Slice(f.path_).substr(pid == 0 ? 0 : prefixes[pid - 1].size()));
    o.raw64(f.mtime_nsec_);
  }
  if (has_gen) {
    o.u8(static_cast<uint32>(n.generate_->file_type_));
    o.str(n.generate_->original_path_);
    if (n.generate_->conversion_ == "#url#") {
      o.u8(1);
    } else {
      o.u8(0);
      o.str(n.generate_->conversion_);
    }
  }
  if (has_owner)
    o.dialog(n.owner_dialog_id_.get());
  o.zz(n.size_);
  if (expected_mode == 2)
    o.zz(n.expected_size_);
  if (has_rname)
    o.str(id_name ? Slice(n.remote_name_).substr(id_str.size()) : Slice(n.remote_name_));
  if (url_mode == 2)
    o.str(n.url_);
  o.zz(static_cast<int64>(n.main_file_id_.get()) - static_cast<int64>(node_id));
  if (has_ids) {
    size_t main_index = 0;
    while (n.file_ids_[main_index] != n.main_file_id_)
      main_index++;  // eligibility guarantees presence
    o.var(n.file_ids_.size());
    o.var(main_index);
    for (size_t i = 0; i < n.file_ids_.size(); i++) {
      if (i != main_index)
        o.zz(static_cast<int64>(n.file_ids_[i].get()) - n.main_file_id_.get());
    }
  }
  if (flags != 0)
    o.var(flags);
  if (has_dl) {
    o.zz(n.download_offset_);
    o.zz(n.private_download_limit_);
    o.zz(n.local_ready_prefix_size_);
  }
  if (has_frtime)
    o.raw64(double_bits(n.last_successful_force_reupload_time_));
  if (has_state) {
    o.u8(static_cast<uint32>(n.remote_.full_source));
    o.u8(n.remote_.is_full_alive ? 1 : 0);
    o.u8(static_cast<uint8>(n.main_file_id_priority_));
  }
  size_t body = b.size() - 1;  // varint length prefix
  if (body < 128) {
    b[0] = static_cast<char>(body);
  } else {
    string len;
    Out{len}.var(body);
    b.replace(0, 1, len);
  }
}

// Decodes one record; returns nullptr with *error set on any violation (never CHECK-fails, spec 7.5.5 rule 0).
// *consumed = bytes of the record including the length prefix.
inline unique_ptr<FileNode> decode(const unsigned char *data, size_t avail, uint32 node_id,
                                   const vector<string> &prefixes, size_t *consumed, const char **error) {
#define DECODE_FAIL(msg) \
  do {                   \
    *error = msg;        \
    return nullptr;      \
  } while (0)
  In in{data, data + avail};
  uint64 len = in.var();
  if (in.bad || len > static_cast<uint64>(in.e - in.p))
    DECODE_FAIL("length");
  in.e = in.p + len;
  *consumed = static_cast<size_t>(in.e - data);
  uint32 h1 = in.u8(), h2 = in.u8();
  int k = static_cast<int>(h1 & 7);
  bool has_local = (h1 & 8) != 0, has_gen = (h1 & 16) != 0, has_owner = (h1 & 32) != 0, id_name = (h1 & 64) != 0;
  int expected_mode = static_cast<int>(h2 & 3), url_mode = static_cast<int>((h2 >> 3) & 3);
  bool has_rname = (h2 & 4) != 0, invalid_fref = (h2 & 32) != 0, need_load = (h2 & 64) != 0;
  uint32 ext = (h2 & 128) != 0 ? in.u8() : 0;
  if (k == 6 || (h1 & 128) != 0 || expected_mode == 3 || url_mode == 3 || (ext & 0xE0) != 0 ||
      ((h2 & 128) != 0 && ext == 0))
    DECODE_FAIL("reserved");
  if ((url_mode == 1 && !has_gen) || (id_name && (!has_rname || k == K_NONE)) || (invalid_fref && k == K_NONE))
    DECODE_FAIL("combination");
  optional<FullRemoteFileLocation> location;
  int64 remote_id = 0;
  if (k >= K_COMMON && k <= K_PHOTO) {
    uint32 b = in.u8();
    auto raw_type = static_cast<int32>(b & 31);
    int32 dc = (b >> 5) == 7 ? static_cast<int32>(in.zz()) : static_cast<int32>(b >> 5);
    string fref = in.str().str();
    remote_id = static_cast<int64>(in.raw64());
    int64 access_hash = 0, dialog_id = 0, dialog_access_hash = 0;
    if (k == K_DSMALL || k == K_DBIG) {
      access_hash = in.zz();
      dialog_id = in.dialog();
      dialog_access_hash = static_cast<int64>(in.raw64());
    } else {
      access_hash = static_cast<int64>(in.raw64());
    }
    if (in.bad || raw_type >= static_cast<int32>(FileType::Size) || (invalid_fref && !fref.empty()))
      DECODE_FAIL("remote");
    auto file_type = static_cast<FileType>(raw_type);
    auto file_type_class = get_file_type_class(file_type);  // safe: 0 <= raw_type < Size
    if (k == K_COMMON) {
      if (file_type_class != FileTypeClass::Document && file_type_class != FileTypeClass::Secure &&
          file_type_class != FileTypeClass::Encrypted)
        DECODE_FAIL("common class");
      location = FullRemoteFileLocation(file_type, remote_id, access_hash, DcId::from_value(dc), std::move(fref));
    } else {
      if (file_type_class != FileTypeClass::Photo)
        DECODE_FAIL("photo class");
      PhotoSizeSource source;
      if (k == K_THUMB) {
        auto thumbnail_type = static_cast<int32>(in.u8());
        if (!is_thumbnail_file_type(file_type))
          DECODE_FAIL("thumbnail type");
        source = PhotoSizeSource::thumbnail(file_type, thumbnail_type);
      } else if (k == K_DSMALL || k == K_DBIG) {
        if (file_type != FileType::ProfilePhoto)
          DECODE_FAIL("dialog photo type");
        source = PhotoSizeSource::dialog_photo(DialogId(dialog_id), dialog_access_hash, k == K_DBIG);
      } else {
        auto bytes = in.str();
        log_event::WithVersion<TlParser> parser(bytes);
        parser.set_version(static_cast<int32>(Version::Next) - 1);
        source.parse(parser);
        parser.fetch_end();
        if (parser.get_error() != nullptr)
          DECODE_FAIL("source parse");
        auto t = source.get_type("restore");
        if (t != PhotoSizeSource::Type::DialogPhotoSmallLegacy && t != PhotoSizeSource::Type::DialogPhotoBigLegacy &&
            t != PhotoSizeSource::Type::StickerSetThumbnailLegacy &&
            t != PhotoSizeSource::Type::StickerSetThumbnailVersion)
          DECODE_FAIL("source type");
      }
      if (in.bad || source.get_file_type("restore") != file_type)
        DECODE_FAIL("source file type");
      location = FullRemoteFileLocation(source, remote_id, access_hash, DcId::from_value(dc), std::move(fref));
    }
  } else if (k == K_TL) {
    auto bytes = in.str();
    if (in.bad)
      DECODE_FAIL("tl length");
    log_event::WithVersion<TlParser> parser(bytes);
    parser.set_version(static_cast<int32>(Version::Next) - 1);
    FullRemoteFileLocation l;
    l.parse(parser);
    parser.fetch_end();
    if (parser.get_error() != nullptr)
      DECODE_FAIL("tl parse");
    if (invalid_fref && (l.is_web() || !l.get_file_reference().empty()))
      DECODE_FAIL("tl fref");
    if (id_name) {
      if (l.is_web() || !(l.is_common() || l.is_photo()))
        DECODE_FAIL("tl id name");
      remote_id = l.get_id();
    }
    location = std::move(l);
  }
  if (invalid_fref)
    location.value().delete_file_reference(Slice());  // sets "#" again (FileLocation.h:331-337)
  LocalFileLocation local;
  if (has_local) {
    auto raw_type = static_cast<int32>(in.u8());
    auto pid = static_cast<size_t>(in.u8());
    auto rest = in.str();
    uint64 mtime = in.raw64();
    if (in.bad || raw_type >= static_cast<int32>(FileType::Size) || pid > prefixes.size())
      DECODE_FAIL("local");
    local = LocalFileLocation(static_cast<FileType>(raw_type), pid == 0 ? rest.str() : prefixes[pid - 1] + rest.str(),
                              mtime);
  }
  unique_ptr<FullGenerateFileLocation> generate;
  if (has_gen) {
    auto raw_type = static_cast<int32>(in.u8());
    string original_path = in.str().str();
    uint32 mode = in.u8();
    string conversion = mode == 1 ? string("#url#") : in.str().str();
    if (in.bad || raw_type >= static_cast<int32>(FileType::Size) || mode > 1)
      DECODE_FAIL("generate");
    generate = td::make_unique<FullGenerateFileLocation>(static_cast<FileType>(raw_type), std::move(original_path),
                                                         std::move(conversion));
  }
  int64 owner = has_owner ? in.dialog() : 0;
  int64 size = in.zz();
  int64 expected = expected_mode == 0 ? 0 : expected_mode == 1 ? size : in.zz();
  string remote_name;
  if (has_rname)
    remote_name = id_name ? to_string(remote_id) + in.str().str() : in.str().str();
  string url = url_mode == 2 ? in.str().str() : url_mode == 1 ? generate->original_path_ : string();
  int64 main = static_cast<int64>(node_id) + in.zz();
  if (in.bad || main <= 0 || main > std::numeric_limits<int32>::max())
    DECODE_FAIL("main");
  vector<FileId> file_ids;
  if ((ext & 1) != 0) {
    uint64 count = in.var(), main_index = in.var();
    if (in.bad || count < 1 || count > static_cast<uint64>(in.e - in.p) + 1 || main_index >= count)
      DECODE_FAIL("ids");
    for (uint64 i = 0; i < count; i++) {
      int64 id = i == main_index ? main : main + in.zz();
      if (in.bad || id <= 0 || id > std::numeric_limits<int32>::max())
        DECODE_FAIL("id");
      file_ids.push_back(FileId(static_cast<int32>(id), 0));
    }
  } else {
    file_ids.push_back(FileId(static_cast<int32>(main), 0));
  }
  uint64 flags = (ext & 2) != 0 ? in.var() : 0;
  int64 dl[3] = {0, 0, 0};
  if ((ext & 4) != 0) {
    for (auto &x : dl)
      x = in.zz();
  }
  uint64 frtime = (ext & 8) != 0 ? in.raw64() : double_bits(-1e10);
  auto full_source = location ? FileLocationSource::FromServer : FileLocationSource::None;
  bool is_full_alive = static_cast<bool>(location);
  auto main_priority = static_cast<int8>(location ? 1 : 0);
  if ((ext & 16) != 0) {
    uint32 s = in.u8(), a = in.u8();
    main_priority = static_cast<int8>(static_cast<uint8>(in.u8()));
    if (s > 4 || a > 1)
      DECODE_FAIL("state");
    full_source = static_cast<FileLocationSource>(s);
    is_full_alive = a != 0;
  }
  if (in.bad || in.p != in.e || flags >= 512 || ((ext & 2) != 0 && flags == 0))
    DECODE_FAIL("trailing");
  // construct, then assign every other member directly; never call setters (spec 7.5.5 rules 3-5, D5)
  auto node = td::make_unique<FileNode>(std::move(local), NewRemoteFileLocation(), std::move(generate), size, expected,
                                        std::move(remote_name), std::move(url), DialogId(owner), FileEncryptionKey(),
                                        FileId(static_cast<int32>(main), 0), main_priority);
  if (location)
    node->remote_.full = std::move(location);
  node->remote_.is_full_alive = is_full_alive;
  node->remote_.full_source = full_source;
  node->file_ids_ = std::move(file_ids);
  node->download_offset_ = dl[0];
  node->private_download_limit_ = dl[1];
  node->local_ready_prefix_size_ = dl[2];
  std::memcpy(&node->last_successful_force_reupload_time_, &frtime, 8);
  node->is_download_offset_dirty_ = (flags & 1) != 0;
  node->is_download_limit_dirty_ = (flags & 2) != 0;
  node->get_by_hash_ = (flags & 4) != 0;
  node->can_search_locally_ = (flags & 8) == 0;
  node->need_reload_photo_ = (flags & 16) != 0;
  node->pmc_changed_flag_ = (flags & 32) != 0;
  node->info_changed_flag_ = (flags & 64) != 0;
  node->upload_prefer_small_ = (flags & 128) != 0;
  node->ignore_download_limit_ = (flags & 256) != 0;
  node->need_load_from_pmc_ = need_load;
  return node;
#undef DECODE_FAIL
}

// Exact oracle (spec 7.9), public location API only; excludes last_access_ (Stage 0) and capacities.
inline void oracle(const FileNode &n, string &s) {
  s.clear();
  auto add = [&s](Slice v) {
    Out{s}.str(v);
  };
  auto num = [&s](int64 v) {
    Out{s}.zz(v);
  };
  add(serialize(n.local_));
  num(static_cast<int64>(n.upload_id_));
  num(n.download_offset_);
  num(n.private_download_limit_);
  num(n.local_ready_prefix_size_);
  num(n.remote_.partial != nullptr);
  if (n.remote_.full) {
    const auto &l = n.remote_.full.value();
    add(serialize(l));
    num(!l.is_web() && l.get_dc_id().is_external());
  } else {
    add("none");
  }
  num(n.remote_.is_full_alive);
  num(static_cast<int64>(n.remote_.full_source));
  num(static_cast<int64>(n.download_id_));
  if (n.generate_ != nullptr) {
    add(serialize(*n.generate_));
  } else {
    add("null");
  }
  num(static_cast<int64>(n.generate_id_));
  num(n.size_);
  num(n.expected_size_);
  add(n.remote_name_);
  add(n.url_);
  num(n.owner_dialog_id_.get());
  add(serialize(n.encryption_key_));
  num(n.encryption_key_.is_secret());
  num(n.encryption_key_.is_secure());
  num(static_cast<int64>(n.pmc_id_.get()));
  num(static_cast<int64>(n.file_ids_.size()));
  for (auto id : n.file_ids_) {
    num(id.get());
    num(id.get_remote());
  }
  num(n.main_file_id_.get());
  num(n.main_file_id_.get_remote());
  num(static_cast<int64>(double_bits(n.last_successful_force_reupload_time_)));
  num(n.upload_pause_.get_file_id().get());
  num(static_cast<int64>(n.upload_pause_.get_internal_upload_id()));
  for (int8 p : {n.upload_priority_, n.download_priority_, n.generate_priority_, n.generate_download_priority_,
                 n.generate_upload_priority_, n.main_file_id_priority_}) {
    num(p);
  }
  for (bool b : {n.is_download_offset_dirty_, n.is_download_limit_dirty_, n.get_by_hash_, n.can_search_locally_,
                 n.need_reload_photo_, n.is_download_started_, n.generate_was_update_, n.need_load_from_pmc_,
                 n.pmc_changed_flag_, n.info_changed_flag_, n.upload_was_update_file_reference_,
                 n.download_was_update_file_reference_, n.upload_prefer_small_, n.ignore_download_limit_}) {
    num(b);
  }
}
// CODEC-END

}  // namespace mcodec

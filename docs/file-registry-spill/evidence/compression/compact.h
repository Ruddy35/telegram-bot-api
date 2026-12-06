// Compact field-level record codec for spilled FileNodes.
//  C1 = self-contained record: varints, implied/derived fields, per-bot files-directory prefix stored once,
//       remote_name reconstructed from the remote id when it has TDLib's canonical form, no FileId (it is the key).
//  C2 = C1 inside a block, plus: FileId delta, "same remote identity as previous record" (photo sizes and document
//       thumbnails share id/access_hash/file_reference/dc), "same owner as previous", local file number delta.
#pragma once
#include "rec.h"

// ablation switches (all on = the C1/C2 formats in REPORT.md)
enum { O_CANON_NAME = 1, O_PATH_TOKENS = 2, O_SAME_REMOTE = 4, O_SAME_OWNER = 8, O_FILEID_DELTA = 16, O_ALL = 31 };
static int g_opt = O_ALL;

struct Ctx {
  std::string files_dir;  // "/var/lib/telegram-bot-api/<token>/" (one per bot)
  std::string temp_dir;   // "/var/lib/telegram-bot-api/temp/"
};

static const char *kExt[] = {"jpg", "webp", "png", "mp4", "oga", "pdf", "tgs", "webm", "mp3", "gif", "jpeg", "zip",
                             "docx", "xlsx", "txt", "csv"};
static const int kExtN = sizeof(kExt) / sizeof(kExt[0]);

static inline const char *type_dir_of(int32_t ft) {
  switch (ft) {
    case FT_Thumbnail: return "thumbnails";
    case FT_ProfilePhoto: return "profile_photos";
    case FT_Photo: return "photos";
    case FT_VoiceNote: return "voice";
    case FT_Video: return "videos";
    case FT_Document: return "documents";
    case FT_Sticker: return "stickers";
    case FT_Audio: return "music";
    case FT_Animation: return "animations";
    case FT_VideoNote: return "video_notes";
    default: return nullptr;
  }
}

struct Out {
  std::string &s;
  void u8(uint8_t v) { s.push_back((char)v); }
  void raw64(uint64_t v) { s.append((const char *)&v, 8); }
  void var(uint64_t v) {
    while (v >= 0x80) { s.push_back((char)(v | 0x80)); v >>= 7; }
    s.push_back((char)v);
  }
  void zz(int64_t v) { var(((uint64_t)v << 1) ^ (uint64_t)(v >> 63)); }
  void str(const std::string &v) { var(v.size()); s += v; }
};
struct In {
  const uint8_t *p;
  uint8_t u8() { return *p++; }
  uint64_t raw64() { uint64_t v; memcpy(&v, p, 8); p += 8; return v; }
  uint64_t var() {
    uint64_t v = 0; int sh = 0;
    while (*p & 0x80) { v |= (uint64_t)(*p++ & 0x7f) << sh; sh += 7; }
    v |= (uint64_t)(*p++) << sh;
    return v;
  }
  int64_t zz() { uint64_t v = var(); return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }
  void str(std::string &v) { size_t n = (size_t)var(); v.assign((const char *)p, n); p += n; }
};

static inline void put_dialog(Out &o, int64_t id) {
  if (id > 0) o.var((uint64_t)id << 2);
  else if (id < -1000000000000LL && id > -2000000000000LL) o.var(((uint64_t)(-1000000000000LL - id) << 2) | 1);
  else o.var((((uint64_t)id << 1) ^ (uint64_t)(id >> 63)) << 2 | 2);
}
static inline int64_t get_dialog(In &in) {
  uint64_t v = in.var();
  switch (v & 3) {
    case 0: return (int64_t)(v >> 2);
    case 1: return -1000000000000LL - (int64_t)(v >> 2);
    default: { uint64_t z = v >> 2; return (int64_t)(z >> 1) ^ -(int64_t)(z & 1); }
  }
}
static inline int ext_code(const std::string &e) {
  for (int i = 0; i < kExtN; i++) if (e == kExt[i]) return i;
  return -1;
}
static inline std::string canonical_name_stem(const Rec &r) {  // PhotoSizeSource::get_unique_name / DocumentsManager
  std::string id = std::to_string((uint64_t)r.id);
  switch (r.remote_kind) {
    case RK_PhotoThumb: return id + "_" + std::to_string(r.thumb_type);
    case RK_DialogSmall: return id;
    case RK_DialogBig: return id + "_1";
    case RK_Common: return id;
    default: return std::string();
  }
}

// flags0
enum { F_LOCAL = 8, F_GEN = 16, F_OWNER = 32, F_EXPECTED = 64, F_EXT = 128 };
// ext flags
enum { E_IDS = 1, E_URL = 2, E_URL_IS_GEN = 4, E_STATE = 8 };
// same-as-previous flags (C2 only)
enum { S_REMOTE = 1, S_OWNER = 2 };

static inline bool same_remote(const Rec &a, const Rec &b) {
  return a.dc_id == b.dc_id && a.file_reference == b.file_reference && a.id == b.id && a.access_hash == b.access_hash &&
         a.src_dialog_id == b.src_dialog_id && a.src_dialog_access_hash == b.src_dialog_access_hash &&
         a.remote_kind != RK_None && a.remote_kind != RK_Web && b.remote_kind != RK_None && b.remote_kind != RK_Web;
}

// prev != nullptr => C2 (block) mode
static inline void encode(const Rec &r, const Ctx &c, const Rec *prev, std::string &dst, bool allow_refs = true) {
  Out o{dst};
  uint8_t same = 0;
  if (prev) {
    o.var((g_opt & O_FILEID_DELTA) ? r.file_id - prev->file_id : r.file_id);
    if (allow_refs && (g_opt & O_SAME_REMOTE) && same_remote(r, *prev)) same |= S_REMOTE;
    if (allow_refs && (g_opt & O_SAME_OWNER) && r.owner_dialog_id == prev->owner_dialog_id && r.owner_dialog_id != 0) same |= S_OWNER;
  }
  bool has_expected = r.size == 0 && r.expected_size != 0;
  bool url_is_gen = r.has_generate && !r.url.empty() && r.url == r.gen_original_path;
  bool state = r.full_source != 4 || !r.is_full_alive || r.main_prio != 1;
  uint8_t ext = (r.extra_ids.empty() ? 0 : E_IDS) | (!r.url.empty() && !url_is_gen ? E_URL : 0) |
                (url_is_gen ? E_URL_IS_GEN : 0) | (state ? E_STATE : 0);
  uint8_t f0 = (uint8_t)(r.remote_kind | (r.local_kind ? F_LOCAL : 0) | (r.has_generate ? F_GEN : 0) |
                         (r.owner_dialog_id != 0 ? F_OWNER : 0) | (has_expected ? F_EXPECTED : 0) | (ext ? F_EXT : 0));
  if (prev) f0 = (uint8_t)(f0 & 0x7f), o.u8(same | (ext ? 4 : 0));  // F_EXT moved to the same-byte
  o.u8(f0);
  int dcc = (r.dc_id >= 0 && r.dc_id < 7) ? r.dc_id : 7;
  o.u8((uint8_t)(r.file_type | (dcc << 5)));
  if (dcc == 7) o.zz(r.dc_id);
  if (ext) o.u8(ext);
  if (!(same & S_REMOTE)) {
    switch (r.remote_kind) {
      case RK_Common: case RK_PhotoThumb:
        o.str(r.file_reference); o.raw64((uint64_t)r.id); o.raw64((uint64_t)r.access_hash);
        break;
      case RK_DialogSmall: case RK_DialogBig:
        o.str(r.file_reference); o.raw64((uint64_t)r.id); o.zz(r.access_hash); put_dialog(o, r.src_dialog_id);
        o.raw64((uint64_t)r.src_dialog_access_hash);
        break;
      case RK_Web:
        o.str(r.web_url); o.raw64((uint64_t)r.access_hash);
        break;
      default: break;
    }
  }
  if (r.remote_kind == RK_PhotoThumb) o.u8((uint8_t)r.thumb_type);
  if (r.owner_dialog_id != 0 && !(same & S_OWNER)) put_dialog(o, r.owner_dialog_id);
  o.var((uint64_t)(has_expected ? r.expected_size : r.size));
  // remote_name: 0 empty, 1 literal, 2 canonical stem + ext
  {
    int mode = 1, ec = 0;
    if (r.remote_name.empty()) mode = 0;
    else {
      std::string stem = canonical_name_stem(r);
      if ((g_opt & O_CANON_NAME) && !stem.empty() && r.remote_name.size() > stem.size() + 1 && r.remote_name.compare(0, stem.size(), stem) == 0 &&
          r.remote_name[stem.size()] == '.') {
        ec = ext_code(r.remote_name.substr(stem.size() + 1));
        if (ec >= 0) mode = 2;
      }
    }
    o.u8((uint8_t)(mode | (ec << 2)));
    if (mode == 1) o.str(r.remote_name);
  }
  if (r.local_kind) {
    // path modes: 0 literal, 1 files_dir + literal, 2 files_dir + type_dir/file_N.ext, 3 temp_dir + literal
    int mode = 0, ec = 0; uint64_t n = 0; std::string rest = r.local_path;
    const std::string &p = r.local_path;
    if (!(g_opt & O_PATH_TOKENS)) {
      // literal absolute path
    } else if (p.compare(0, c.files_dir.size(), c.files_dir) == 0) {
      mode = 1; rest = p.substr(c.files_dir.size());
      const char *td = type_dir_of(r.local_file_type);
      if (td) {
        std::string pre = std::string(td) + "/file_";
        if (rest.compare(0, pre.size(), pre) == 0) {
          size_t dot = rest.find('.', pre.size());
          std::string num = rest.substr(pre.size(), dot == std::string::npos ? std::string::npos : dot - pre.size());
          bool digits = !num.empty() && num.size() < 10 && num[0] != '0';
          for (char ch : num) digits = digits && ch >= '0' && ch <= '9';
          if (digits && dot != std::string::npos) {
            ec = ext_code(rest.substr(dot + 1));
            if (ec >= 0) { mode = 2; n = std::stoull(num); }
          }
        }
      }
    } else if (p.compare(0, c.temp_dir.size(), c.temp_dir) == 0) {
      mode = 3; rest = p.substr(c.temp_dir.size());
    }
    bool same_type = r.local_file_type == r.file_type;
    o.u8((uint8_t)(mode | (same_type ? 4 : 0) | (ec << 3)));
    if (!same_type) o.u8((uint8_t)r.local_file_type);
    if (mode == 2) o.var(n); else o.str(rest);
    o.raw64(r.mtime_nsec);
  }
  if (r.has_generate) {
    o.u8((uint8_t)r.gen_file_type);
    o.str(r.gen_original_path);
    if (r.gen_conversion == "#url#") o.u8(1); else { o.u8(0); o.str(r.gen_conversion); }
  }
  if (ext & E_URL) o.str(r.url);
  if (ext & E_STATE) { o.u8(r.full_source); o.u8(r.is_full_alive); o.u8((uint8_t)r.main_prio); }
  if (ext & E_IDS) {
    o.var(r.extra_ids.size());
    for (auto x : r.extra_ids) {
      if (prev) o.var(x); else o.zz((int64_t)x - (int64_t)r.file_id);
    }
  }
}

// Decodes one record; for C2, prev must hold the previously decoded record of the block (or nullptr for slot 0 of C1).
static inline const uint8_t *decode(const uint8_t *src, const Ctx &c, const Rec *prev, bool block_mode, Rec &r) {
  In in{src};
  uint8_t same = 0, f0;
  bool has_ext;
  if (block_mode) {
    uint64_t d = in.var();
    r.file_id = (g_opt & O_FILEID_DELTA) ? (prev ? prev->file_id : 0) + (uint32_t)d : (uint32_t)d;
    same = in.u8();
    has_ext = (same & 4) != 0;
    f0 = in.u8();
  } else {
    f0 = in.u8();
    has_ext = (f0 & F_EXT) != 0;
  }
  r.remote_kind = f0 & 7;
  uint8_t b1 = in.u8();
  r.file_type = b1 & 31;
  int dcc = b1 >> 5;
  r.dc_id = dcc == 7 ? (int32_t)in.zz() : dcc;
  uint8_t ext = has_ext ? in.u8() : 0;
  if (same & S_REMOTE) {
    r.file_reference = prev->file_reference; r.id = prev->id; r.access_hash = prev->access_hash;
    r.src_dialog_id = prev->src_dialog_id; r.src_dialog_access_hash = prev->src_dialog_access_hash;
    r.dc_id = prev->dc_id;
  } else {
    switch (r.remote_kind) {
      case RK_Common: case RK_PhotoThumb:
        in.str(r.file_reference); r.id = (int64_t)in.raw64(); r.access_hash = (int64_t)in.raw64();
        break;
      case RK_DialogSmall: case RK_DialogBig:
        in.str(r.file_reference); r.id = (int64_t)in.raw64(); r.access_hash = in.zz(); r.src_dialog_id = get_dialog(in);
        r.src_dialog_access_hash = (int64_t)in.raw64();
        break;
      case RK_Web:
        in.str(r.web_url); r.access_hash = (int64_t)in.raw64();
        break;
      default: break;
    }
  }
  if (r.remote_kind == RK_PhotoThumb) r.thumb_type = in.u8();
  if (f0 & F_OWNER) r.owner_dialog_id = (same & S_OWNER) ? prev->owner_dialog_id : get_dialog(in);
  uint64_t sz = in.var();
  if (f0 & F_EXPECTED) r.expected_size = (int64_t)sz; else r.size = (int64_t)sz;
  {
    uint8_t m = in.u8();
    int mode = m & 3, ec = m >> 2;
    if (mode == 1) in.str(r.remote_name);
    else if (mode == 2) r.remote_name = canonical_name_stem(r) + "." + kExt[ec];
  }
  if (f0 & F_LOCAL) {
    r.local_kind = 1;
    uint8_t m = in.u8();
    int mode = m & 3, ec = m >> 3;
    r.local_file_type = (m & 4) ? r.file_type : in.u8();
    if (mode == 2) {
      uint64_t n = in.var();
      r.local_path = c.files_dir + type_dir_of(r.local_file_type) + "/file_" + std::to_string(n) + "." + kExt[ec];
    } else {
      std::string rest; in.str(rest);
      r.local_path = mode == 1 ? c.files_dir + rest : mode == 3 ? c.temp_dir + rest : rest;
    }
    r.mtime_nsec = in.raw64();
  }
  if (f0 & F_GEN) {
    r.has_generate = true;
    r.gen_file_type = in.u8();
    in.str(r.gen_original_path);
    if (in.u8() == 1) r.gen_conversion = "#url#"; else in.str(r.gen_conversion);
  }
  if (ext & E_URL) in.str(r.url);
  if (ext & E_URL_IS_GEN) r.url = r.gen_original_path;
  if (ext & E_STATE) { r.full_source = in.u8(); r.is_full_alive = in.u8(); r.main_prio = (int8_t)in.u8(); }
  if (ext & E_IDS) {
    size_t n = (size_t)in.var();
    for (size_t i = 0; i < n; i++) {
      r.extra_ids.push_back(block_mode ? (uint32_t)in.var() : (uint32_t)((int64_t)r.file_id + in.zz()));
    }
  }
  return in.p;
}

static inline bool rec_equal(const Rec &a, const Rec &b) {
  return a.file_id == b.file_id && a.extra_ids == b.extra_ids && a.main_prio == b.main_prio &&
         a.full_source == b.full_source && a.is_full_alive == b.is_full_alive && a.remote_kind == b.remote_kind &&
         a.file_type == b.file_type && (a.remote_kind == RK_None || a.dc_id == b.dc_id) &&
         a.file_reference == b.file_reference && a.id == b.id && a.access_hash == b.access_hash &&
         a.thumb_type == b.thumb_type && a.src_dialog_id == b.src_dialog_id &&
         a.src_dialog_access_hash == b.src_dialog_access_hash && a.web_url == b.web_url &&
         a.local_kind == b.local_kind && a.local_file_type == b.local_file_type && a.mtime_nsec == b.mtime_nsec &&
         a.local_path == b.local_path && a.has_generate == b.has_generate && a.gen_file_type == b.gen_file_type &&
         a.gen_original_path == b.gen_original_path && a.gen_conversion == b.gen_conversion &&
         a.owner_dialog_id == b.owner_dialog_id &&
         ((a.size == 0 && a.expected_size != 0) ? a.expected_size == b.expected_size : a.size == b.size) &&
         a.remote_name == b.remote_name && a.url == b.url;
}

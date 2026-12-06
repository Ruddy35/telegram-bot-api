// Field-level model of one spilled FileNode (everything a restore needs) and a synthetic generator.
// Distributions are ESTIMATES modelled on how TDLib registers files for a bot (see REPORT.md, "Record model").
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

// TDLib FileType values (td/telegram/files/FileType.h)
enum FT : int32_t {
  FT_Thumbnail = 0, FT_ProfilePhoto = 1, FT_Photo = 2, FT_VoiceNote = 3, FT_Video = 4, FT_Document = 5,
  FT_Sticker = 8, FT_Audio = 9, FT_Animation = 10, FT_VideoNote = 13
};
// remote kinds
enum RK : uint8_t { RK_None = 0, RK_Common = 1, RK_PhotoThumb = 2, RK_DialogSmall = 3, RK_DialogBig = 4, RK_Web = 5 };

struct Rec {
  uint32_t file_id = 0;              // main FileId (key of the RAM index)
  std::vector<uint32_t> extra_ids;   // other FileIds merged into the node (FileNode::file_ids_)
  int8_t main_prio = 1;              // FileNode::main_file_id_priority_
  uint8_t full_source = 4;           // FileLocationSource::FromServer
  bool is_full_alive = true;
  uint8_t remote_kind = RK_None;
  int32_t file_type = 0;
  int32_t dc_id = 0;
  std::string file_reference;
  int64_t id = 0, access_hash = 0;
  int32_t thumb_type = 0;                                  // RK_PhotoThumb
  int64_t src_dialog_id = 0, src_dialog_access_hash = 0;   // RK_Dialog*
  std::string web_url;                                     // RK_Web
  uint8_t local_kind = 0;  // 0 empty, 1 full
  int32_t local_file_type = 0;
  uint64_t mtime_nsec = 0;
  std::string local_path;  // absolute, as in RAM
  bool has_generate = false;
  int32_t gen_file_type = 0;
  std::string gen_original_path, gen_conversion;
  int64_t owner_dialog_id = 0;  // 0 = invalid DialogId
  int64_t size = 0, expected_size = 0;
  std::string remote_name, url;
};

// ---------------- fields.bin I/O ----------------
struct W {
  std::string s;
  void u8(uint8_t v) { s.push_back((char)v); }
  void u32(uint32_t v) { s.append((const char *)&v, 4); }
  void u64(uint64_t v) { s.append((const char *)&v, 8); }
  void str(const std::string &v) { u32((uint32_t)v.size()); s += v; }
};
struct Rd {
  const char *p, *e;
  uint8_t u8() { return (uint8_t)*p++; }
  uint32_t u32() { uint32_t v; memcpy(&v, p, 4); p += 4; return v; }
  uint64_t u64() { uint64_t v; memcpy(&v, p, 8); p += 8; return v; }
  std::string str() { uint32_t n = u32(); std::string v(p, n); p += n; return v; }
};
inline void write_rec(W &w, const Rec &r) {
  w.u32(r.file_id); w.u8((uint8_t)r.extra_ids.size()); for (auto x : r.extra_ids) w.u32(x);
  w.u8((uint8_t)r.main_prio); w.u8(r.full_source); w.u8(r.is_full_alive); w.u8(r.remote_kind);
  w.u32((uint32_t)r.file_type); w.u32((uint32_t)r.dc_id); w.str(r.file_reference); w.u64((uint64_t)r.id);
  w.u64((uint64_t)r.access_hash); w.u32((uint32_t)r.thumb_type); w.u64((uint64_t)r.src_dialog_id);
  w.u64((uint64_t)r.src_dialog_access_hash); w.str(r.web_url); w.u8(r.local_kind); w.u32((uint32_t)r.local_file_type);
  w.u64(r.mtime_nsec); w.str(r.local_path); w.u8(r.has_generate); w.u32((uint32_t)r.gen_file_type);
  w.str(r.gen_original_path); w.str(r.gen_conversion); w.u64((uint64_t)r.owner_dialog_id); w.u64((uint64_t)r.size);
  w.u64((uint64_t)r.expected_size); w.str(r.remote_name); w.str(r.url);
}
inline Rec read_rec(Rd &d) {
  Rec r;
  r.file_id = d.u32(); int n = d.u8(); for (int i = 0; i < n; i++) r.extra_ids.push_back(d.u32());
  r.main_prio = (int8_t)d.u8(); r.full_source = d.u8(); r.is_full_alive = d.u8(); r.remote_kind = d.u8();
  r.file_type = (int32_t)d.u32(); r.dc_id = (int32_t)d.u32(); r.file_reference = d.str(); r.id = (int64_t)d.u64();
  r.access_hash = (int64_t)d.u64(); r.thumb_type = (int32_t)d.u32(); r.src_dialog_id = (int64_t)d.u64();
  r.src_dialog_access_hash = (int64_t)d.u64(); r.web_url = d.str(); r.local_kind = d.u8();
  r.local_file_type = (int32_t)d.u32(); r.mtime_nsec = d.u64(); r.local_path = d.str(); r.has_generate = d.u8();
  r.gen_file_type = (int32_t)d.u32(); r.gen_original_path = d.str(); r.gen_conversion = d.str();
  r.owner_dialog_id = (int64_t)d.u64(); r.size = (int64_t)d.u64(); r.expected_size = (int64_t)d.u64();
  r.remote_name = d.str(); r.url = d.str();
  return r;
}
inline bool load_file(const char *path, std::string &out) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  out.resize((size_t)n);
  size_t got = fread(&out[0], 1, (size_t)n, f);
  fclose(f);
  return got == (size_t)n;
}
inline std::vector<Rec> load_recs(const char *path) {
  std::string s; std::vector<Rec> v;
  if (!load_file(path, s)) { fprintf(stderr, "cannot read %s\n", path); exit(1); }
  Rd d{s.data(), s.data() + s.size()};
  uint32_t n = d.u32(); v.reserve(n);
  for (uint32_t i = 0; i < n; i++) v.push_back(read_rec(d));
  return v;
}
// length-prefixed blob list file: u32 count, then (u32 len, bytes)*
inline void save_blobs(const char *path, const std::vector<std::string> &b) {
  FILE *f = fopen(path, "wb");
  uint32_t n = (uint32_t)b.size(); fwrite(&n, 4, 1, f);
  for (auto &x : b) { uint32_t l = (uint32_t)x.size(); fwrite(&l, 4, 1, f); fwrite(x.data(), 1, l, f); }
  fclose(f);
}
inline std::vector<std::string> load_blobs(const char *path) {
  std::string s; std::vector<std::string> v;
  if (!load_file(path, s)) { fprintf(stderr, "cannot read %s\n", path); exit(1); }
  const char *p = s.data(); uint32_t n; memcpy(&n, p, 4); p += 4; v.reserve(n);
  for (uint32_t i = 0; i < n; i++) { uint32_t l; memcpy(&l, p, 4); p += 4; v.emplace_back(p, l); p += l; }
  return v;
}

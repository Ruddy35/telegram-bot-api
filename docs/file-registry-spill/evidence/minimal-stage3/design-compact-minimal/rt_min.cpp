// Option-1 codec on real td::FileNode objects (label design-compact-minimal).
//  1. round trip of the 22 crafted nodes of spillspec/core-stage3/rt.cpp (plus 4 extra edge cases);
//  2. round trip of the synthetic population of spill/compression/gen.cpp (Rec -> real FileNode);
//  3. record sizes, glibc chunk sizes, encode / spill (with verify) / restore timings.
// Access control: the location headers are compiled with normal access; only FileManager.h (FileNode) is compiled
// with `#define private public`, which emulates FileManager's friendship with FileNode. Scratch only.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <malloc.h>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "rec.h"

#include "td/actor/actor.h"
#include "td/utils/common.h"
#include "td/utils/Slice.h"
#include "td/utils/misc.h"
#include "td/utils/optional.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/net/DcId.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/Version.h"

#define private public
#include "td/telegram/files/FileManager.h"
#undef private

#include "mcodec.h"

using td::FileNode;
using td::int32;
using td::int64;
using td::string;
using td::uint32;

static size_t chunk_of(size_t n) {  // glibc x86_64 chunk size of malloc(n)
  return std::max<size_t>(32, (n + 8 + 15) & ~static_cast<size_t>(15));
}
static double now_ns() {
  return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count());
}

static std::vector<string> g_prefixes;

// full spill-side check of one node: kind choice, encode, decode, oracle compare, kind-7 fallback
struct RtResult {
  bool ok = false;
  int kind = -1;
  size_t len = 0;
  string why;
};
static RtResult roundtrip(const FileNode &n, uint32 node_id) {
  RtResult r;
  if (auto rej = mcodec::node_rejection(n)) {
    r.why = string("ineligible:") + rej;
    return r;
  }
  string a, b, rec;
  mcodec::oracle(n, a);
  int pref = mcodec::preferred_kind(n);
  for (int kind : {pref, static_cast<int>(mcodec::K_TL)}) {
    if (kind == mcodec::K_TL && pref == mcodec::K_TL && r.kind != -1) break;
    if (kind == mcodec::K_TL && !n.remote_.full) break;
    r.kind = kind;
    mcodec::encode(n, node_id, kind, g_prefixes, rec);
    size_t consumed = 0;
    const char *err = nullptr;
    auto back = mcodec::decode(reinterpret_cast<const unsigned char *>(rec.data()), rec.size(), node_id, g_prefixes,
                               &consumed, &err);
    if (back == nullptr) {
      r.why += string("decode:") + err + " ";
      continue;
    }
    if (consumed != rec.size()) {
      r.why += "length ";
      continue;
    }
    mcodec::oracle(*back, b);
    if (a != b) {
      r.why += "oracle ";
      continue;
    }
    r.ok = true;
    r.len = rec.size();
    return r;
  }
  return r;
}

// ---------------- crafted nodes (copied from spillspec/core-stage3/rt.cpp, public API only) ----------------
static std::unique_ptr<FileNode> mk(td::LocalFileLocation local, td::NewRemoteFileLocation remote,
                                    td::unique_ptr<td::FullGenerateFileLocation> gen, int64 size, int64 expected,
                                    string remote_name, string url, int64 owner, int32 id, td::int8 prio) {
  return std::make_unique<FileNode>(std::move(local), std::move(remote), std::move(gen), size, expected,
                                    std::move(remote_name), std::move(url), td::DialogId(owner),
                                    td::FileEncryptionKey(), td::FileId(id, 0), prio);
}
static td::NewRemoteFileLocation rem(td::FullRemoteFileLocation l) {
  return td::NewRemoteFileLocation(td::RemoteFileLocation(std::move(l)), td::FileLocationSource::FromServer);
}
// FullLegacy can only be built by parse (no public constructor accepts it: get_file_type is UNREACHABLE)
static td::FullRemoteFileLocation make_full_legacy(int64 id, int64 ah, const string &ref) {
  td::FullRemoteFileLocation thumb(td::PhotoSizeSource::thumbnail(td::FileType::Photo, 'x'), id, ah,
                                   td::DcId::internal(2), ref);
  string bytes = td::serialize(thumb);
  string tail = td::serialize(td::PhotoSizeSource::thumbnail(td::FileType::Photo, 'x'));
  CHECK(bytes.size() > tail.size() && bytes.compare(bytes.size() - tail.size(), tail.size(), tail) == 0);
  bytes.resize(bytes.size() - tail.size());
  bytes += td::serialize(td::PhotoSizeSource::full_legacy(123456, 789, 42));
  td::log_event::WithVersion<td::TlParser> parser(bytes);
  parser.set_version(static_cast<int32>(td::Version::Next) - 1);
  td::FullRemoteFileLocation l;
  l.parse(parser);
  parser.fetch_end();
  CHECK(parser.get_error() == nullptr);
  CHECK(l.get_source().get_type("t") == td::PhotoSizeSource::Type::FullLegacy);
  return l;
}

static void crafted() {
  std::printf("sizeof(FileNode)=%zu\n", sizeof(FileNode));
  const string ref = string("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d", 29);
  const int64 id = 5000000000000000001LL, ah = -7000000000000000003LL;
  auto dc2 = [] { return td::DcId::internal(2); };
  std::vector<std::pair<string, std::unique_ptr<FileNode>>> cases;
  auto doc = [&] { return td::FullRemoteFileLocation(td::FileType::Document, id, ah, dc2(), ref); };
  cases.emplace_back("L01 document FromServer (defaults)", mk({}, rem(doc()), nullptr, 12345, 0, string("doc.pdf"), "", 0, 10, 1));
  cases.emplace_back("L02 photo Thumbnail 'x' (Photo)", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::thumbnail(td::FileType::Photo, 'x'), id, ah, dc2(), ref)), nullptr, 50000, 0, std::to_string(id) + "_120.jpg", "", 777, 11, 1));
  cases.emplace_back("L03 document thumbnail 'm' (Thumbnail)", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::thumbnail(td::FileType::Thumbnail, 'm'), id, ah, dc2(), ref)), nullptr, 3000, 0, "", "", 777, 12, 1));
  cases.emplace_back("L04 DialogPhotoSmall", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::dialog_photo(td::DialogId(static_cast<int64>(12345678)), 99, false), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 13, 1));
  cases.emplace_back("L05 DialogPhotoBig", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::dialog_photo(td::DialogId(static_cast<int64>(-1001234567890LL)), 98, true), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 14, 1));
  cases.emplace_back("L06 FullLegacy (old file_id)", mk({}, rem(make_full_legacy(id, ah, ref)), nullptr, 0, 0, "", "", 0, 15, 1));
  cases.emplace_back("L07 DialogPhotoSmallLegacy", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::dialog_photo_legacy(td::DialogId(static_cast<int64>(555)), 1, false, 123456, 789), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 16, 1));
  cases.emplace_back("L08 DialogPhotoBigLegacy", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::dialog_photo_legacy(td::DialogId(static_cast<int64>(555)), 1, true, 123456, 789), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 17, 1));
  cases.emplace_back("L09 StickerSetThumbnailLegacy", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::sticker_set_thumbnail_legacy(77, 88, 123456, 789), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 18, 1));
  cases.emplace_back("L10 StickerSetThumbnailVersion", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::sticker_set_thumbnail(77, 88, 5), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 19, 1));
  cases.emplace_back("L11 web file", mk({}, rem(td::FullRemoteFileLocation(td::FileType::Photo, "https://example.org/a.jpg", ah)), nullptr, 0, 0, "", "", 0, 20, 1));
  cases.emplace_back("L12 local Full only (--local upload)", mk(td::LocalFileLocation(td::FileType::Document, "/srv/up/report.pdf", 1700000000123456789ULL), {}, nullptr, 4096, 0, "", "", 0, 21, 0));
  cases.emplace_back("L13 generate #url# + url_", mk({}, {}, td::make_unique<td::FullGenerateFileLocation>(td::FileType::Photo, "https://example.org/b.jpg", "#url#"), 0, 0, "", "https://example.org/b.jpg", 0, 22, 0));
  cases.emplace_back("L14 remote + local Full (downloaded)", mk(td::LocalFileLocation(td::FileType::Document, "/var/lib/telegram-bot-api/123:abc/documents/file_7.pdf", 1700000000000000000ULL), rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 23, 1));
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 24, 1);
    n->delete_file_reference(ref);
    n->pmc_changed_flag_ = false;
    cases.emplace_back("L15 deleted file reference ('#')", std::move(n));
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 30, 1);
    n->file_ids_ = {td::FileId(31, 0), td::FileId(30, 0), td::FileId(32, 0)};
    cases.emplace_back("L16 merged, main_file_id not first", std::move(n));
  }
  cases.emplace_back("L17 expected_size_ == size_ != 0", mk({}, rem(doc()), nullptr, 12345, 12345, "doc.pdf", "", 0, 33, 1));
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 34, 1);
    n->can_search_locally_ = false;
    cases.emplace_back("L18 can_search_locally_ = false", std::move(n));
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 35, 1);
    n->last_successful_force_reupload_time_ = 123.5;
    cases.emplace_back("L19 last_successful_force_reupload_time_", std::move(n));
  }
  {
    auto n = mk({}, {}, td::make_unique<td::FullGenerateFileLocation>(td::FileType::Photo, "/tmp/x.png", "#file_id#7"), 0, 0, "", "", 0, 36, 0);
    n->pmc_changed_flag_ = true;
    cases.emplace_back("L20 generate-only, pmc_changed_flag_ stuck", std::move(n));
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 37, 1);
    n->need_load_from_pmc_ = true;
    cases.emplace_back("L21 typical bot node (need_load_from_pmc_)", std::move(n));
  }
  {
    auto n = mk(td::LocalFileLocation(td::FileType::Document, "/var/lib/telegram-bot-api/123:abc/documents/file_8.pdf", 1700000000000000000ULL), rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 38, 1);
    n->download_offset_ = 100;
    n->private_download_limit_ = 200;
    n->local_ready_prefix_size_ = 300;
    n->is_download_offset_dirty_ = true;
    cases.emplace_back("L22 download offset/limit/prefix left after getFile", std::move(n));
  }
  // extra edge cases (not in rt.cpp)
  cases.emplace_back("X23 owner = INT64_MIN (dialog tag 3)", mk({}, rem(doc()), nullptr, 1, 0, "", "", std::numeric_limits<int64>::min(), 39, 1));
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 777, "doc.pdf", "", 0, 40, 1);
    n->remote_.is_full_alive = false;
    n->remote_.full_source = td::FileLocationSource::FromUser;
    n->main_file_id_priority_ = 5;
    n->file_ids_ = {td::FileId(41, 0), td::FileId(1, 0), td::FileId(40, 0)};
    cases.emplace_back("X24 state + expected explicit + far ids", std::move(n));
  }
  cases.emplace_back("X25 photo with id-prefixed name, '#'", [&] {
    auto n = mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::thumbnail(td::FileType::Photo, 'y'), id, ah, dc2(), ref)), nullptr, 1, 0, std::to_string(id) + "_121.jpg", "", 777, 42, 1);
    n->delete_file_reference(ref);
    return n;
  }());
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 43, 1);
    n->upload_pause_ = td::FileUploadId(td::FileId(43, 0), 5);
    cases.emplace_back("X26 upload_pause_ set (must be ineligible)", std::move(n));
  }

  std::printf("\n%-52s | %-6s | %4s | %s\n", "case", "kind", "len", "option-1 codec round trip (exact oracle)");
  size_t ok = 0;
  for (size_t i = 0; i < cases.size(); i++) {
    auto &c = cases[i];
    auto r = roundtrip(*c.second, static_cast<uint32>(100 + i));
    ok += r.ok;
    std::printf("%-52s | %-6d | %4zu | %s %s\n", c.first.c_str(), r.kind, r.len, r.ok ? "OK" : "FAIL", r.why.c_str());
  }
  std::printf("crafted: %zu of %zu OK (X26 is expected to be ineligible)\n", ok, cases.size());
  // persistent id of the '#' node after the round trip
  {
    auto &n = *cases[14].second;
    string rec;
    mcodec::encode(n, 114, mcodec::preferred_kind(n), g_prefixes, rec);
    size_t consumed;
    const char *err;
    auto back = mcodec::decode(reinterpret_cast<const unsigned char *>(rec.data()), rec.size(), 114, g_prefixes,
                               &consumed, &err);
    std::printf("L15 persistent file_id equal after option-1 round trip: %s\n",
                back && back->get_persistent_file_id() == n.get_persistent_file_id() ? "yes" : "NO");
  }
}

// ---------------- synthetic population: Rec (gen.cpp) -> real FileNode ----------------
static std::unique_ptr<FileNode> node_from_rec(const Rec &r) {
  td::NewRemoteFileLocation remote;
  auto dc = r.remote_kind == RK_None || r.remote_kind == RK_Web ? td::DcId::empty() : td::DcId::internal(r.dc_id);
  bool has_remote = true;
  switch (r.remote_kind) {
    case RK_Common:
      remote.full = td::FullRemoteFileLocation(static_cast<td::FileType>(r.file_type), r.id, r.access_hash, dc,
                                               r.file_reference);
      break;
    case RK_PhotoThumb:
      remote.full = td::FullRemoteFileLocation(
          td::PhotoSizeSource::thumbnail(static_cast<td::FileType>(r.file_type), r.thumb_type), r.id, r.access_hash,
          dc, r.file_reference);
      break;
    case RK_DialogSmall:
    case RK_DialogBig:
      remote.full = td::FullRemoteFileLocation(
          td::PhotoSizeSource::dialog_photo(td::DialogId(r.src_dialog_id), r.src_dialog_access_hash,
                                            r.remote_kind == RK_DialogBig),
          r.id, r.access_hash, dc, r.file_reference);
      break;
    case RK_Web:
      remote.full = td::FullRemoteFileLocation(static_cast<td::FileType>(r.file_type), r.web_url, r.access_hash);
      break;
    default:
      has_remote = false;
  }
  if (has_remote) {
    remote.full_source = static_cast<td::FileLocationSource>(r.full_source);
    remote.is_full_alive = r.is_full_alive;
  }
  td::LocalFileLocation local;
  if (r.local_kind) {
    local = td::LocalFileLocation(static_cast<td::FileType>(r.local_file_type), r.local_path, r.mtime_nsec);
  }
  td::unique_ptr<td::FullGenerateFileLocation> gen;
  if (r.has_generate) {
    gen = td::make_unique<td::FullGenerateFileLocation>(static_cast<td::FileType>(r.gen_file_type),
                                                        r.gen_original_path, r.gen_conversion);
  }
  auto node = std::make_unique<FileNode>(std::move(local), std::move(remote), std::move(gen), r.size,
                                         r.expected_size, r.remote_name, r.url, td::DialogId(r.owner_dialog_id),
                                         td::FileEncryptionKey(), td::FileId(static_cast<int32>(r.file_id), 0),
                                         static_cast<td::int8>(has_remote ? 1 : 0));
  for (auto x : r.extra_ids) node->file_ids_.push_back(td::FileId(static_cast<int32>(x), 0));
  node->need_load_from_pmc_ = has_remote;  // register_remote sets it for every new node (FileManager.cpp:1806)
  return node;
}

static void build_prefixes(const string &files_dir) {
  // production: get_files_base_dir / get_files_dir / get_files_temp_dir for all t < FileType::Size (spec 7.5.2)
  static const char *type_dirs[] = {"thumbnails", "profile_photos", "photos", "voice", "videos", "documents",
                                    "secret", "temp", "stickers", "music", "animations", "secret_thumbnails",
                                    "wallpapers", "video_notes", "passport", "passport", "wallpapers", "documents",
                                    "notification_sounds", "call_logs", "stories", "video_stories", "photos",
                                    "videos", "video_notes", "voice", "photos", "photos"};
  g_prefixes.clear();
  g_prefixes.push_back(files_dir);
  for (auto d : type_dirs) g_prefixes.push_back(files_dir + d + "/");
  std::sort(g_prefixes.begin(), g_prefixes.end());
  g_prefixes.erase(std::unique(g_prefixes.begin(), g_prefixes.end()), g_prefixes.end());
  std::stable_sort(g_prefixes.begin(), g_prefixes.end(),
                   [](const string &a, const string &b) { return a.size() > b.size(); });
}

struct Stats {
  std::vector<size_t> lens;
  std::map<int, size_t> kinds;
  size_t fail = 0, inel = 0;
};


// ---------------- C2+ size model on the same real nodes (option 3 estimate) ----------------
// Starts from the measured option-1 record of each node and applies the C2+ block rules of spec 7.4/7.5:
// minus the length prefix, plus a 2-byte offset slot, plus a 1-byte node_delta (zz of +1 in order), minus the
// remote identity if SAME_REMOTE applies, minus the owner if SAME_OWNER applies; anchors every 16 records;
// 4064 usable bytes per 4080-byte block (16-byte header), blocks closed when the next record does not fit.
static size_t varint_len(uint64_t v) {
  size_t n = 1;
  while (v >= 0x80) { v >>= 7; n++; }
  return n;
}
static size_t zz_len(int64 v) {
  return varint_len((static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63));
}
struct C2Key {
  int kind = -1;
  int64 id = 0, ah = 0, did = 0, dah = 0, owner = 0;
  int32 dc = 0;
  string fref;
  bool inv = false;
};
static void c2plus_model(const std::vector<Rec> &recs, const std::vector<size_t> &order, const char *name) {
  size_t block_used = 0, in_block = 0, blocks = 0, recs_n = 0;
  double bytes = 0, same_remote = 0, same_owner = 0;
  C2Key prev;
  string rec;
  for (auto i : order) {
    auto n = node_from_rec(recs[i]);
    int kind = mcodec::preferred_kind(*n);
    mcodec::encode(*n, static_cast<uint32>(i + 1), kind, g_prefixes, rec);
    C2Key cur;
    cur.kind = n->remote_.full ? kind : 0;
    size_t identity = 0;
    if (cur.kind >= 1 && cur.kind <= 5) {
      const auto &l = n->remote_.full.value();
      cur.id = l.get_id();
      cur.ah = l.get_access_hash();
      cur.dc = l.get_dc_id().get_value();
      cur.inv = !l.has_file_reference();
      cur.fref = cur.inv ? string() : l.get_file_reference().str();
      identity = varint_len(cur.fref.size()) + cur.fref.size() + 8;
      if (cur.kind == 3 || cur.kind == 4) {
        auto src = l.get_source();
        cur.did = src.dialog_photo().dialog_id.get();
        cur.dah = src.dialog_photo().dialog_access_hash;
        identity += zz_len(cur.ah) + zz_len(cur.did) + 8;
      } else {
        identity += 8;
      }
    }
    cur.owner = n->owner_dialog_id_.get();
    size_t len = rec.size() - (rec.size() - 1 < 128 ? 1 : 2) + 2 + 1;  // -length prefix +offset +node_delta
    for (int attempt = 0; attempt < 2; attempt++) {
      bool anchor = in_block % 16 == 0;
      size_t l2 = len;
      bool sr = false, so = false;
      if (!anchor && cur.kind >= 1 && cur.kind <= 5 && prev.kind >= 1 && prev.kind <= 5 &&
          ((cur.kind == 3 || cur.kind == 4) == (prev.kind == 3 || prev.kind == 4)) && cur.id == prev.id &&
          cur.ah == prev.ah && cur.dc == prev.dc && cur.fref == prev.fref && cur.inv == prev.inv &&
          cur.did == prev.did && cur.dah == prev.dah) {
        l2 -= identity;
        sr = true;
      }
      if (!anchor && cur.owner != 0 && cur.owner == prev.owner) {
        l2 -= zz_len(cur.owner);
        so = true;
      }
      if (block_used + l2 > 4064 && in_block > 0) {  // close the block, re-encode as an anchor (D-26)
        blocks++;
        block_used = 0;
        in_block = 0;
        continue;
      }
      block_used += l2;
      in_block++;
      bytes += static_cast<double>(l2);
      same_remote += sr;
      same_owner += so;
      break;
    }
    prev = cur;
    recs_n++;
  }
  blocks++;
  double nrec = static_cast<double>(recs_n);
  std::printf("C2+ model %-10s: %.1f B/rec in records+offsets, %.1f B/rec as 4080-B blocks (%.1f rec/block); "
              "SAME_REMOTE %.1f%%, SAME_OWNER %.1f%%; 665,053 recs = %.1f MiB of blocks\n",
              name, bytes / nrec, static_cast<double>(blocks) * 4080.0 / nrec, nrec / static_cast<double>(blocks),
              100.0 * same_remote / nrec, 100.0 * same_owner / nrec,
              static_cast<double>(blocks) * 4080.0 / nrec * 665053 / 1048576.0);
}

static void population(const char *path, size_t limit, bool timing) {
  auto recs = load_recs(path);
  if (recs.size() > limit) recs.resize(limit);
  // files dir of the generated bot: "/var/lib/telegram-bot-api/<token>/"
  string files_dir;
  for (auto &r : recs) {
    if (r.local_kind && r.local_path.compare(0, 31, "/var/lib/telegram-bot-api/temp/") != 0) {
      auto p = r.local_path.find('/', 26);
      files_dir = r.local_path.substr(0, p + 1);
      break;
    }
  }
  build_prefixes(files_dir);

  struct Variant {
    const char *name;
    mcodec::Options o;
  };
  std::vector<Variant> variants = {
      {"default (id-prefixed names, prefix table, kinds 1-5+7)", {true, false, false, true}},
      {"no id-prefixed names (literal remote_name)", {false, false, false, true}},
      {"no prefix table (literal local paths)", {true, false, false, false}},
      {"no kind 5", {true, false, true, true}},
      {"remote always TL (kind 7 only)", {true, true, false, true}},
      {"remote always TL, literal names, literal paths", {false, true, false, false}},
  };
  std::printf("\n=== population %s: %zu records, files_dir %s, %zu prefixes ===\n", path, recs.size(), files_dir.c_str(),
              g_prefixes.size());
  for (auto &v : variants) {
    mcodec::g_opt = v.o;
    if (!v.o.prefixes) {
      auto saved = g_prefixes;
      g_prefixes.clear();
      (void)saved;
    } else {
      build_prefixes(files_dir);
    }
    Stats st;
    for (size_t i = 0; i < recs.size(); i++) {
      auto n = node_from_rec(recs[i]);
      auto r = roundtrip(*n, static_cast<uint32>(i + 1));
      if (!r.ok) {
        if (r.why.compare(0, 10, "ineligible") == 0) st.inel++; else st.fail++;
        if (st.fail <= 3 && r.why.compare(0, 10, "ineligible") != 0) std::printf("  FAIL rec %zu: %s\n", i, r.why.c_str());
        continue;
      }
      st.lens.push_back(r.len);
      st.kinds[r.kind]++;
    }
    std::sort(st.lens.begin(), st.lens.end());
    double sum = 0, chunk = 0;
    std::map<size_t, size_t> chunks;
    for (auto l : st.lens) {
      sum += static_cast<double>(l);
      chunk += static_cast<double>(chunk_of(l));
      chunks[chunk_of(l)]++;
    }
    auto q = [&](double f) { return st.lens[static_cast<size_t>(f * static_cast<double>(st.lens.size() - 1))]; };
    double n = static_cast<double>(st.lens.size());
    std::printf("\n-- %s\n   ok %zu, fail %zu, ineligible %zu\n", v.name, st.lens.size(), st.fail, st.inel);
    std::printf("   record bytes: mean %.1f  p10 %zu p50 %zu p90 %zu p99 %zu max %zu\n", sum / n, q(0.1), q(0.5), q(0.9),
                q(0.99), st.lens.back());
    std::printf("   glibc chunk (malloc per record): mean %.1f B (overhead %.1f B/rec); 665,053 recs = %.1f MiB\n",
                chunk / n, (chunk - sum) / n, chunk / n * 665053 / 1048576.0);
    std::printf("   packed (arena, 4-B locator): %.1f B/rec; 665,053 recs = %.1f MiB (+locator 2.5 MiB)\n", sum / n,
                sum / n * 665053 / 1048576.0);
    std::printf("   kinds:");
    for (auto &kv : st.kinds) std::printf(" K%d=%.1f%%", kv.first, 100.0 * static_cast<double>(kv.second) / n);
    std::printf("\n   chunk histogram:");
    for (auto &kv : chunks) std::printf(" %zu:%.1f%%", kv.first, 100.0 * static_cast<double>(kv.second) / n);
    std::printf("\n");
  }
  mcodec::g_opt = mcodec::Options();
  build_prefixes(files_dir);
  if (std::getenv("C2MODEL")) {
    if (std::getenv("NOIDNAME")) mcodec::g_opt.id_name = false;  // literal remote_name, as the spec's D-17
    std::vector<size_t> order(recs.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    c2plus_model(recs, order, "ordered");
    std::mt19937_64 g(99);
    std::vector<size_t> part = order;  // 30% of the records moved to random positions (re-spilled out of order)
    for (size_t i = 0; i < part.size(); i++) {
      if (g() % 10 < 3) std::swap(part[i], part[g() % part.size()]);
    }
    c2plus_model(recs, part, "30%-swap");
    std::shuffle(order.begin(), order.end(), g);
    c2plus_model(recs, order, "shuffled");
    mcodec::g_opt = mcodec::Options();
  }
  if (std::getenv("FUZZ")) {
    // random single-byte changes, truncations and insertions of valid records: decode must return an error or a node
    // (whose oracle is then computed); it must never abort. Records: the first 5000 nodes, every 37th record.
    std::mt19937_64 rng(12345);
    size_t decoded = 0, rejected = 0, same = 0, total = 0;
    string rec, oa, ob;
    for (size_t i = 0; i < recs.size() && total < 2000000; i += 37) {
      auto n = node_from_rec(recs[i]);
      mcodec::encode(*n, static_cast<uint32>(i + 1), mcodec::preferred_kind(*n), g_prefixes, rec);
      mcodec::oracle(*n, oa);
      for (int m = 0; m < 100; m++) {
        string x = rec;
        int op = static_cast<int>(rng() % 4);
        size_t pos = static_cast<size_t>(rng() % x.size());
        if (op == 0) x[pos] = static_cast<char>(rng());
        else if (op == 1) x[pos] ^= static_cast<char>(1 << (rng() % 8));
        else if (op == 2) x.resize(pos);
        else x.insert(pos, 1, static_cast<char>(rng()));
        size_t consumed;
        const char *err;
        auto back = mcodec::decode(reinterpret_cast<const unsigned char *>(x.data()), x.size(),
                                   static_cast<uint32>(i + 1), g_prefixes, &consumed, &err);
        total++;
        if (back == nullptr) {
          rejected++;
          continue;
        }
        decoded++;
        mcodec::oracle(*back, ob);
        same += ob == oa && consumed == x.size();
      }
    }
    std::printf("\nfuzz: %zu mutated records, %zu rejected by decode, %zu decoded (%zu of them identical to the "
                "original node, i.e. the mutation hit an ignored bit), 0 aborts\n",
                total, rejected, decoded, same);
  }
  if (!timing) return;

  // ---------- memory and timings on the default variant ----------
  // 1. heap of the hot nodes (node + owned heap), measured with mallinfo2
  size_t N = recs.size();
  std::vector<std::unique_ptr<FileNode>> nodes(N);
  malloc_trim(0);
  auto m0 = mallinfo2();
  for (size_t i = 0; i < N; i++) nodes[i] = node_from_rec(recs[i]);
  auto m1 = mallinfo2();
  std::printf("\nheap of %zu hot nodes: %.1f B/node (node + owned strings/vectors, glibc chunks)\n", N,
              static_cast<double>(m1.uordblks - m0.uordblks) / static_cast<double>(N));
  // 2. spill all: encode, malloc record, verify (decode from the malloc'ed bytes + 2 oracles), delete node
  std::vector<unsigned char *> slot(N, nullptr);
  std::vector<double> consol;
  consol.reserve(N / 100);
  std::vector<double> spill_t(N);
  string scratch, oa, ob;
  size_t verify_fail = 0;
  for (size_t i = 0; i < N; i++) {
    double t0 = now_ns();
    auto &n = *nodes[i];
    if (mcodec::node_rejection(n) != nullptr) continue;
    mcodec::encode(n, static_cast<uint32>(i + 1), mcodec::preferred_kind(n), g_prefixes, scratch);
    auto *p = static_cast<unsigned char *>(std::malloc(scratch.size()));
    std::memcpy(p, scratch.data(), scratch.size());
    size_t consumed;
    const char *err;
    auto back = mcodec::decode(p, scratch.size(), static_cast<uint32>(i + 1), g_prefixes, &consumed, &err);
    bool ok = back != nullptr && consumed == scratch.size();
    if (ok) {
      mcodec::oracle(n, oa);
      mcodec::oracle(*back, ob);
      ok = oa == ob;
    }
    back.reset();
    if (!ok) {
      verify_fail++;
      std::free(p);
      continue;
    }
    nodes[i].reset();
    slot[i] = p;
    spill_t[i] = now_ns() - t0;
    if (i % 150 == 149) {  // a large allocation, as TDLib makes constantly, consolidates glibc fastbins
      double c0 = now_ns();
      static void *volatile sink;
      sink = std::malloc(4096);  // volatile: GCC elides an unused malloc/free pair
      std::free(sink);
      consol.push_back(now_ns() - c0);
    }
  }
  auto m2 = mallinfo2();
  {
    std::vector<std::pair<double, size_t>> top;
    for (size_t j = 0; j < spill_t.size(); j++) top.emplace_back(spill_t[j], j);
    std::partial_sort(top.begin(), top.begin() + 8, top.end(), std::greater<std::pair<double, size_t>>());
    std::printf("slowest spills (ns @ node index):");
    for (int j = 0; j < 8; j++) std::printf(" %.0f@%zu", top[j].first, top[j].second);
    std::printf("\n");
  }
  std::sort(spill_t.begin(), spill_t.end());
  std::printf("spill (encode+malloc+verify decode+2 oracles+delete node): p50 %.0f ns p99 %.0f ns max %.0f ns; verify failures %zu\n",
              spill_t[N / 2], spill_t[N * 99 / 100], spill_t[N - 1], verify_fail);
  std::printf("heap after spilling all: %.1f B/node in use (records as malloc chunks; scratch strings included)\n",
              static_cast<double>(m2.uordblks - m0.uordblks) / static_cast<double>(N));
  std::printf("glibc arena after spill: arena %.1f MiB, in use %.1f MiB, free %.1f MiB\n", m2.arena / 1048576.0,
              m2.uordblks / 1048576.0, m2.fordblks / 1048576.0);
  // 3. encode-only and decode-only throughput (warm, sequential)
  {
    auto n = node_from_rec(recs[N / 3]);
    (void)n;
  }
  // 4. restore in random order: decode from the record + construct node + free record (cache-cold: 50+ MiB set)
  std::vector<size_t> order(N);
  for (size_t i = 0; i < N; i++) order[i] = i;
  std::mt19937_64 rng(7);
  std::shuffle(order.begin(), order.end(), rng);
  std::vector<double> rt, consol2;
  rt.reserve(N);
  consol2.reserve(N / 100);
  std::sort(consol.begin(), consol.end());
  std::printf("fastbin consolidation per 150 spilled nodes (malloc(4096), not elided): p50 %.0f ns max %.0f ns\n",
              consol[consol.size() / 2], consol.back());
  for (auto i : order) {
    if (slot[i] == nullptr) continue;
    double t0 = now_ns();
    size_t consumed;
    const char *err;
    auto *p = slot[i];
    size_t avail = 16;  // the length prefix bounds the record; read it first
    {
      mcodec::In in{p, p + 2};
      uint64_t len = in.var();
      avail = static_cast<size_t>(len) + (len < 128 ? 1 : 2);
    }
    auto node = mcodec::decode(p, avail, static_cast<uint32>(i + 1), g_prefixes, &consumed, &err);
    LOG_CHECK(node != nullptr) << err;
    std::free(p);
    slot[i] = nullptr;
    nodes[i] = std::unique_ptr<FileNode>(node.release());
    rt.push_back(now_ns() - t0);
    if (rt.size() % 150 == 0) {
      double c0 = now_ns();
      static void *volatile sink;
      sink = std::malloc(4096);  // volatile: GCC elides an unused malloc/free pair
      std::free(sink);
      consol2.push_back(now_ns() - c0);
    }
  }
  std::sort(consol2.begin(), consol2.end());
  std::printf("fastbin consolidation per 150 restores (malloc(4096), not elided): p50 %.0f ns max %.0f ns\n",
              consol2[consol2.size() / 2], consol2.back());
  {
    std::vector<std::pair<double, size_t>> top;
    for (size_t j = 0; j < rt.size(); j++) top.emplace_back(rt[j], j);
    std::partial_sort(top.begin(), top.begin() + 8, top.end(), std::greater<std::pair<double, size_t>>());
    std::printf("slowest restores (ns @ sequence number):");
    for (int j = 0; j < 8; j++) std::printf(" %.0f@%zu", top[j].first, top[j].second);
    std::printf("\n");
  }
  std::sort(rt.begin(), rt.end());
  double rsum = 0;
  for (auto x : rt) rsum += x;
  std::printf("restore (random order, decode+construct+free record): mean %.0f ns p50 %.0f p90 %.0f p99 %.0f p99.9 %.0f max %.0f ns\n",
              rsum / static_cast<double>(rt.size()), rt[rt.size() / 2], rt[rt.size() * 9 / 10],
              rt[rt.size() * 99 / 100], rt[rt.size() * 999 / 1000], rt.back());
  // 5. encode only, sequential, warm
  {
    double t0 = now_ns();
    size_t bytes = 0;
    for (size_t i = 0; i < N; i++) {
      mcodec::encode(*nodes[i], static_cast<uint32>(i + 1), mcodec::preferred_kind(*nodes[i]), g_prefixes, scratch);
      bytes += scratch.size();
    }
    double t1 = now_ns();
    std::printf("encode only (kind choice + encode, sequential): %.0f ns/rec (%.1f B/rec)\n", (t1 - t0) / static_cast<double>(N),
                static_cast<double>(bytes) / static_cast<double>(N));
    t0 = now_ns();
    for (size_t i = 0; i < N; i++) mcodec::oracle(*nodes[i], oa);
    t1 = now_ns();
    std::printf("oracle only: %.0f ns/node\n", (t1 - t0) / static_cast<double>(N));
  }
}

int main(int argc, char **argv) {
  if (std::getenv("NOKIND5")) mcodec::g_opt.no_kind5 = true;
  if (std::getenv("FORCETL")) mcodec::g_opt.force_tl = true;
  crafted();
  mcodec::g_opt = mcodec::Options();
  if (argc > 1) {
    size_t limit = argc > 2 ? static_cast<size_t>(std::atoll(argv[2])) : 800000;
    population(argv[1], limit, std::getenv("TIMING") != nullptr);
  }
  return 0;
}

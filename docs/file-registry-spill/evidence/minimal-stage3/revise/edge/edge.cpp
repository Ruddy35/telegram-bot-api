// design-tl-minimal: scratch proof of the "record = exact TL dump" cold codec (cold_codec.inc) on real td::FileNode.
//  * the codec sees FileNode privates only (emulating FileManager's friendship): all other TDLib headers are
//    included first with normal access, then FileManager.h alone is opened with #define private public;
//  * an independent per-member oracle (rt.cpp's, with test-only legal private access through explicit template
//    instantiation) cross-checks every verify verdict;
//  * cases: rt.cpp's 22 crafted nodes, typical bot nodes, ineligible nodes, a member-mutation test, and a population
//    built like fm_mem (download 0.30, upload 0.05) for size distribution, heap delta and timings.
#include <malloc.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <functional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "td/actor/actor.h"
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileDbId.h"
#include "td/telegram/files/FileDownloadManager.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileGenerateManager.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLoaderUtils.h"
#include "td/telegram/files/FileLoadManager.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/files/FileSourceId.h"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/files/FileUploadManager.h"
#include "td/telegram/InputMedia.h"
#include "td/telegram/Location.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/net/DcId.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#include "td/telegram/Version.h"
#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/Container.h"
#include "td/utils/Enumerator.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/optional.h"
#include "td/utils/Promise.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"
#include "td/utils/StringBuilder.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"
#include "td/utils/WaitFreeHashMap.h"
#include "td/utils/WaitFreeVector.h"

#define private public
#include "td/telegram/files/FileManager.h"
#undef private

namespace td {
#include "cold_codec.inc"
}  // namespace td

using namespace td;

// ---------------- test-only legal private access (explicit instantiation ignores access checks) ----------------
template <class Tag, typename Tag::type M>
struct Rob {
  friend typename Tag::type get(Tag) {
    return M;
  }
};
#define ROB(NAME, Cls, mem, ...)     \
  struct NAME {                      \
    using type = __VA_ARGS__ Cls::*; \
    friend type get(NAME);           \
  };                                 \
  template struct Rob<NAME, &Cls::mem>;
ROB(R_dc, FullRemoteFileLocation, dc_id_, DcId)
ROB(R_fref, FullRemoteFileLocation, file_reference_, string)
ROB(R_var, FullRemoteFileLocation, variant_,
    Variant<WebRemoteFileLocation, PhotoRemoteFileLocation, CommonRemoteFileLocation>)
ROB(R_ktype, FileEncryptionKey, type_, FileEncryptionKey::Type)
ROB(R_kiv, FileEncryptionKey, key_iv_, string)
ROB(R_src, PhotoSizeSource, variant_,
    Variant<PhotoSizeSource::Legacy, PhotoSizeSource::Thumbnail, PhotoSizeSource::DialogPhotoSmall,
            PhotoSizeSource::DialogPhotoBig, PhotoSizeSource::StickerSetThumbnail, PhotoSizeSource::FullLegacy,
            PhotoSizeSource::DialogPhotoSmallLegacy, PhotoSizeSource::DialogPhotoBigLegacy,
            PhotoSizeSource::StickerSetThumbnailLegacy, PhotoSizeSource::StickerSetThumbnailVersion>)
#define RB(obj, tag) ((obj).*get(tag{}))

// ---------------- independent exact oracle (rt.cpp's, with robbed access instead of #define private public) ------
template <class T>
static string ser(const T &v) {
  return td::serialize(v);
}
static string si(int64 v) {
  return std::to_string(v);
}
static std::vector<std::pair<string, string>> oracle(const FileNode &n) {
  std::vector<std::pair<string, string>> r;
  auto add = [&](const char *name, string v) { r.emplace_back(name, std::move(v)); };
  add("local_", n.local_.type() == LocalFileLocation::Type::Partial
                    ? ser(n.local_) + "|ready" + si(n.local_.partial().ready_size_)
                    : ser(n.local_));
  add("upload_id_", si(static_cast<int64>(n.upload_id_)));
  add("download_offset_", si(n.download_offset_));
  add("private_download_limit_", si(n.private_download_limit_));
  add("local_ready_prefix_size_", si(n.local_ready_prefix_size_));
  add("remote_.partial", n.remote_.partial ? ser(*n.remote_.partial) + "|" + si(n.remote_.partial->ready_size_) : "null");
  add("remote_.full", n.remote_.full ? ser(n.remote_.full.value()) +
                                           (RB(n.remote_.full.value(), R_dc).is_external() ? "|ext" : "|int")
                                     : "none");
  add("remote_.is_full_alive", si(n.remote_.is_full_alive));
  add("remote_.full_source", si(static_cast<int>(n.remote_.full_source)));
  add("download_id_", si(static_cast<int64>(n.download_id_)));
  add("generate_", n.generate_ ? ser(*n.generate_) : "null");
  add("generate_id_", si(static_cast<int64>(n.generate_id_)));
  add("size_", si(n.size_));
  add("expected_size_", si(n.expected_size_));
  add("remote_name_", n.remote_name_);
  add("url_", n.url_);
  add("owner_dialog_id_", si(n.owner_dialog_id_.get()));
  add("encryption_key_", si(static_cast<int>(RB(n.encryption_key_, R_ktype))) + ":" + RB(n.encryption_key_, R_kiv));
  add("pmc_id_", si(static_cast<int64>(n.pmc_id_.get())));
  {
    string s;
    for (auto id : n.file_ids_) s += si(id.get()) + "/" + si(id.get_remote()) + ",";
    add("file_ids_", s);
  }
  add("main_file_id_", si(n.main_file_id_.get()) + "/" + si(n.main_file_id_.get_remote()));
  {
    char buf[8];
    std::memcpy(buf, &n.last_successful_force_reupload_time_, 8);
    add("last_successful_force_reupload_time_", string(buf, 8));
  }
  add("upload_pause_", si(n.upload_pause_.get_file_id().get()) + "/" + si(n.upload_pause_.get_file_id().get_remote()) +
                           "/" + si(n.upload_pause_.get_internal_upload_id()));
  add("upload_priority_", si(n.upload_priority_));
  add("download_priority_", si(n.download_priority_));
  add("generate_priority_", si(n.generate_priority_));
  add("generate_download_priority_", si(n.generate_download_priority_));
  add("generate_upload_priority_", si(n.generate_upload_priority_));
  add("main_file_id_priority_", si(n.main_file_id_priority_));
  add("is_download_offset_dirty_", si(n.is_download_offset_dirty_));
  add("is_download_limit_dirty_", si(n.is_download_limit_dirty_));
  add("get_by_hash_", si(n.get_by_hash_));
  add("can_search_locally_", si(n.can_search_locally_));
  add("need_reload_photo_", si(n.need_reload_photo_));
  add("is_download_started_", si(n.is_download_started_));
  add("generate_was_update_", si(n.generate_was_update_));
  add("need_load_from_pmc_", si(n.need_load_from_pmc_));
  add("pmc_changed_flag_", si(n.pmc_changed_flag_));
  add("info_changed_flag_", si(n.info_changed_flag_));
  add("upload_was_update_file_reference_", si(n.upload_was_update_file_reference_));
  add("download_was_update_file_reference_", si(n.download_was_update_file_reference_));
  add("upload_prefer_small_", si(n.upload_prefer_small_));
  add("ignore_download_limit_", si(n.ignore_download_limit_));
  return r;
}
static string odiff(const FileNode &a, const FileNode &b) {
  auto x = oracle(a), y = oracle(b);
  string d;
  for (size_t i = 0; i < x.size(); i++) {
    if (x[i].second != y[i].second) d += x[i].first + " ";
  }
  return d.empty() ? "equal" : "DIFF " + d;
}

static size_t chunk(size_t n) {  // glibc chunk size of malloc(n)
  return std::max<size_t>(32, (n + 8 + 15) & ~static_cast<size_t>(15));
}

// ---------------- one round trip: eligibility, encode, verify, decode, oracle ----------------
struct Outcome {
  bool eligible = false, verified = false, oracle_equal = false;
  size_t record = 0;  // 4 + TL length
  string why;
};
static Outcome round_trip(const FileNode &n, bool force_encode = false) {
  Outcome o;
  o.eligible = cold_can_spill(n);
  if (!o.eligible && !force_encode) {
    return o;
  }
  char *rec = cold_encode(n);
  o.record = 4 + cold_record_data(rec).size();
  string scratch;
  o.verified = cold_verify(rec, scratch);
  auto back = cold_decode(cold_record_data(rec));
  if (back) {
    o.why = odiff(n, *back);
    o.oracle_equal = o.why == "equal";
    if (o.verified) {
      CHECK(n.get_persistent_file_id() == back->get_persistent_file_id() || !n.remote_.full);
    }
  } else {
    o.why = "decode error";
  }
  std::free(rec);
  return o;
}

// ---------------- node builders ----------------
static td::DcId dc2() {
  return td::DcId::internal(2);
}
static std::unique_ptr<FileNode> mk(LocalFileLocation local, NewRemoteFileLocation remote,
                                    td::unique_ptr<FullGenerateFileLocation> gen, int64 size, int64 expected,
                                    string remote_name, string url, int64 owner, int32 id, int8 prio) {
  return std::make_unique<FileNode>(std::move(local), std::move(remote), std::move(gen), size, expected,
                                    std::move(remote_name), std::move(url), DialogId(owner), FileEncryptionKey(),
                                    FileId(id, 0), prio);
}
static NewRemoteFileLocation rem(FullRemoteFileLocation l, FileLocationSource src = FileLocationSource::FromServer) {
  return NewRemoteFileLocation(RemoteFileLocation(std::move(l)), src);
}
// FullLegacy through TDLib's own parse (no private access): what an old persistent file_id produces
static FullRemoteFileLocation full_legacy_location(int64 id, int64 ah, const string &fref) {
  TlStorerCalcLength calc;
  auto put = [&](auto &s) {
    td::store(static_cast<int32>(FileType::Photo) | (1 << 25), s);
    td::store(static_cast<int32>(2), s);
    td::store(fref, s);
    td::store(id, s);
    td::store(ah, s);
    td::store(PhotoSizeSource::full_legacy(123456, 789, 42), s);
  };
  put(calc);
  string buf(calc.get_length(), '\0');
  TlStorerUnsafe st(MutableSlice(buf).ubegin());
  put(st);
  log_event::WithVersion<TlParser> p(buf);
  p.set_version(static_cast<int32>(Version::Next) - 1);
  FullRemoteFileLocation l;
  td::parse(l, p);
  p.fetch_end();
  CHECK(p.get_error() == nullptr);
  return l;
}

static int g_fail = 0;
static void report(const char *name, const FileNode &n, const char *expect) {
  auto o = round_trip(n);
  string verdict = !o.eligible ? "INELIGIBLE" : o.verified && o.oracle_equal ? "PASS" : o.verified ? "VERIFY-PASSED-BUT-LOSSY" : "VERIFY-REJECTED";
  bool ok = verdict == expect;
  if (!ok) g_fail++;
  std::printf("%-54s | %-10s | rec %4zu B chunk %4zu | %s%s\n", name, verdict.c_str(), o.record,
              o.record ? chunk(o.record) : 0, o.eligible ? o.why.c_str() : "-", ok ? "" : "   <-- UNEXPECTED");
}

// force-encodes an ineligible node to show what eligibility protects against (store UNREACHABLE runs in a child)
static void probe_ineligible(const char *name, const FileNode &n) {
  std::fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    SET_VERBOSITY_LEVEL(VERBOSITY_NAME(FATAL));
    auto o = round_trip(n, true);
    std::printf("    without the eligibility check: %-24s oracle: %s\n",
                o.verified ? "verify PASSES" : "verify rejects", o.why.c_str());
    std::fflush(stdout);
    _exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  if (!WIFEXITED(st)) std::printf("    without the eligibility check: process died with signal %d (%s)\n", WTERMSIG(st), name);
}

// ---------------- population like fm_mem (reference workload) ----------------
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
enum Cat { C_PHOTO, C_THUMB, C_DOC, C_VIDEO, C_AUDIO, C_VOICE, C_ANIM, C_STICKER, C_VNOTE, C_COUNT };
static const char *cat_dir[C_COUNT] = {"photos", "thumbnails", "documents", "videos", "music",
                                       "voice", "animations", "stickers", "video_notes"};
static const FileType cat_type[C_COUNT] = {FileType::Photo,     FileType::Thumbnail, FileType::Document,
                                           FileType::Video,     FileType::Audio,     FileType::VoiceNote,
                                           FileType::Animation, FileType::Sticker,   FileType::VideoNote};
static const double msg_w[C_COUNT] = {0.30, 0, 0.15, 0.12, 0.04, 0.10, 0.06, 0.20, 0.03};
static const double thumb_p[C_COUNT] = {0, 0, 0.30, 1.0, 0.50, 0, 1.0, 0.90, 1.0};

static std::vector<std::unique_ptr<FileNode>> build_population(size_t n_target, double p_download, double p_upload) {
  std::vector<std::unique_ptr<FileNode>> nodes;
  nodes.reserve(n_target + 8);
  Rng rng(20261128);
  struct Dialog {
    int64 id;
    bool channel;
  };
  std::vector<Dialog> dialogs(20000);
  for (auto &dg : dialogs) {
    dg.channel = rng.d() < 0.40;
    dg.id = dg.channel ? -(1000000000000LL + rng.range(1000000000LL, 2500000000LL))
                       : (rng.d() < 0.8 ? rng.range(100000000LL, 8000000000LL) : -rng.range(100000000LL, 999999999LL));
  }
  std::discrete_distribution<int> msg_dist(msg_w, msg_w + C_COUNT);
  string token = PSTRING() << rng.range(1000000000LL, 8999999999LL) << ":AA" << rng.alnum(33);
  string files_dir = "/var/lib/telegram-bot-api/" + token + "/";
  int64 perm_file_id = 0;
  int32 next_id = 1;
  int64 msg_counter = 1;
  auto remote_node = [&](FullRemoteFileLocation loc, DialogId owner, int64 size, string name) {
    auto node = std::make_unique<FileNode>(LocalFileLocation(), rem(std::move(loc)), nullptr, size, 0, std::move(name),
                                           string(), owner, FileEncryptionKey(), FileId(next_id++, 0), static_cast<int8>(1));
    node->need_load_from_pmc_ = true;  // register_remote of a new location (FileManager.cpp:1806)
    nodes.push_back(std::move(node));
    return nodes.back().get();
  };
  while (nodes.size() < n_target) {
    int mc = msg_dist(rng.g);
    auto &dg = dialogs[static_cast<size_t>(std::min<double>(19999.0, std::pow(rng.d(), 3.0) * 20000))];
    DialogId owner(dg.id);
    int64 msg_id = msg_counter++;
    string fref;
    fref.push_back(dg.channel ? '\x02' : '\x01');
    for (int k = 0; k < (dg.channel ? 8 : 4); k++) fref.push_back(static_cast<char>((msg_id >> (8 * (k % 4))) & 255));
    fref += rng.bytes(20);
    int dc_pick = static_cast<int>(rng.d() * 100);
    int dc = dc_pick < 10 ? 1 : dc_pick < 45 ? 2 : dc_pick < 50 ? 3 : dc_pick < 90 ? 4 : 5;
    int64 id = static_cast<int64>((rng.u64() >> 2) | (1ULL << 62));
    int64 access_hash = static_cast<int64>(rng.u64());
    bool uploaded = rng.d() < p_upload;
    bool download = !uploaded && rng.d() < p_download;
    FileNode *main = nullptr;
    if (mc == C_PHOTO) {
      static const int types4[] = {'s', 'm', 'x', 'y'};
      static const int types3[] = {'m', 'x', 'y'};
      static const int types2[] = {'m', 'x'};
      double r = rng.d();
      const int *t = r < 0.6 ? types4 : r < 0.9 ? types3 : types2;
      int cnt = r < 0.6 ? 4 : r < 0.9 ? 3 : 2;
      for (int k = 0; k < cnt; k++) {
        string name = PSTRING() << id << '_' << t[k] << ".jpg";
        int64 sz = (t[k] == 's' ? 1500 : t[k] == 'm' ? 20000 : t[k] == 'x' ? 70000 : 150000) + rng.range(0, 20000);
        main = remote_node(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, t[k]), id, access_hash,
                                                  DcId::internal(dc), fref),
                           owner, sz, std::move(name));
      }
    } else {
      string name;
      int64 sz = static_cast<int64>(std::exp(9.0 + 3.0 * rng.d()) * (mc == C_VIDEO ? 50 : 1));
      auto id_name = [&](const char *ext) { return PSTRING() << static_cast<uint64>(id) << '.' << ext; };
      double r = rng.d();
      switch (mc) {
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
        default:
          name = id_name("mp4");
          break;
      }
      main = remote_node(FullRemoteFileLocation(cat_type[mc], id, access_hash, DcId::internal(dc), fref), owner, sz,
                         std::move(name));
      if (rng.d() < thumb_p[mc]) {
        string tname = PSTRING() << id << '_' << static_cast<int>('m') << (mc == C_STICKER ? ".webp" : ".jpg");
        remote_node(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id, access_hash,
                                           DcId::internal(dc), fref),
                    owner, 5000 + rng.range(0, 10000), std::move(tname));
      }
    }
    if (uploaded) {  // the HTTP temp file's local node was merged into the received remote node
      string tmp = PSTRING() << "/tmp/tdlib-server-tmp" << rng.alnum(6) << '/'
                             << (mc == C_PHOTO ? string("photo.jpg") : rng.alnum(static_cast<size_t>(rng.range(6, 28))) + ".dat");
      main->set_local_location(LocalFileLocation(cat_type[mc], tmp, 1732780800000000000ULL + static_cast<uint64>(msg_id)), -1, -1);
    }
    if (download) {  // getFile: the downloaded local location is merged into the remote node
      static const char *ext[C_COUNT] = {"jpg", "jpg", "pdf", "mp4", "mp3", "oga", "mp4", "webp", "mp4"};
      string path = PSTRING() << files_dir << cat_dir[mc] << "/file_" << perm_file_id++ << '.' << ext[mc];
      main->set_local_location(LocalFileLocation(cat_type[mc], path, 1732780800000000000ULL + static_cast<uint64>(msg_id)), -1, -1);
      main->local_ready_prefix_size_ = main->size_;  // left from the Partial phase (FileManager.cpp:580-583), est.
    }
  }
  return nodes;
}

static size_t heap_used() {
  struct mallinfo2 mi = mallinfo2();
  return mi.uordblks + mi.hblkhd;
}

// ---------------- critic-correctness: extra edge cases on the design-tl-minimal TL codec ----------------
static void run_child(const char *name, const std::function<void()> &f) {
  std::fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) {
    SET_VERBOSITY_LEVEL(VERBOSITY_NAME(FATAL));
    f();
    std::fflush(stdout);
    _exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  if (!WIFEXITED(st)) std::printf("%-54s | CRASH signal %d\n", name, WTERMSIG(st));
}
static double tnow() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int main() {
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  const string ref = string("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d", 29);
  const int64 id = 5000000000000000001LL, ah = -7000000000000000003LL;
  auto doc = [&] { return FullRemoteFileLocation(FileType::Document, id, ah, dc2(), ref); };
  auto photo = [&](int32 t) { return FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, t), id, ah, dc2(), ref); };

  run_child("E01 local+remote('#')+generate+url+3 ids+all optional", [&] {
    auto n = mk(LocalFileLocation(FileType::Photo, "/srv/f/photos/p.jpg", 1700000000999999999ULL), rem(photo('y'), FileLocationSource::FromUser),
                td::make_unique<FullGenerateFileLocation>(FileType::Photo, "https://e.org/x.jpg", "#url#"), 777, 777, "r.jpg", "https://e.org/x.jpg", -100123, 90, 3);
    n->delete_file_reference(ref);
    n->remote_.is_full_alive = false;
    n->file_ids_ = {FileId(91, 0), FileId(90, 0), FileId(92, 0)};
    n->download_offset_ = 1; n->private_download_limit_ = 2; n->local_ready_prefix_size_ = 3;
    n->last_successful_force_reupload_time_ = 5.5;
    report("E01 local+remote('#')+generate+url+3 ids+all optional", *n, "PASS");
  });
  run_child("E02 empty file_ids_", [&] {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 93, 1);
    n->file_ids_.clear();
    report("E02 empty file_ids_", *n, "PASS");
  });
  run_child("E03 thumbnail type 200 (TDLib clamps >=128 to 0)", [&] {
    auto n = mk({}, rem(photo(200)), nullptr, 1, 0, "", "", 0, 94, 1);
    report("E03 thumbnail type 200 (TDLib clamps >=128 to 0)", *n, "VERIFY-REJECTED");
  });
  run_child("E04 dialog photo with DialogId 0", [&] {
    auto n = mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(), 1, false), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 95, 1);
    report("E04 dialog photo with DialogId 0", *n, "VERIFY-REJECTED");
  });
  run_child("E05 generate with FileType::None", [&] {
    auto n = mk({}, {}, td::make_unique<FullGenerateFileLocation>(FileType::None, "", "#x#"), 0, 0, "", "", 0, 96, 0);
    report("E05 generate with FileType::None", *n, "PASS");
  });
  run_child("E06 local Full with FileType::None", [&] {
    auto n = mk(LocalFileLocation(FileType::None, "/x", 1), {}, nullptr, 0, 0, "", "", 0, 97, 0);
    report("E06 local Full with FileType::None", *n, "VERIFY-REJECTED");
  });
  run_child("E07 web location with dc_id_ internal(4)", [&] {
    FullRemoteFileLocation l(FileType::Photo, "https://e.org/w.jpg", ah);
    RB(l, R_dc) = DcId::internal(4);
    auto n = mk({}, rem(l), nullptr, 0, 0, "", "", 0, 98, 1);
    report("E07 web location with dc_id_ internal(4)", *n, "PASS");
  });
  run_child("E07b web location with external dc (oracle sees ext)", [&] {
    FullRemoteFileLocation l(FileType::Photo, "https://e.org/w.jpg", ah);
    RB(l, R_dc) = DcId::external(4);
    auto n = mk({}, rem(l), nullptr, 0, 0, "", "", 0, 98, 1);
    report("E07b web location with external dc (oracle sees ext)", *n, "VERIFY-PASSED-BUT-LOSSY");
  });
  run_child("E08 photo file_type_ PhotoStory, source Photo", [&] {
    auto l = photo('x');
    l.file_type_ = FileType::PhotoStory;
    auto n = mk({}, rem(l), nullptr, 1, 0, "", "", 0, 99, 1);
    report("E08 photo file_type_ PhotoStory, source Photo", *n, "VERIFY-REJECTED");
  });
  run_child("E09 sticker set thumb legacy, local_id < 0", [&] {
    auto n = mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail_legacy(1, 2, 3, -4), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 100, 1);
    report("E09 sticker set thumb legacy, local_id < 0", *n, "VERIFY-REJECTED");
  });
  run_child("E10 non-web remote with DcId::invalid()", [&] {
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::Document, id, ah, DcId::invalid(), ref)), nullptr, 1, 0, "", "", 0, 101, 1);
    report("E10 non-web remote with DcId::invalid()", *n, "PASS");
  });
  run_child("E11 reupload time NaN / -0.0", [&] {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 102, 1);
    n->last_successful_force_reupload_time_ = std::nan("");
    report("E11a reupload time NaN", *n, "PASS");
    n->last_successful_force_reupload_time_ = -0.0;
    report("E11b reupload time -0.0", *n, "PASS");
  });
  run_child("E12 remote with full_source None, alive=false, prio 0", [&] {
    auto n = mk({}, rem(doc(), FileLocationSource::None), nullptr, 1, 0, "", "", 0, 103, 0);
    report("E12 remote with full_source None, prio 0", *n, "PASS");
  });
  run_child("E13 common variant with file_type_ Temp", [&] {
    auto l = doc();
    l.file_type_ = FileType::Temp;
    auto n = mk({}, rem(l), nullptr, 1, 0, "", "", 0, 104, 1);
    report("E13 common variant with file_type_ Temp", *n, "VERIFY-REJECTED");
  });
  run_child("E14 non-web remote with file_type_ None (can_spill)", [&] {
    auto l = doc();
    l.file_type_ = FileType::None;
    auto n = mk({}, rem(l), nullptr, 1, 0, "", "", 0, 105, 1);
    report("E14 non-web remote with file_type_ None (can_spill)", *n, "INELIGIBLE");
  });
  run_child("E15 EncryptedThumbnail photo (secret-chat style, no key)", [&] {
    auto n = mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::EncryptedThumbnail, 't'), id, 0, dc2(), "")), nullptr, 1, 0, "", "", 0, 106, 1);
    report("E15 EncryptedThumbnail photo (no key)", *n, "PASS");
  });
  run_child("E16 'mixed' dc: same main id, remote part 0, FromDatabase", [&] {
    auto n = mk({}, rem(doc(), FileLocationSource::FromDatabase), nullptr, 1, 0, "", "", 0, 107, 1);
    n->need_load_from_pmc_ = true; n->pmc_changed_flag_ = true; n->info_changed_flag_ = true;
    report("E16 FromDatabase + flags", *n, "PASS");
  });
  // D7 dropped (no record cap): cost of one spill (encode + verify) and one restore for big nodes
  for (int ids : {1000, 10000, 100000}) {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 1, 1);
    n->file_ids_.clear();
    for (int i = 0; i < ids; i++) n->file_ids_.push_back(FileId(1 + i, 0));
    string scratch;
    double t0 = tnow();
    char *rec = cold_encode(*n);
    bool ok = cold_verify(rec, scratch);
    double t1 = tnow();
    auto back = cold_decode(cold_record_data(rec));
    double t2 = tnow();
    std::printf("big node %6d file_ids: record %7zu B, encode+verify %8.1f us (ok=%d), restore decode %8.1f us\n", ids,
                cold_record_data(rec).size() + 4, (t1 - t0) * 1e6, ok, (t2 - t1) * 1e6);
    std::free(rec);
  }
  for (size_t len : {4096, 65536, 1 << 20}) {
    auto n = mk({}, {}, td::make_unique<FullGenerateFileLocation>(FileType::Document, string(len, 'u'), "#url#"), 0, 0, "", string(len, 'u'), 0, 1, 0);
    string scratch;
    double t0 = tnow();
    char *rec = cold_encode(*n);
    bool ok = cold_verify(rec, scratch);
    double t1 = tnow();
    std::printf("big url %7zu B: record %8zu B, encode+verify %8.1f us (ok=%d)\n", len, cold_record_data(rec).size() + 4, (t1 - t0) * 1e6, ok);
    std::free(rec);
  }
  std::printf("unexpected: %d\n", g_fail);
}

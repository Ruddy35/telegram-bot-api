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

int main(int argc, char **argv) {
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  size_t pop_n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 700056;
  std::printf("sizeof(FileNode)=%zu\n\n", sizeof(FileNode));

  const string ref = string("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d", 29);
  const int64 id = 5000000000000000001LL, ah = -7000000000000000003LL;
  auto doc = [&] { return FullRemoteFileLocation(FileType::Document, id, ah, dc2(), ref); };

  std::printf("== rt.cpp's 22 crafted nodes ==\n");
  std::printf("%-54s | %-10s | %-25s | oracle\n", "case", "verdict", "record");
  report("L01 document FromServer (defaults)", *mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 10, 1), "PASS");
  report("L02 photo Thumbnail 'x' (Photo)", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), id, ah, dc2(), ref)), nullptr, 50000, 0, std::to_string(id) + "_120.jpg", "", 777, 11, 1), "PASS");
  report("L03 document thumbnail 'm' (Thumbnail)", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id, ah, dc2(), ref)), nullptr, 3000, 0, "", "", 777, 12, 1), "PASS");
  report("L04 DialogPhotoSmall", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(static_cast<int64>(12345678)), 99, false), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 13, 1), "PASS");
  report("L05 DialogPhotoBig", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(static_cast<int64>(-1001234567890LL)), 98, true), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 14, 1), "PASS");
  report("L06 FullLegacy (old file_id; via TDLib parse)", *mk({}, rem(full_legacy_location(id, ah, ref)), nullptr, 0, 0, "", "", 0, 15, 1), "PASS");
  report("L07 DialogPhotoSmallLegacy", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::dialog_photo_legacy(DialogId(static_cast<int64>(555)), 1, false, 123456, 789), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 16, 1), "PASS");
  report("L08 DialogPhotoBigLegacy", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::dialog_photo_legacy(DialogId(static_cast<int64>(555)), 1, true, 123456, 789), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 17, 1), "PASS");
  report("L09 StickerSetThumbnailLegacy", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail_legacy(77, 88, 123456, 789), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 18, 1), "PASS");
  report("L10 StickerSetThumbnailVersion", *mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail(77, 88, 5), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 19, 1), "PASS");
  report("L11 web file", *mk({}, rem(FullRemoteFileLocation(FileType::Photo, "https://example.org/a.jpg", ah)), nullptr, 0, 0, "", "", 0, 20, 1), "PASS");
  report("L12 local Full only (--local upload)", *mk(LocalFileLocation(FileType::Document, "/srv/up/report.pdf", 1700000000123456789ULL), {}, nullptr, 4096, 0, "", "", 0, 21, 0), "PASS");
  report("L13 generate #url# + url_", *mk({}, {}, td::make_unique<FullGenerateFileLocation>(FileType::Photo, "https://example.org/b.jpg", "#url#"), 0, 0, "", "https://example.org/b.jpg", 0, 22, 0), "PASS");
  report("L14 remote + local Full (downloaded)", *mk(LocalFileLocation(FileType::Document, "/var/lib/telegram-bot-api/123:abc/documents/file_7.pdf", 1700000000000000000ULL), rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 23, 1), "PASS");
  auto n15 = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 24, 1);
  n15->delete_file_reference(ref);
  n15->pmc_changed_flag_ = false;
  report("L15 deleted file reference ('#')", *n15, "PASS");
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 30, 1);
    n->file_ids_ = {FileId(31, 0), FileId(30, 0), FileId(32, 0)};
    report("L16 merged, main_file_id not first", *n, "PASS");
  }
  report("L17 expected_size_ == size_ != 0", *mk({}, rem(doc()), nullptr, 12345, 12345, "doc.pdf", "", 0, 33, 1), "PASS");
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 34, 1);
    n->can_search_locally_ = false;
    report("L18 can_search_locally_ = false", *n, "PASS");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 35, 1);
    n->last_successful_force_reupload_time_ = 123.5;
    report("L19 last_successful_force_reupload_time_", *n, "PASS");
  }
  {
    auto n = mk({}, {}, td::make_unique<FullGenerateFileLocation>(FileType::Photo, "/tmp/x.png", "#file_id#7"), 0, 0, "", "", 0, 36, 0);
    n->pmc_changed_flag_ = true;
    report("L20 generate-only, pmc_changed_flag_ stuck", *n, "PASS");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 37, 1);
    n->need_load_from_pmc_ = true;
    report("L21 typical bot node (need_load_from_pmc_)", *n, "PASS");
  }
  {
    auto n = mk(LocalFileLocation(FileType::Document, "/var/lib/telegram-bot-api/123:abc/documents/file_8.pdf", 1700000000000000000ULL), rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 38, 1);
    n->download_offset_ = 100;
    n->private_download_limit_ = 200;
    n->local_ready_prefix_size_ = 300;
    n->is_download_offset_dirty_ = true;
    report("L22 download offset/limit/prefix left after getFile", *n, "PASS");
  }
  {
    auto p15 = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 24, 1);
    p15->delete_file_reference(ref);
    char *rec = cold_encode(*p15);
    auto back = cold_decode(cold_record_data(rec));
    std::printf("L15 persistent file_id equal after round trip: %s\n",
                p15->get_persistent_file_id() == back->get_persistent_file_id() ? "yes" : "NO");
    std::free(rec);
  }

  std::printf("\n== typical bot nodes ==\n");
  {
    auto n = mk({}, rem(doc(), FileLocationSource::FromUser), nullptr, 12345, 0, "doc.pdf", "", 0, 40, 1);
    n->need_load_from_pmc_ = true;
    report("T01 document via getRemoteFile (FromUser)", *n, "PASS");
  }
  {
    string fref25 = ref.substr(0, 25);
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::Sticker, id, ah, DcId::internal(4), fref25)), nullptr, 23456, 0, "sticker.webp", "", 123456789, 41, 1);
    n->need_load_from_pmc_ = true;
    report("T02 sticker FromServer, private chat (25-B fref)", *n, "PASS");
  }
  {
    auto n = mk({}, rem(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'y'), id, ah, DcId::internal(4), ref)), nullptr, 150000, 0, std::to_string(id) + "_121.jpg", "", -1001234567890LL, 42, 1);
    n->need_load_from_pmc_ = true;
    report("T03 photo size 'y' in a channel (29-B fref)", *n, "PASS");
  }
  {
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::Video, id, ah, DcId::internal(4), ref)), nullptr, 12345678, 0, "video_2026-11-28_12-34-56.mp4", "", -1001234567890LL, 43, 1);
    n->set_local_location(LocalFileLocation(FileType::Video, "/var/lib/telegram-bot-api/123456:AAxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx/videos/file_123.mp4", 1732780800000000000ULL), -1, -1);
    n->local_ready_prefix_size_ = 12345678;
    report("T04 downloaded video (getFile), flags set", *n, "PASS");
  }
  {
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::Document, id, ah, DcId::internal(2), "")), nullptr, 99999, 0, "report.pdf", "", 777, 44, 1);
    n->set_local_location(LocalFileLocation(FileType::Document, "/tmp/tdlib-server-tmpAbCdEf/report.pdf", 1732780800000000000ULL), -1, -1);
    report("T05 uploaded by the bot (temp local + remote)", *n, "PASS");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", 0, 50, 1);
    n->file_ids_ = {FileId(50, 0), FileId(51, 0), FileId(52, 0), FileId(53, 0)};
    report("T06 merged node with 4 file ids", *n, "PASS");
  }
  {
    auto n = mk({}, {}, td::make_unique<FullGenerateFileLocation>(FileType::Photo, "https://cdn.example.org/abcdefghijklmnop.jpg", "#url#"), 0, 0, "", "https://cdn.example.org/abcdefghijklmnop.jpg", 777, 60, 0);
    n->need_load_from_pmc_ = true;
    report("T07 sent by URL, not merged (generate #url#)", *n, "PASS");
  }
  {
    auto l = doc();
    auto n = mk({}, rem(l), nullptr, 12345, 0, "doc.pdf", "", 0, 61, 1);
    n->delete_file_reference(ref);  // "#"
    n->remote_.is_full_alive = false;
    n->last_successful_force_reupload_time_ = 1732780800.25;
    n->upload_prefer_small_ = true;
    report("T08 '#' + not alive + reupload time (after re-upload)", *n, "PASS");
  }
  {
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::Photo, "https://example.org/a.jpg", ah)), nullptr, 0, 0, "", "", 0, 62, 1);
    n->delete_file_reference(Slice());  // a web location can hold "#" too (FileLocation.h delete_file_reference)
    report("T09 web location with '#'", *n, "PASS");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 12345, 0, "doc.pdf", "", std::numeric_limits<int64>::min(), 63, -5);
    n->remote_.full_source = FileLocationSource::FromBinlog;
    report("T10 extreme owner id, odd priority and source", *n, "PASS");
  }

  std::printf("\n== ineligible nodes (cold_can_spill == false) ==\n");
  auto with_source = [&](PhotoSizeSource::Thumbnail placeholder, auto set) {
    FullRemoteFileLocation l(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id, ah, dc2(), ref);
    set(RB(RB(l, R_var).template get<PhotoRemoteFileLocation>().source_, R_src));
    return mk({}, rem(std::move(l)), nullptr, 3000, 0, "", "", 0, 70, 1);
  };
  {
    auto n = with_source({}, [](auto &v) { v = PhotoSizeSource::Legacy(42); });
    report("I01 photo source Legacy (no public path builds it)", *n, "INELIGIBLE");
    probe_ineligible("I01", *n);
  }
  {
    auto n = with_source({}, [](auto &v) { v = PhotoSizeSource::StickerSetThumbnail(77, 88); });
    report("I02 photo source StickerSetThumbnail", *n, "INELIGIBLE");
    probe_ineligible("I02", *n);
  }
  {
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::Document, id, ah, DcId::external(2), ref)), nullptr, 1, 0, "", "", 0, 71, 1);
    report("I03 external dc (DcId::external)", *n, "INELIGIBLE");
    probe_ineligible("I03", *n);
  }
  {
    PartialLocalFileLocation partial{FileType::Document, 512 * 1024, "/var/lib/x/temp/f.part", "", string("\x0f", 1), 0};
    auto n = mk(LocalFileLocation(partial), rem(doc()), nullptr, 4 << 20, 0, "doc.pdf", "", 0, 72, 1);
    report("I04 partial local (interrupted download)", *n, "INELIGIBLE");
    probe_ineligible("I04", *n);
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 73, 1);
    n->remote_.partial = td::make_unique<PartialRemoteFileLocation>(PartialRemoteFileLocation{1, 10, 512 * 1024, 3, 0, 1536 * 1024});
    report("I05 partial remote (upload in progress)", *n, "INELIGIBLE");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 74, 1);
    n->upload_id_ = 5;
    report("I06 upload query id", *n, "INELIGIBLE");
  }
  {
    auto n = mk({}, rem(FullRemoteFileLocation(FileType::SecureEncrypted, id, ah, dc2(), "")), nullptr, 1, 0, "", "", 0, 75, 1);
    n->encryption_key_ = FileEncryptionKey::create_secure_key();
    report("I07 encryption key (passport)", *n, "INELIGIBLE");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 76, 1);
    n->upload_pause_ = FileUploadId(FileId(76, 0), 9);
    report("I08 upload_pause_", *n, "INELIGIBLE");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 77, 1);
    n->download_priority_ = 1;
    report("I09 download priority", *n, "INELIGIBLE");
  }
  {
    auto n = mk({}, rem(doc()), nullptr, 1, 0, "", "", 0, 78, 1);
    n->file_ids_.push_back(FileId(79, 3));
    report("I10 FileId with a remote part (users only)", *n, "INELIGIBLE");
    probe_ineligible("I10", *n);
  }

  // ---- mutation test: every stored member must change the dump; every default-only member must block the spill
  std::printf("\n== mutation test on L22-like node ==\n");
  {
    auto base = [&] {
      auto n = mk(LocalFileLocation(FileType::Document, "/a/b.pdf", 17ULL), rem(doc()), td::make_unique<FullGenerateFileLocation>(FileType::Document, "/x", "#c#"), 12345, 0, "doc.pdf", "u", 5, 80, 1);
      return n;
    };
    auto dump = [](const FileNode &n) {
      TlStorerCalcLength c;
      cold_store(n, c);
      string s(c.get_length(), '\0');
      TlStorerUnsafe st(MutableSlice(s).ubegin());
      cold_store(n, st);
      return s;
    };
    auto b = base();
    string d0 = dump(*b);
    int stored_ok = 0, stored_n = 0, zero_ok = 0, zero_n = 0;
    std::vector<std::pair<const char *, std::function<void(FileNode &)>>> stored = {
        {"local_ path", [](FileNode &n) { n.local_ = LocalFileLocation(FileType::Document, "/a/c.pdf", 17ULL); }},
        {"local_ mtime", [](FileNode &n) { n.local_ = LocalFileLocation(FileType::Document, "/a/b.pdf", 18ULL); }},
        {"local_ type", [](FileNode &n) { n.local_ = LocalFileLocation(FileType::Video, "/a/b.pdf", 17ULL); }},
        {"local_ -> empty", [](FileNode &n) { n.local_ = LocalFileLocation(); }},
        {"download_offset_", [](FileNode &n) { n.download_offset_ = 1; }},
        {"private_download_limit_", [](FileNode &n) { n.private_download_limit_ = 1; }},
        {"local_ready_prefix_size_", [](FileNode &n) { n.local_ready_prefix_size_ = 1; }},
        {"remote access_hash", [&](FileNode &n) { n.remote_.full = FullRemoteFileLocation(FileType::Document, id, ah + 1, dc2(), ref); }},
        {"remote id", [&](FileNode &n) { n.remote_.full = FullRemoteFileLocation(FileType::Document, id + 1, ah, dc2(), ref); }},
        {"remote dc", [&](FileNode &n) { n.remote_.full = FullRemoteFileLocation(FileType::Document, id, ah, DcId::internal(3), ref); }},
        {"remote fref", [&](FileNode &n) { n.remote_.full = FullRemoteFileLocation(FileType::Document, id, ah, dc2(), ref + "x"); }},
        {"remote fref '#'", [&](FileNode &n) { n.delete_file_reference(ref); }},
        {"remote type", [&](FileNode &n) { n.remote_.full = FullRemoteFileLocation(FileType::Audio, id, ah, dc2(), ref); }},
        {"remote_.is_full_alive", [](FileNode &n) { n.remote_.is_full_alive = false; }},
        {"remote_.full_source", [](FileNode &n) { n.remote_.full_source = FileLocationSource::FromUser; }},
        {"generate_ conversion", [](FileNode &n) { n.generate_ = td::make_unique<FullGenerateFileLocation>(FileType::Document, "/x", "#d#"); }},
        {"generate_ -> null", [](FileNode &n) { n.generate_ = nullptr; }},
        {"size_", [](FileNode &n) { n.size_++; }},
        {"expected_size_", [](FileNode &n) { n.expected_size_ = 12345; }},
        {"remote_name_", [](FileNode &n) { n.remote_name_ = "doc2.pdf"; }},
        {"url_", [](FileNode &n) { n.url_ = ""; }},
        {"owner_dialog_id_", [](FileNode &n) { n.owner_dialog_id_ = DialogId(static_cast<int64>(6)); }},
        {"file_ids_ order", [](FileNode &n) { n.file_ids_ = {FileId(81, 0), FileId(80, 0)}; }},
        {"file_ids_ extra", [](FileNode &n) { n.file_ids_.push_back(FileId(81, 0)); }},
        {"main_file_id_", [](FileNode &n) { n.main_file_id_ = FileId(81, 0); }},
        {"last_successful_force_reupload_time_", [](FileNode &n) { n.last_successful_force_reupload_time_ = 1.0; }},
        {"main_file_id_priority_", [](FileNode &n) { n.main_file_id_priority_ = 2; }},
        {"is_download_offset_dirty_", [](FileNode &n) { n.is_download_offset_dirty_ = true; }},
        {"is_download_limit_dirty_", [](FileNode &n) { n.is_download_limit_dirty_ = true; }},
        {"get_by_hash_", [](FileNode &n) { n.get_by_hash_ = true; }},
        {"can_search_locally_", [](FileNode &n) { n.can_search_locally_ = false; }},
        {"need_reload_photo_", [](FileNode &n) { n.need_reload_photo_ = true; }},
        {"need_load_from_pmc_", [](FileNode &n) { n.need_load_from_pmc_ = true; }},
        {"pmc_changed_flag_", [](FileNode &n) { n.pmc_changed_flag_ = true; }},
        {"info_changed_flag_", [](FileNode &n) { n.info_changed_flag_ = true; }},
        {"upload_prefer_small_", [](FileNode &n) { n.upload_prefer_small_ = true; }},
        {"ignore_download_limit_", [](FileNode &n) { n.ignore_download_limit_ = true; }},
    };
    for (auto &m : stored) {
      auto n = base();
      m.second(*n);
      stored_n++;
      bool changed = dump(*n) != d0;
      auto o = round_trip(*n);
      bool ok = changed && o.eligible && o.verified && o.oracle_equal;
      stored_ok += ok;
      if (!ok) std::printf("  stored member %-40s changed=%d eligible=%d verified=%d oracle=%s\n", m.first, changed, o.eligible, o.verified, o.why.c_str());
    }
    std::vector<std::pair<const char *, std::function<void(FileNode &)>>> zero = {
        {"upload_id_", [](FileNode &n) { n.upload_id_ = 1; }},
        {"download_id_", [](FileNode &n) { n.download_id_ = 1; }},
        {"generate_id_", [](FileNode &n) { n.generate_id_ = 1; }},
        {"remote_.partial", [](FileNode &n) { n.remote_.partial = td::make_unique<PartialRemoteFileLocation>(PartialRemoteFileLocation{1, 1, 1, 0, 0, 0}); }},
        {"encryption_key_ (secret)", [](FileNode &n) { n.encryption_key_ = FileEncryptionKey::create(); }},
        {"encryption_key_ type only", [](FileNode &n) { RB(n.encryption_key_, R_ktype) = FileEncryptionKey::Type::Secure; }},
        {"pmc_id_", [](FileNode &n) { n.pmc_id_ = FileDbId(static_cast<uint64>(1)); }},
        {"upload_pause_ internal id only", [](FileNode &n) { n.upload_pause_ = FileUploadId(FileId(), 1); }},
        {"upload_priority_", [](FileNode &n) { n.upload_priority_ = 1; }},
        {"download_priority_", [](FileNode &n) { n.download_priority_ = 1; }},
        {"generate_priority_", [](FileNode &n) { n.generate_priority_ = 1; }},
        {"generate_download_priority_", [](FileNode &n) { n.generate_download_priority_ = 1; }},
        {"generate_upload_priority_", [](FileNode &n) { n.generate_upload_priority_ = 1; }},
        {"is_download_started_", [](FileNode &n) { n.is_download_started_ = true; }},
        {"generate_was_update_", [](FileNode &n) { n.generate_was_update_ = true; }},
        {"upload_was_update_file_reference_", [](FileNode &n) { n.upload_was_update_file_reference_ = true; }},
        {"download_was_update_file_reference_", [](FileNode &n) { n.download_was_update_file_reference_ = true; }},
        {"main_file_id_ remote part", [](FileNode &n) { n.main_file_id_ = FileId(80, 1); }},
        {"local_ partial", [](FileNode &n) { n.local_ = LocalFileLocation(PartialLocalFileLocation{FileType::Document, 1024, "/p", "", "", 0}); }},
        {"remote dc external", [&](FileNode &n) { RB(n.remote_.full.value(), R_dc) = DcId::external(2); }},
    };
    for (auto &m : zero) {
      auto n = base();
      m.second(*n);
      zero_n++;
      bool blocked = !cold_can_spill(*n);
      zero_ok += blocked;
      if (!blocked) std::printf("  default-only member %-40s NOT blocked\n", m.first);
    }
    std::printf("stored members: %d/%d change the dump and round-trip; default-only members: %d/%d block the spill\n",
                stored_ok, stored_n, zero_ok, zero_n);
    if (stored_ok != stored_n || zero_ok != zero_n) g_fail++;
  }

  // ---- decoder robustness: truncations and single-byte flips of a valid record never crash
  {
    auto n = mk(LocalFileLocation(FileType::Document, "/a/b.pdf", 17ULL), rem(full_legacy_location(id, ah, ref)), nullptr, 5, 0, "x", "", 5, 90, 1);
    char *rec = cold_encode(*n);
    auto data = cold_record_data(rec);
    size_t decoded = 0, rejected = 0, verify_pass_on_changed = 0, trunc_decoded = 0;
    string scratch;
    for (size_t len = 0; len < data.size(); len++) {
      auto r = cold_decode(Slice(data.data(), len));
      (r ? trunc_decoded : rejected)++;
    }
    for (size_t i = 0; i < data.size(); i++) {
      for (int bit = 0; bit < 8; bit++) {
        string m = data.str();
        m[i] = static_cast<char>(m[i] ^ (1 << bit));
        auto r = cold_decode(m);
        if (!r) {
          rejected++;
          continue;
        }
        decoded++;
        // a flipped record that still decodes must dump to its own bytes or be rejected by verify
        string rec2(4 + m.size(), '\0');
        uint32 l = static_cast<uint32>(m.size());
        std::memcpy(&rec2[0], &l, 4);
        std::memcpy(&rec2[4], m.data(), m.size());
        verify_pass_on_changed += cold_verify(rec2.data(), scratch);
      }
    }
    std::printf("\n== decoder robustness on a %zu-B record: %zu truncations (%zu decoded), %zu single-bit flips (%zu decoded, "
                "%zu of them re-dump to their own bytes = exact dumps of a different node); %zu rejected; 0 crashes ==\n",
                data.size(), data.size(), trunc_decoded, data.size() * 8, decoded, verify_pass_on_changed, rejected);
    std::free(rec);
  }

  std::printf("\ncrafted/typical/ineligible/mutation: %s (%d unexpected)\n", g_fail ? "FAIL" : "all as expected", g_fail);

  // ---------------- population ----------------
  if (pop_n == 0) return g_fail ? 1 : 0;
  std::printf("\n== population like fm_mem --download=0.30 --upload=0.05, %zu nodes ==\n", pop_n);
  malloc_trim(0);
  size_t h0 = heap_used();
  auto nodes = build_population(pop_n, 0.30, 0.05);
  size_t h1 = heap_used();
  size_t hot_bytes = 0;
  for (auto &n : nodes) {
    hot_bytes += malloc_usable_size(n.get()) + 8;
    auto s = [&](const string &x) { return x.capacity() > 15 ? malloc_usable_size(const_cast<char *>(x.data())) + 8 : 0; };
    hot_bytes += s(n->remote_name_) + s(n->url_);
    if (n->remote_.full) {
      auto fr = n->remote_.full.value().get_file_reference();
      hot_bytes += fr.size() > 15 ? malloc_usable_size(const_cast<char *>(fr.data())) + 8 : 0;
    }
    if (n->local_.type() == LocalFileLocation::Type::Full) hot_bytes += s(n->local_.full().path_);
    hot_bytes += malloc_usable_size(const_cast<FileId *>(n->file_ids_.data())) + 8;
  }
  std::printf("built: heap delta %.1f MiB (%.1f B/node); analytic node+owned heap %.1f B/node\n", (h1 - h0) / 1048576.0,
              double(h1 - h0) / nodes.size(), double(hot_bytes) / nodes.size());

  // eligibility, sizes, verify, oracle cross-check (untimed pass)
  std::vector<char *> recs(nodes.size(), nullptr);
  std::map<size_t, size_t> rec_hist, chunk_hist;
  size_t eligible = 0, verified = 0, oracle_ok = 0, rec_sum = 0, chunk_sum = 0;
  string scratch;
  for (size_t i = 0; i < nodes.size(); i++) {
    if (!cold_can_spill(*nodes[i])) continue;
    eligible++;
    recs[i] = cold_encode(*nodes[i]);
    size_t len = 4 + cold_record_data(recs[i]).size();
    rec_sum += len;
    chunk_sum += chunk(len);
    rec_hist[len / 16 * 16]++;
    chunk_hist[chunk(len)]++;
    if (cold_verify(recs[i], scratch)) verified++;
    if (i % 7 == 0) {  // oracle on a 1/7 sample (it is slow)
      auto back = cold_decode(cold_record_data(recs[i]));
      oracle_ok += back && odiff(*nodes[i], *back) == "equal";
    }
  }
  size_t sampled = (nodes.size() + 6) / 7;
  std::printf("eligible %zu/%zu, verified %zu/%zu, oracle equal on sample %zu/%zu\n", eligible, nodes.size(), verified,
              eligible, oracle_ok, sampled);
  std::printf("record (4-B length + TL): avg %.1f B; glibc chunk avg %.1f B\n", double(rec_sum) / eligible,
              double(chunk_sum) / eligible);
  std::printf("record size histogram (16-B buckets):");
  for (auto &kv : rec_hist) std::printf(" %zu-%zu:%zu", kv.first, kv.first + 15, kv.second);
  std::printf("\nchunk size histogram:");
  for (auto &kv : chunk_hist) std::printf(" %zu:%zu", kv.first, kv.second);
  std::printf("\n");

  // timings (bench lock + taskset by the caller)
  using clk = std::chrono::steady_clock;
  auto ns_per = [](clk::time_point a, clk::time_point b, size_t n) {
    return std::chrono::duration<double, std::nano>(b - a).count() / double(n);
  };
  for (auto *r : recs) std::free(r);
  auto t0 = clk::now();
  for (size_t i = 0; i < nodes.size(); i++) recs[i] = cold_encode(*nodes[i]);
  auto t1 = clk::now();
  size_t v = 0;
  for (size_t i = 0; i < nodes.size(); i++) v += cold_verify(recs[i], scratch);
  auto t2 = clk::now();
  size_t e = 0;
  for (size_t i = 0; i < nodes.size(); i++) e += cold_can_spill(*nodes[i]);
  auto t3 = clk::now();
  std::printf("timing (sequential, warm): eligibility %.0f ns/node, encode (calc+malloc+store) %.0f ns/node, "
              "verify (decode+construct+re-dump+compare) %.0f ns/node [%zu ok, %zu eligible]\n",
              ns_per(t2, t3, nodes.size()), ns_per(t0, t1, nodes.size()), ns_per(t1, t2, nodes.size()), v, e);

  // spill: free hot nodes, keep records; measure the heap
  malloc_trim(0);
  size_t hs0 = heap_used();
  for (auto &n : nodes) n.reset();
  size_t hs1 = heap_used();
  std::printf("heap: hot registry part %.1f MiB -> records %.1f MiB after freeing the nodes (%.1f B per cold node incl. "
              "malloc overhead; saved %.1f B/node)\n",
              (hs0 - h0) / 1048576.0, (hs1 - h0) / 1048576.0, double(hs1 - h0) / nodes.size(),
              double(hs0 - hs1) / nodes.size());

  // restore = decode + construct + free(record); random order with cold caches is closer to production
  std::vector<uint32> order(nodes.size());
  for (size_t i = 0; i < order.size(); i++) order[i] = static_cast<uint32>(i);
  std::shuffle(order.begin(), order.end(), std::mt19937(7));
  std::vector<double> lat;
  lat.reserve(order.size());
  auto t4 = clk::now();
  for (auto i : order) {
    auto a = clk::now();
    auto node = cold_decode(cold_record_data(recs[i]));
    std::free(recs[i]);
    recs[i] = nullptr;
    nodes[i].reset(node.release());
    lat.push_back(std::chrono::duration<double, std::nano>(clk::now() - a).count());
  }
  auto t5 = clk::now();
  std::sort(lat.begin(), lat.end());
  auto q = [&](double p) { return lat[static_cast<size_t>(p * double(lat.size() - 1))]; };
  std::printf("restore (decode+construct+free record), shuffled order: mean %.0f ns, p50 %.0f, p99 %.0f, p99.9 %.0f, max %.0f ns\n",
              ns_per(t4, t5, order.size()), q(0.5), q(0.99), q(0.999), lat.back());
  size_t hr = heap_used();
  std::printf("heap after restoring all: %.1f MiB (built %.1f MiB)\n", (hr - h0) / 1048576.0, (h1 - h0) / 1048576.0);
  return g_fail ? 1 : 0;
}

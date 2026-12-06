// Stage-3 spec check (label core-stage3): round trip of real td::FileNode objects through
//  (a) the feasibility prototype's TL record (spill_proto.inc store_node/parse_node, copied verbatim), and
//  (b) the compression label's C2 codec (compact.h) via the obvious FileNode <-> Rec mapping,
// compared with an exact per-member oracle (serialized forms, never operator==, defect D1).
// Also prints the FileNode layout (sizeof, offsets) of the src-pr3 baseline.
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "compact.h"

#include <sstream>
#include <functional>
#include <unordered_map>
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
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"

#define private public
#include "td/telegram/files/FileManager.h"
#undef private

using td::FileNode;
using td::int32;
using td::int64;
using td::string;

// ---------------- exact oracle: one named byte string per member ----------------
template <class T>
static string ser(const T &v) {
  return td::serialize(v);
}
static string ser_i(int64 v) {
  return std::to_string(v);
}
static string remote_full_exact(const td::FullRemoteFileLocation &l) {
  // td::serialize drops DcId::is_external_ only; add it explicitly
  return ser(l) + (l.dc_id_.is_external() ? "|ext" : "|int");
}
static std::vector<std::pair<string, string>> oracle(const FileNode &n) {
  std::vector<std::pair<string, string>> r;
  auto add = [&](const char *name, string v) { r.emplace_back(name, std::move(v)); };
  add("local_", ser(n.local_));
  add("upload_id_", ser_i(static_cast<int64>(n.upload_id_)));
  add("download_offset_", ser_i(n.download_offset_));
  add("private_download_limit_", ser_i(n.private_download_limit_));
  add("local_ready_prefix_size_", ser_i(n.local_ready_prefix_size_));
  add("remote_.partial", n.remote_.partial ? ser(*n.remote_.partial) : "null");
  add("remote_.full", n.remote_.full ? remote_full_exact(n.remote_.full.value()) : "none");
  add("remote_.is_full_alive", ser_i(n.remote_.is_full_alive));
  add("remote_.full_source", ser_i(static_cast<int>(n.remote_.full_source)));
  add("download_id_", ser_i(static_cast<int64>(n.download_id_)));
  add("generate_", n.generate_ ? ser(*n.generate_) : "null");
  add("generate_id_", ser_i(static_cast<int64>(n.generate_id_)));
  add("size_", ser_i(n.size_));
  add("expected_size_", ser_i(n.expected_size_));
  add("remote_name_", n.remote_name_);
  add("url_", n.url_);
  add("owner_dialog_id_", ser_i(n.owner_dialog_id_.get()));
  add("encryption_key_", ser_i(static_cast<int>(n.encryption_key_.type_)) + ":" + n.encryption_key_.key_iv_);
  add("pmc_id_", ser_i(static_cast<int64>(n.pmc_id_.get())));
  {
    string s;
    for (auto id : n.file_ids_) s += ser_i(id.get()) + "/" + ser_i(id.get_remote()) + ",";
    add("file_ids_(ordered)", s);
  }
  add("main_file_id_", ser_i(n.main_file_id_.get()) + "/" + ser_i(n.main_file_id_.get_remote()));
  {
    char buf[64];
    std::memcpy(buf, &n.last_successful_force_reupload_time_, 8);
    add("last_successful_force_reupload_time_", string(buf, 8));
  }
  add("upload_pause_", ser_i(n.upload_pause_.get_file_id().get()) + "/" +
                           ser_i(n.upload_pause_.get_internal_upload_id()));
  add("upload_priority_", ser_i(n.upload_priority_));
  add("download_priority_", ser_i(n.download_priority_));
  add("generate_priority_", ser_i(n.generate_priority_));
  add("generate_download_priority_", ser_i(n.generate_download_priority_));
  add("generate_upload_priority_", ser_i(n.generate_upload_priority_));
  add("main_file_id_priority_", ser_i(n.main_file_id_priority_));
  add("is_download_offset_dirty_", ser_i(n.is_download_offset_dirty_));
  add("is_download_limit_dirty_", ser_i(n.is_download_limit_dirty_));
  add("get_by_hash_", ser_i(n.get_by_hash_));
  add("can_search_locally_", ser_i(n.can_search_locally_));
  add("need_reload_photo_", ser_i(n.need_reload_photo_));
  add("is_download_started_", ser_i(n.is_download_started_));
  add("generate_was_update_", ser_i(n.generate_was_update_));
  add("need_load_from_pmc_", ser_i(n.need_load_from_pmc_));
  add("pmc_changed_flag_", ser_i(n.pmc_changed_flag_));
  add("info_changed_flag_", ser_i(n.info_changed_flag_));
  add("upload_was_update_file_reference_", ser_i(n.upload_was_update_file_reference_));
  add("download_was_update_file_reference_", ser_i(n.download_was_update_file_reference_));
  add("upload_prefer_small_", ser_i(n.upload_prefer_small_));
  add("ignore_download_limit_", ser_i(n.ignore_download_limit_));
  return r;
}
static string diff(const FileNode &a, const FileNode &b) {
  auto x = oracle(a), y = oracle(b);
  string d;
  for (size_t i = 0; i < x.size(); i++) {
    if (x[i].second != y[i].second) d += x[i].first + " ";
  }
  return d.empty() ? "OK" : "DIFF: " + d;
}

// ---------------- (a) prototype TL record, copied from spill/feasibility/proto/spill_proto.inc ----------------
namespace td {
namespace spill_proto {
#include "proto_record.inc"
}  // namespace spill_proto
}  // namespace td

static std::unique_ptr<FileNode> proto_roundtrip(const FileNode &n) {
  td::TlStorerCalcLength calc;
  td::spill_proto::store_node(n, calc);
  string buf(calc.get_length(), '\0');
  td::TlStorerUnsafe storer(td::MutableSlice(buf).ubegin());
  td::spill_proto::store_node(n, storer);
  td::log_event::WithVersion<td::TlParser> parser(buf);
  parser.set_version(static_cast<int32>(td::Version::Next) - 1);
  auto node = td::spill_proto::parse_node(parser);
  parser.fetch_end();
  if (parser.get_error() != nullptr) {
    std::printf("  proto parse error %s\n", parser.get_error());
    return nullptr;
  }
  return std::unique_ptr<FileNode>(node.release());
}

// ---------------- (b) C2 via the obvious mapping ----------------
// returns false if the node has a remote kind that Rec cannot express at all
static bool to_rec(const FileNode &n, Rec &r, string &why) {
  r = Rec();
  r.file_id = static_cast<uint32_t>(n.main_file_id_.get());
  for (auto id : n.file_ids_) {
    if (id != n.main_file_id_) r.extra_ids.push_back(static_cast<uint32_t>(id.get()));
  }
  r.main_prio = n.main_file_id_priority_;
  r.full_source = static_cast<uint8_t>(n.remote_.full_source);
  r.is_full_alive = n.remote_.is_full_alive;
  if (n.remote_.full) {
    const auto &l = n.remote_.full.value();
    r.file_type = static_cast<int32_t>(l.file_type_);
    r.dc_id = l.dc_id_.get_value();
    r.file_reference = l.file_reference_;
    if (l.is_web()) {
      r.remote_kind = RK_Web;
      r.web_url = l.web().url_;
      r.access_hash = l.web().access_hash_;
    } else if (l.is_photo()) {
      const auto &p = l.photo();
      r.id = p.id_;
      r.access_hash = p.access_hash_;
      switch (p.source_.get_type("rt")) {
        case td::PhotoSizeSource::Type::Thumbnail:
          r.remote_kind = RK_PhotoThumb;
          r.thumb_type = p.source_.thumbnail().thumbnail_type.type;
          break;
        case td::PhotoSizeSource::Type::DialogPhotoSmall:
        case td::PhotoSizeSource::Type::DialogPhotoBig:
          r.remote_kind = p.source_.get_type("rt") == td::PhotoSizeSource::Type::DialogPhotoBig ? RK_DialogBig
                                                                                                : RK_DialogSmall;
          r.src_dialog_id = p.source_.dialog_photo().dialog_id.get();
          r.src_dialog_access_hash = p.source_.dialog_photo().dialog_access_hash;
          break;
        default:
          why = "PhotoSizeSource type " + std::to_string(static_cast<int>(p.source_.get_type("rt"))) +
                " has no Rec representation";
          return false;
      }
    } else {
      r.remote_kind = RK_Common;
      r.id = l.common().id_;
      r.access_hash = l.common().access_hash_;
    }
  } else {
    r.remote_kind = RK_None;
    r.file_type = static_cast<int32_t>(n.get_type());
  }
  if (n.local_.type() == td::LocalFileLocation::Type::Full) {
    r.local_kind = 1;
    r.local_file_type = static_cast<int32_t>(n.local_.full().file_type_);
    r.local_path = n.local_.full().path_;
    r.mtime_nsec = n.local_.full().mtime_nsec_;
    if (r.remote_kind == RK_None) r.file_type = r.local_file_type;
  } else if (n.local_.type() == td::LocalFileLocation::Type::Partial) {
    why = "partial local";
    return false;
  }
  if (n.generate_) {
    r.has_generate = true;
    r.gen_file_type = static_cast<int32_t>(n.generate_->file_type_);
    r.gen_original_path = n.generate_->original_path_;
    r.gen_conversion = n.generate_->conversion_;
  }
  r.owner_dialog_id = n.owner_dialog_id_.get();
  r.size = n.size_;
  r.expected_size = n.expected_size_;
  r.remote_name = n.remote_name_;
  r.url = n.url_;
  return true;
}

static std::unique_ptr<FileNode> from_rec(const Rec &r) {
  td::NewRemoteFileLocation remote;
  auto dc = td::DcId::from_value(r.dc_id);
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
  } else {
    remote.full_source = static_cast<td::FileLocationSource>(r.full_source);
  }
  remote.is_full_alive = r.is_full_alive;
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
                                         r.main_prio);
  for (auto x : r.extra_ids) node->file_ids_.push_back(td::FileId(static_cast<int32>(x), 0));
  return node;
}

static std::unique_ptr<FileNode> c2_roundtrip(const FileNode &n, string &why) {
  Rec r;
  if (!to_rec(n, r, why)) return nullptr;
  Ctx c{"/var/lib/telegram-bot-api/123:abc/", "/var/lib/telegram-bot-api/temp/"};
  string blob;
  Rec prev;  // C2 block mode: a previous record with nothing in common, so no same-as-previous reference is used
  prev.file_id = 1;
  prev.remote_kind = RK_None;
  encode(r, c, &prev, blob);
  Rec back;
  decode(reinterpret_cast<const uint8_t *>(blob.data()), c, &prev, true, back);
  if (!rec_equal(r, back)) why += "(rec_equal false) ";
  return from_rec(back);
}

#include <chrono>
#include "bench_verify.inc"
// ---------------- test nodes ----------------
static td::DcId dc2() {
  return td::DcId::internal(2);
}
static std::unique_ptr<FileNode> mk(td::LocalFileLocation local, td::NewRemoteFileLocation remote,
                                    td::unique_ptr<td::FullGenerateFileLocation> gen, int64 size, int64 expected,
                                    string remote_name, string url, int64 owner, int32 id, int8_t prio) {
  return std::make_unique<FileNode>(std::move(local), std::move(remote), std::move(gen), size, expected,
                                    std::move(remote_name), std::move(url), td::DialogId(owner), td::FileEncryptionKey(),
                                    td::FileId(id, 0), prio);
}
static td::NewRemoteFileLocation rem(td::FullRemoteFileLocation l) {
  return td::NewRemoteFileLocation(td::RemoteFileLocation(std::move(l)), td::FileLocationSource::FromServer);
}

int main() {
  std::printf("sizeof(FileNode)=%zu alignof=%zu\n", sizeof(FileNode), alignof(FileNode));
#define OFF(m) std::printf("  offsetof %-40s %4zu size %3zu\n", #m, offsetof(FileNode, m), sizeof(FileNode::m))
  OFF(local_); OFF(upload_id_); OFF(download_offset_); OFF(private_download_limit_); OFF(local_ready_prefix_size_);
  OFF(remote_); OFF(download_id_); OFF(generate_); OFF(generate_id_); OFF(size_); OFF(expected_size_);
  OFF(remote_name_); OFF(url_); OFF(owner_dialog_id_); OFF(encryption_key_); OFF(pmc_id_); OFF(file_ids_);
  OFF(main_file_id_); OFF(last_successful_force_reupload_time_); OFF(upload_pause_); OFF(upload_priority_);
  OFF(download_priority_); OFF(generate_priority_); OFF(generate_download_priority_); OFF(generate_upload_priority_);
  OFF(main_file_id_priority_); OFF(is_download_offset_dirty_); OFF(is_download_limit_dirty_); OFF(get_by_hash_);
  OFF(can_search_locally_); OFF(need_reload_photo_); OFF(is_download_started_); OFF(generate_was_update_);
  OFF(need_load_from_pmc_); OFF(pmc_changed_flag_); OFF(info_changed_flag_); OFF(upload_was_update_file_reference_);
  OFF(download_was_update_file_reference_); OFF(upload_prefer_small_); OFF(ignore_download_limit_);
  std::printf("FileType::Size=%d None=%d\n", static_cast<int>(td::FileType::Size), static_cast<int>(td::FileType::None));

  const string ref = string("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d", 29);
  const int64 id = 5000000000000000001LL, ah = -7000000000000000003LL;
  std::vector<std::pair<string, std::unique_ptr<FileNode>>> cases;
  auto doc = [&] { return td::FullRemoteFileLocation(td::FileType::Document, id, ah, dc2(), ref); };
  cases.emplace_back("L01 document FromServer (defaults)", mk({}, rem(doc()), nullptr, 12345, 0, string("doc.pdf"), "", 0, 10, 1));
  cases.emplace_back("L02 photo Thumbnail 'x' (Photo)", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::thumbnail(td::FileType::Photo, 'x'), id, ah, dc2(), ref)), nullptr, 50000, 0, std::to_string(id) + "_120.jpg", "", 777, 11, 1));
  cases.emplace_back("L03 document thumbnail 'm' (Thumbnail)", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::thumbnail(td::FileType::Thumbnail, 'm'), id, ah, dc2(), ref)), nullptr, 3000, 0, "", "", 777, 12, 1));
  cases.emplace_back("L04 DialogPhotoSmall", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::dialog_photo(td::DialogId(static_cast<int64>(12345678)), 99, false), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 13, 1));
  cases.emplace_back("L05 DialogPhotoBig", mk({}, rem(td::FullRemoteFileLocation(td::PhotoSizeSource::dialog_photo(td::DialogId(static_cast<int64>(-1001234567890LL)), 98, true), id, ah, dc2(), "")), nullptr, 0, 0, "", "", 0, 14, 1));
  {
    td::FullRemoteFileLocation l(td::PhotoSizeSource::thumbnail(td::FileType::Photo, 'x'), id, ah, dc2(), ref);
    l.photo().source_ = td::PhotoSizeSource::full_legacy(123456, 789, 42);
    cases.emplace_back("L06 FullLegacy (old file_id)", mk({}, rem(l), nullptr, 0, 0, "", "", 0, 15, 1));
  }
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
    n->file_ids_ = {td::FileId(31, 0), td::FileId(30, 0), td::FileId(32, 0)};  // after merge(31 <- 30) + 32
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
    n->need_load_from_pmc_ = true;  // what register_remote does for every new non-merged node (FileManager.cpp:1806)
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

  std::printf("\n%-52s | %-40s | %s\n", "case", "prototype TL record", "C2 codec (compact.h)");
  for (auto &c : cases) {
    auto p = proto_roundtrip(*c.second);
    string why;
    auto q = c2_roundtrip(*c.second, why);
    std::printf("%-52s | %-40s | %s%s\n", c.first.c_str(), p ? diff(*c.second, *p).c_str() : "parse error",
                q ? diff(*c.second, *q).c_str() : "UNREPRESENTABLE: ", q ? (why.empty() ? "" : (" " + why).c_str()) : why.c_str());
  }

  // persistent file_id of L15 before/after the prototype round trip
  auto &n15 = cases[14].second;
  auto p15 = proto_roundtrip(*n15);
  std::printf("\nL15 persistent file_id equal after TL round trip: %s\n",
              n15->get_persistent_file_id() == p15->get_persistent_file_id() ? "yes" : "NO");
  if (std::getenv("BENCH")) { bench(*cases[20].second); bench(*cases[13].second); }
  return 0;
}

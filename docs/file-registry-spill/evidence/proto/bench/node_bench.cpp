// Measures heap cost of FileNode / index entries / FileIdInfo in TDLib bc9c263 and the size and CPU cost of a
// spill record that captures the restorable state of a FileNode (round trip checked field by field).
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <set>
#include <atomic>
#include <utility>
#include <cstdio>
#include <cstddef>
#include <chrono>
#include <malloc.h>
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
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/PhotoSizeSource.hpp"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#include "td/telegram/Version.h"
#include "td/telegram/logevent/LogEvent.h"
#include "td/actor/actor.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_storers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/Random.h"
#include "td/utils/WaitFreeVector.h"
#define private public
#define protected public
#include "td/telegram/files/FileManager.h"
#undef private
#undef protected

using namespace td;

static size_t heap_used() {
  struct mallinfo2 mi = mallinfo2();
  return mi.uordblks + mi.hblkhd;
}

// ---- spill record: every field of FileNode that is state, not a transfer in progress ----
struct NodeRecord {
  template <class StorerT>
  static void store(const FileNode &n, StorerT &storer) {
    using td::store;
    bool has_remote_full = static_cast<bool>(n.remote_.full);
    bool has_remote_partial = n.remote_.partial != nullptr;
    bool has_generate = n.generate_ != nullptr;
    bool has_size = n.size_ != 0;
    bool has_expected_size = n.expected_size_ != 0;
    bool has_remote_name = !n.remote_name_.empty();
    bool has_url = !n.url_.empty();
    bool has_owner = n.owner_dialog_id_.is_valid();
    bool has_key = !n.encryption_key_.empty();
    bool is_key_secure = n.encryption_key_.is_secure();
    bool has_pmc = n.pmc_id_.is_valid();
    bool has_more_file_ids = n.file_ids_.size() > 1;
    bool has_force_reupload_time = n.last_successful_force_reupload_time_ > 0;
    bool has_download_settings = n.download_offset_ != 0 || n.private_download_limit_ != 0 || n.ignore_download_limit_;
    BEGIN_STORE_FLAGS();
    STORE_FLAG(has_remote_full);
    STORE_FLAG(has_remote_partial);
    STORE_FLAG(has_generate);
    STORE_FLAG(has_size);
    STORE_FLAG(has_expected_size);
    STORE_FLAG(has_remote_name);
    STORE_FLAG(has_url);
    STORE_FLAG(has_owner);
    STORE_FLAG(has_key);
    STORE_FLAG(is_key_secure);
    STORE_FLAG(has_pmc);
    STORE_FLAG(has_more_file_ids);
    STORE_FLAG(has_force_reupload_time);
    STORE_FLAG(has_download_settings);
    STORE_FLAG(n.remote_.is_full_alive);
    STORE_FLAG(n.get_by_hash_);
    STORE_FLAG(n.can_search_locally_);
    STORE_FLAG(n.need_reload_photo_);
    STORE_FLAG(n.need_load_from_pmc_);
    STORE_FLAG(n.upload_prefer_small_);
    END_STORE_FLAGS();
    store(n.local_, storer);
    if (has_remote_full) {
      store(n.remote_.full.value(), storer);
      store(static_cast<int32>(n.remote_.full_source), storer);
    }
    if (has_remote_partial) {
      store(*n.remote_.partial, storer);
    }
    if (has_generate) {
      store(*n.generate_, storer);
    }
    if (has_size) {
      store(n.size_, storer);
    }
    if (has_expected_size) {
      store(n.expected_size_, storer);
    }
    if (has_remote_name) {
      store(n.remote_name_, storer);
    }
    if (has_url) {
      store(n.url_, storer);
    }
    if (has_owner) {
      store(n.owner_dialog_id_, storer);
    }
    if (has_key) {
      store(n.encryption_key_, storer);
    }
    if (has_pmc) {
      store(n.pmc_id_.get(), storer);
    }
    store(n.main_file_id_.get(), storer);
    store(static_cast<int32>(n.main_file_id_priority_), storer);
    if (has_more_file_ids) {
      store(narrow_cast<int32>(n.file_ids_.size()), storer);
      for (auto id : n.file_ids_) {
        store(id.get(), storer);
        store(id.get_remote(), storer);
      }
    }
    if (has_force_reupload_time) {
      store(n.last_successful_force_reupload_time_, storer);
    }
    if (has_download_settings) {
      store(n.download_offset_, storer);
      store(n.private_download_limit_, storer);
    }
  }

  template <class ParserT>
  static unique_ptr<FileNode> parse(ParserT &parser) {
    using td::parse;
    bool has_remote_full, has_remote_partial, has_generate, has_size, has_expected_size, has_remote_name, has_url,
        has_owner, has_key, is_key_secure, has_pmc, has_more_file_ids, has_force_reupload_time, has_download_settings,
        is_full_alive, get_by_hash, can_search_locally, need_reload_photo, need_load_from_pmc, upload_prefer_small;
    BEGIN_PARSE_FLAGS();
    PARSE_FLAG(has_remote_full);
    PARSE_FLAG(has_remote_partial);
    PARSE_FLAG(has_generate);
    PARSE_FLAG(has_size);
    PARSE_FLAG(has_expected_size);
    PARSE_FLAG(has_remote_name);
    PARSE_FLAG(has_url);
    PARSE_FLAG(has_owner);
    PARSE_FLAG(has_key);
    PARSE_FLAG(is_key_secure);
    PARSE_FLAG(has_pmc);
    PARSE_FLAG(has_more_file_ids);
    PARSE_FLAG(has_force_reupload_time);
    PARSE_FLAG(has_download_settings);
    PARSE_FLAG(is_full_alive);
    PARSE_FLAG(get_by_hash);
    PARSE_FLAG(can_search_locally);
    PARSE_FLAG(need_reload_photo);
    PARSE_FLAG(need_load_from_pmc);
    PARSE_FLAG(upload_prefer_small);
    END_PARSE_FLAGS();
    LocalFileLocation local;
    parse(local, parser);
    NewRemoteFileLocation remote;
    if (has_remote_full) {
      FullRemoteFileLocation full;
      parse(full, parser);
      int32 source;
      parse(source, parser);
      remote.full = std::move(full);
      remote.full_source = static_cast<FileLocationSource>(source);
    }
    remote.is_full_alive = is_full_alive;
    if (has_remote_partial) {
      remote.partial = td::make_unique<PartialRemoteFileLocation>();
      parse(*remote.partial, parser);
    }
    unique_ptr<FullGenerateFileLocation> generate;
    if (has_generate) {
      generate = td::make_unique<FullGenerateFileLocation>();
      parse(*generate, parser);
    }
    int64 size = 0, expected_size = 0;
    if (has_size) parse(size, parser);
    if (has_expected_size) parse(expected_size, parser);
    string remote_name, url;
    if (has_remote_name) parse(remote_name, parser);
    if (has_url) parse(url, parser);
    DialogId owner;
    if (has_owner) parse(owner, parser);
    FileEncryptionKey key;
    if (has_key) key.parse(is_key_secure ? FileEncryptionKey::Type::Secure : FileEncryptionKey::Type::Secret, parser);
    uint64 pmc = 0;
    if (has_pmc) parse(pmc, parser);
    int32 main_id, prio;
    parse(main_id, parser);
    parse(prio, parser);
    auto node = td::make_unique<FileNode>(std::move(local), std::move(remote), std::move(generate), size, expected_size,
                                      std::move(remote_name), std::move(url), owner, std::move(key),
                                      FileId(main_id, 0), static_cast<int8>(prio));
    node->pmc_id_ = FileDbId(pmc);
    if (has_more_file_ids) {
      int32 cnt;
      parse(cnt, parser);
      node->file_ids_.clear();
      for (int32 i = 0; i < cnt; i++) {
        int32 id, rid;
        parse(id, parser);
        parse(rid, parser);
        node->file_ids_.push_back(FileId(id, rid));
      }
    }
    if (has_force_reupload_time) parse(node->last_successful_force_reupload_time_, parser);
    if (has_download_settings) {
      parse(node->download_offset_, parser);
      parse(node->private_download_limit_, parser);
    }
    node->get_by_hash_ = get_by_hash;
    node->can_search_locally_ = can_search_locally;
    node->need_reload_photo_ = need_reload_photo;
    node->need_load_from_pmc_ = need_load_from_pmc;
    node->upload_prefer_small_ = upload_prefer_small;
    return node;
  }
};

static string rand_bytes(size_t n) {
  string s(n, '\0');
  for (auto &c : s) c = static_cast<char>(Random::fast(0, 255));
  return s;
}
static string rand_name(size_t n) {
  string s(n, 'a');
  for (auto &c : s) c = static_cast<char>('a' + Random::fast(0, 25));
  return s + ".mp4";
}

enum class Profile { Photo, DocumentLongName, Sticker, DownloadedDocument };

static unique_ptr<FileNode> make_node(Profile p, int32 id, size_t ref_len, size_t name_len) {
  NewRemoteFileLocation remote;
  string remote_name;
  LocalFileLocation local;
  auto dc = DcId::internal(Random::fast(1, 5));
  auto ref = rand_bytes(ref_len);
  int64 rid = Random::fast_uint64(), ah = Random::fast_uint64();
  switch (p) {
    case Profile::Photo:
      remote = NewRemoteFileLocation(
          RemoteFileLocation(FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), rid, ah, dc, ref)),
          FileLocationSource::FromServer);
      break;
    case Profile::DocumentLongName:
      remote = NewRemoteFileLocation(RemoteFileLocation(FullRemoteFileLocation(FileType::Video, rid, ah, dc, ref)),
                                     FileLocationSource::FromServer);
      remote_name = rand_name(name_len);
      break;
    case Profile::Sticker:
      remote = NewRemoteFileLocation(RemoteFileLocation(FullRemoteFileLocation(FileType::Sticker, rid, ah, dc, ref)),
                                     FileLocationSource::FromServer);
      break;
    case Profile::DownloadedDocument:
      remote = NewRemoteFileLocation(RemoteFileLocation(FullRemoteFileLocation(FileType::Document, rid, ah, dc, ref)),
                                     FileLocationSource::FromServer);
      remote_name = rand_name(name_len);
      local = LocalFileLocation(FullLocalFileLocation(
          FileType::Document, "/var/lib/telegram-bot-api/123456789:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/documents/" + remote_name,
          Random::fast_uint64()));
      break;
  }
  return td::make_unique<FileNode>(std::move(local), std::move(remote), nullptr, Random::fast(1000, 1 << 26), 0,
                               std::move(remote_name), string(), DialogId(static_cast<int64>(Random::fast(1, 1 << 30))),
                               FileEncryptionKey(), FileId(id, 0), static_cast<int8>(1));
}

static bool same(const FileNode &a, const FileNode &b) {
  if (!(a.local_ == b.local_)) return false;
  if (static_cast<bool>(a.remote_.full) != static_cast<bool>(b.remote_.full)) return false;
  if (a.remote_.full) {
    const auto &x = a.remote_.full.value();
    const auto &y = b.remote_.full.value();
    if (!(x == y) || x.get_file_reference() != y.get_file_reference() || x.get_access_hash() != y.get_access_hash()) return false;
  }
  return a.remote_.full_source == b.remote_.full_source && a.remote_.is_full_alive == b.remote_.is_full_alive &&
         a.size_ == b.size_ && a.expected_size_ == b.expected_size_ && a.remote_name_ == b.remote_name_ &&
         a.url_ == b.url_ && a.owner_dialog_id_ == b.owner_dialog_id_ && a.main_file_id_ == b.main_file_id_ &&
         a.file_ids_ == b.file_ids_ && a.main_file_id_priority_ == b.main_file_id_priority_ &&
         a.local_ready_prefix_size_ == b.local_ready_prefix_size_ && a.get_persistent_file_id() == b.get_persistent_file_id() &&
         a.get_unique_file_id() == b.get_unique_file_id();
}

int main(int argc, char **argv) {
  const int N = argc > 1 ? atoi(argv[1]) : 200000;
  const size_t ref_len = argc > 2 ? atoi(argv[2]) : 25;
  const size_t name_len = argc > 3 ? atoi(argv[3]) : 24;
  std::printf("N=%d file_reference_len=%zu remote_name_len=%zu(+4)\n", N, ref_len, name_len);
  const char *names[] = {"photo thumbnail", "video, long name", "sticker", "downloaded document"};
  for (int pi = 0; pi < 4; pi++) {
    auto p = static_cast<Profile>(pi);
    // 1. FileNode heap
    vector<unique_ptr<FileNode>> nodes;
    nodes.reserve(N);
    size_t h0 = heap_used();
    for (int i = 0; i < N; i++) nodes.push_back(make_node(p, i + 1, ref_len, name_len));
    size_t h1 = heap_used();
    double node_bytes = double(h1 - h0) / N;
    // 2. remote index entry (std::map with a full copy of FullRemoteFileLocation as key)
    std::map<FullRemoteFileLocation, FileId> remote_index;
    size_t h2 = heap_used();
    for (int i = 0; i < N; i++) remote_index.emplace(nodes[i]->remote_.full.value(), FileId(i + 1, 0));
    size_t h3 = heap_used();
    double index_bytes = double(h3 - h2) / N;
    double local_index_bytes = 0;
    if (p == Profile::DownloadedDocument) {
      std::map<FullLocalFileLocation, FileId> local_index;
      size_t h4 = heap_used();
      for (int i = 0; i < N; i++) local_index.emplace(nodes[i]->local_.full(), FileId(i + 1, 0));
      local_index_bytes = double(heap_used() - h4) / N;
    }
    // 3. serialize
    vector<string> records(N);
    auto t0 = std::chrono::steady_clock::now();
    size_t total = 0;
    for (int i = 0; i < N; i++) {
      TlStorerCalcLength calc;
      NodeRecord::store(*nodes[i], calc);
      string buf(calc.get_length(), '\0');
      TlStorerUnsafe st(MutableSlice(buf).ubegin());
      NodeRecord::store(*nodes[i], st);
      total += buf.size();
      records[i] = std::move(buf);
    }
    auto t1 = std::chrono::steady_clock::now();
    // 4. parse + rebuild + verify
    int bad = 0;
    for (int i = 0; i < N; i++) {
      log_event::WithVersion<TlParser> parser(records[i]);
      parser.set_version(static_cast<int32>(Version::Next) - 1);
      auto restored = NodeRecord::parse(parser);
      parser.fetch_end();
      if (parser.get_error() != nullptr || !same(*restored, *nodes[i])) bad++;
    }
    auto t2 = std::chrono::steady_clock::now();
    double ser_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / N;
    double par_us = std::chrono::duration<double, std::micro>(t2 - t1).count() / N;
    std::printf("%-20s FileNode heap %6.1f B | remote map entry %6.1f B | local map entry %6.1f B | record %5.1f B | store %.3f us | parse+rebuild+verify %.3f us | mismatches %d\n",
                names[pi], node_bytes, index_bytes, local_index_bytes, double(total) / N, ser_us, par_us, bad);
  }
  // 5. FileIdInfo as allocated by FileManager::next_file_id (FileManager.cpp:4764)
  {
    WaitFreeVector<unique_ptr<FileManager::FileIdInfo>> v;
    size_t h0 = heap_used();
    for (int i = 0; i < N; i++) v.push_back(td::make_unique<FileManager::FileIdInfo>());
    std::printf("FileIdInfo via WaitFreeVector<unique_ptr<FileIdInfo>>: %.1f B per FileId\n", double(heap_used() - h0) / N);
    WaitFreeVector<unique_ptr<FileNode>> slots;
    h0 = heap_used();
    for (int i = 0; i < N; i++) slots.emplace_back(nullptr);
    std::printf("file_nodes_ slot (WaitFreeVector<unique_ptr<FileNode>>): %.1f B per node id\n", double(heap_used() - h0) / N);
  }
  return 0;
}

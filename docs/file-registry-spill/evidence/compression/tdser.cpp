// Serializes synthetic records with TDLib's own FileData::store (td/telegram/files/FileData.hpp) plus a small
// FileNode tail (file_ids_, main_file_id_priority_, remote_.full_source/is_full_alive) that FileData lacks.
// Verifies the round trip with FileData::parse and measures TDLib serialize/parse cost per record.
// usage: tdser <fields.bin> <out_tl_rel.bin> <out_tl_abs.bin>
#include "rec.h"

#include "td/telegram/files/FileData.h"
#include "td/telegram/files/FileData.hpp"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileLocation.hpp"
#include "td/telegram/logevent/LogEvent.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/net/DcId.h"
#include "td/telegram/DialogId.h"

#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"

#include <algorithm>
#include <chrono>

using Clock = std::chrono::steady_clock;

struct NodeTail {
  int32_t full_source, is_full_alive, prio;
  std::vector<int32_t> ids;
  template <class StorerT>
  void store(StorerT &storer) const {
    td::store(full_source | (is_full_alive << 8) | (prio << 16), storer);
    td::store(ids, storer);
  }
  template <class ParserT>
  void parse(ParserT &parser) {
    int32_t x;
    td::parse(x, parser);
    full_source = x & 0xff; is_full_alive = (x >> 8) & 0xff; prio = (x >> 16) & 0xff;
    td::parse(ids, parser);
  }
};

struct SpillRecord {  // what would be written for one FileNode
  td::FileData data;
  NodeTail tail;
  template <class StorerT>
  void store(StorerT &storer) const {
    data.store(storer);
    tail.store(storer);
  }
  template <class ParserT>
  void parse(ParserT &parser) {
    data.parse(parser, false);
    tail.parse(parser);
  }
};

static std::string files_prefix(const std::string &path) {  // "/var/lib/telegram-bot-api/<token>/"
  auto pos = path.find('/', strlen("/var/lib/telegram-bot-api/"));
  return path.substr(0, pos + 1);
}

static void build(const Rec &r, bool relative, SpillRecord &s) {
  using namespace td;
  FileData &d = s.data;
  if (r.owner_dialog_id != 0) d.owner_dialog_id_ = DialogId(r.owner_dialog_id);
  d.pmc_id_ = 0;  // no file database in the Bot API server
  switch (r.remote_kind) {
    case RK_Common:
      d.remote_ = RemoteFileLocation(FullRemoteFileLocation(static_cast<FileType>(r.file_type), r.id, r.access_hash,
                                                            DcId::internal(r.dc_id), r.file_reference));
      break;
    case RK_PhotoThumb:
      d.remote_ = RemoteFileLocation(
          FullRemoteFileLocation(PhotoSizeSource::thumbnail(static_cast<FileType>(r.file_type), r.thumb_type), r.id,
                                 r.access_hash, DcId::internal(r.dc_id), r.file_reference));
      break;
    case RK_DialogSmall:
    case RK_DialogBig:
      d.remote_ = RemoteFileLocation(FullRemoteFileLocation(
          PhotoSizeSource::dialog_photo(DialogId(r.src_dialog_id), r.src_dialog_access_hash, r.remote_kind == RK_DialogBig),
          r.id, r.access_hash, DcId::internal(r.dc_id), r.file_reference));
      break;
    case RK_Web:
      d.remote_ = RemoteFileLocation(FullRemoteFileLocation(static_cast<FileType>(r.file_type), r.web_url, r.access_hash));
      break;
    default:
      break;
  }
  if (r.local_kind == 1) {
    std::string path = r.local_path;
    if (relative) {
      auto pre = files_prefix(path);
      if (path.compare(0, pre.size(), pre) == 0 && pre.find("/temp/") == std::string::npos) {
        path = path.substr(pre.size());  // like prepare_path_for_pmc (FileManager.cpp:1265)
      }
    }
    d.local_ = LocalFileLocation(static_cast<FileType>(r.local_file_type), path, r.mtime_nsec);
  }
  if (r.has_generate) {
    d.generate_ = td::make_unique<FullGenerateFileLocation>(static_cast<FileType>(r.gen_file_type), r.gen_original_path,
                                                        r.gen_conversion);
  }
  d.size_ = r.size;
  d.expected_size_ = r.expected_size;
  d.remote_name_ = r.remote_name;
  d.url_ = r.url;
  s.tail.full_source = r.full_source;
  s.tail.is_full_alive = r.is_full_alive;
  s.tail.prio = r.main_prio;
  s.tail.ids.push_back((int32_t)r.file_id);
  for (auto x : r.extra_ids) s.tail.ids.push_back((int32_t)x);
}

static double pct(std::vector<double> &v, double q) {
  std::sort(v.begin(), v.end());
  return v[(size_t)(q * (double)(v.size() - 1))];
}

int main(int argc, char **argv) {
  if (argc < 4) { fprintf(stderr, "usage\n"); return 1; }
  auto recs = load_recs(argv[1]);
  for (int variant = 0; variant < 2; variant++) {
    bool relative = variant == 0;
    std::vector<std::string> blobs;
    blobs.reserve(recs.size());
    std::vector<SpillRecord> objs(recs.size());
    for (size_t i = 0; i < recs.size(); i++) build(recs[i], relative, objs[i]);
    auto t0 = Clock::now();
    for (size_t i = 0; i < recs.size(); i++) blobs.push_back(td::serialize(objs[i]));
    auto t1 = Clock::now();
    size_t total = 0;
    for (auto &b : blobs) total += b.size();
    double ser_ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / (double)recs.size();
    // verify: parse each record back and re-serialize; must be byte-identical
    size_t bad = 0;
    for (size_t i = 0; i < blobs.size(); i++) {
      SpillRecord s;
      td::log_event::WithVersion<td::TlParser> parser(blobs[i]);
      parser.set_version(static_cast<td::int32>(td::Version::Initial));
      s.parse(parser);
      parser.fetch_end();
      if (parser.get_status().is_error() || td::serialize(s) != blobs[i]) bad++;
    }
    // parse latency of one random record (as a restore would do), cold-ish: random order
    std::mt19937_64 g(7);
    std::vector<double> lat;
    lat.reserve(200000);
    for (int k = 0; k < 200000; k++) {
      size_t i = g() % blobs.size();
      auto a = Clock::now();
      SpillRecord s;
      td::log_event::WithVersion<td::TlParser> parser(blobs[i]);
      parser.set_version(static_cast<td::int32>(td::Version::Initial));
      s.parse(parser);
      parser.fetch_end();
      auto b = Clock::now();
      if (s.tail.ids.empty()) bad++;
      lat.push_back(std::chrono::duration<double, std::nano>(b - a).count());
    }
    double mean = 0;
    for (auto x : lat) mean += x;
    mean /= (double)lat.size();
    printf("%s paths: records %zu, total %zu bytes, %.1f B/record, serialize %.0f ns/record, verify failures %zu, "
           "parse(FileData+tail, incl. dtor) p50 %.0f ns p99 %.0f ns mean %.0f ns\n",
           relative ? "relative" : "absolute", blobs.size(), total, (double)total / (double)blobs.size(), ser_ns, bad,
           pct(lat, 0.5), pct(lat, 0.99), mean);
    save_blobs(relative ? argv[2] : argv[3], blobs);
    if (relative) {
      // print a hex dump of a few records for the report
      for (size_t i : {size_t(0), size_t(1), size_t(5)}) {
        printf("record %zu (%zu bytes):", i, blobs[i].size());
        for (unsigned char c : blobs[i]) printf(" %02x", c);
        printf("\n");
      }
    }
  }
  return 0;
}

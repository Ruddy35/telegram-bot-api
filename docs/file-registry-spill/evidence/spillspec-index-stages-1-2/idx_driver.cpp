// Drives one offline TDLib instance (authorized by restart-test-fake-auth) through the public API so that
// FileManager::register_remote / register_local / do_register_generate run, new and repeated (merges).
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <set>
#include <atomic>
#include <deque>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <malloc.h>
#include <sys/stat.h>
#include "td/utils/SliceBuilder.h"
#include "td/telegram/DialogId.h"
#include "td/telegram/files/FileDbId.h"
#include "td/telegram/files/FileDownloadManager.h"
#include "td/telegram/files/FileEncryptionKey.h"
#include "td/telegram/files/FileGenerateManager.h"
#include "td/telegram/files/FileId.h"
#include "td/telegram/files/FileLoaderUtils.h"
#include "td/telegram/files/FileLoadManager.h"
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/files/FileSourceId.h"
#include "td/telegram/files/FileType.h"
#include "td/telegram/files/FileUploadId.h"
#include "td/telegram/files/FileUploadManager.h"
#include "td/telegram/InputMedia.h"
#include "td/telegram/Location.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#include "td/actor/actor.h"
#include "td/actor/ConcurrentScheduler.h"
#include "td/telegram/Td.h"
#include "td/telegram/TdCallback.h"
#include "td/telegram/net/NetQueryStats.h"
#include "td/utils/logging.h"
#include "td/utils/Random.h"
#include "td/utils/Time.h"
#define private public
#include "td/telegram/files/FileManager.h"
#undef private

using namespace td;

static double rss_mib() {
  FILE *f = std::fopen("/proc/self/status", "r");
  char line[256];
  double kb = 0;
  while (std::fgets(line, sizeof(line), f)) {
    if (std::sscanf(line, "VmRSS: %lf kB", &kb) == 1) break;
  }
  std::fclose(f);
  return kb / 1024;
}

static size_t heap_used() {
  struct mallinfo2 mi = mallinfo2();
  return mi.uordblks + mi.hblkhd;
}

struct Response {
  uint64 id;
  td_api::object_ptr<td_api::Object> object;
};
static std::deque<Response> responses;
static int auth_state = 0;

class Callback final : public TdCallback {
 public:
  void on_result(std::uint64_t id, td_api::object_ptr<td_api::Object> result) final {
    if (id == 0 && result != nullptr && result->get_id() == td_api::updateAuthorizationState::ID) {
      auth_state = static_cast<td_api::updateAuthorizationState &>(*result).authorization_state_->get_id();
    }
    if (id != 0) {
      responses.push_back({id, std::move(result)});
    }
  }
  void on_error(std::uint64_t id, td_api::object_ptr<td_api::error> error) final {
    responses.push_back({id, std::move(error)});
  }
};

static unique_ptr<ConcurrentScheduler> sched;
static ActorOwn<Td> td_actor;
static uint64 next_id = 0;

static uint64 send(td_api::object_ptr<td_api::Function> f) {
  auto guard = sched->get_main_guard();
  auto id = ++next_id;
  send_closure_later(td_actor, &Td::request, id, std::move(f));
  return id;
}

// waits until all requests with identifiers <= last are answered; returns the answers by identifier
static std::map<uint64, td_api::object_ptr<td_api::Object>> wait_all(uint64 first, uint64 last) {
  std::map<uint64, td_api::object_ptr<td_api::Object>> got;
  while (got.size() < last - first + 1) {
    sched->run_main(0.01);
    while (!responses.empty()) {
      auto r = std::move(responses.front());
      responses.pop_front();
      if (r.id >= first && r.id <= last) {
        got[r.id] = std::move(r.object);
      }
    }
  }
  return got;
}

template <class F>
static void wait_each(uint64 first, uint64 last, F &&f) {
  uint64 done = 0;
  while (done < last - first + 1) {
    sched->run_main(0.01);
    while (!responses.empty()) {
      auto r = std::move(responses.front());
      responses.pop_front();
      if (r.id >= first && r.id <= last) {
        f(r.id - first, r.object);
        done++;
      }
    }
  }
}

static td_api::object_ptr<td_api::Object> call(td_api::object_ptr<td_api::Function> f) {
  auto id = send(std::move(f));
  auto r = wait_all(id, id);
  return std::move(r[id]);
}

static string object_counts() {
  auto r = call(td_api::make_object<td_api::getMemoryObjectCounts>());
  return to_string(r);
}


static int32 file_id_of(td_api::object_ptr<td_api::Object> &o) {
  if (o->get_id() != td_api::file::ID) {
    std::printf("ERROR: %s\n", oneline(to_string(o)).c_str());
    return 0;
  }
  return static_cast<td_api::file &>(*o).id_;
}

template <class MakeF>
static vector<int32> run_batch(const char *name, size_t n, MakeF &&make) {
  uint64 first = next_id + 1;
  for (size_t i = 0; i < n; i++) {
    send(make(i));
  }
  vector<int32> ids(n);
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) { ids[i] = file_id_of(o); });
  size_t bad = 0;
  for (auto id : ids) bad += id == 0;
  std::printf("%-34s %zu requests, %zu errors\n", name, n, bad);
  return ids;
}

static size_t changed(const vector<int32> &a, const vector<int32> &b) {
  size_t r = 0;
  for (size_t i = 0; i < b.size(); i++) r += a[i] != b[i];
  return r;
}

int main(int argc, char **argv) {
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  string dir = argv[1];
  int n = argc > 2 ? atoi(argv[2]) : 100000;
  sched = td::make_unique<ConcurrentScheduler>(0, 0);
  sched->start();
  {
    auto guard = sched->get_main_guard();
    Td::Options options;
    options.net_query_stats = std::make_shared<NetQueryStats>();
    td_actor = create_actor<Td>("Td", td::make_unique<Callback>(), options);
  }
  auto params = td_api::make_object<td_api::setTdlibParameters>();
  params->database_directory_ = dir;
  params->files_directory_ = dir + "/files";
  params->use_message_database_ = false;
  params->api_id_ = 12345;
  params->api_hash_ = "0123456789abcdef0123456789abcdef";
  params->system_language_code_ = "en";
  params->device_model_ = "server";
  params->application_version_ = "1";
  call(std::move(params));
  auto start = Time::now();
  while (auth_state != td_api::authorizationStateReady::ID && Time::now() - start < 30) {
    sched->run_main(0.05);
  }
  std::printf("authorization state ready: %s\n", auth_state == td_api::authorizationStateReady::ID ? "yes" : "no");
  CHECK(auth_state == td_api::authorizationStateReady::ID);

  auto heap_ready = heap_used();
  auto time_ready = Time::now();
  // remote: persistent ids of several kinds
  vector<string> pids;
  for (int i = 0; i < n; i++) {
    auto dc = DcId::internal(Random::fast(1, 5));
    string ref(25, '\0');
    for (auto &c : ref) c = static_cast<char>(Random::fast(0, 255));
    auto id = static_cast<int64>(Random::fast_uint64() >> 1), hash = static_cast<int64>(Random::fast_uint64());
    FullRemoteFileLocation location;
    switch (i % 6) {
      case 0: location = FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), id, hash, dc, ref); break;
      case 1: location = FullRemoteFileLocation(FileType::Document, id, hash, dc, ref); break;
      case 2: location = FullRemoteFileLocation(FileType::Sticker, id, hash, dc, ref); break;
      case 3: location = FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id, hash, dc, ref); break;
      case 4: location = FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail(id, hash, 3), 0, 0, dc, ""); break;
      default: location = FullRemoteFileLocation(FileType::Video, id, hash, dc, ref); break;
    }
    pids.push_back(FileNode::get_persistent_id(location));
  }
  auto remote1 = run_batch("getRemoteFile (new)", pids.size(), [&](size_t i) {
    return td_api::make_object<td_api::getRemoteFile>(pids[i], nullptr);
  });
  auto remote2 = run_batch("getRemoteFile (repeat: merge)", pids.size() / 2, [&](size_t i) {
    return td_api::make_object<td_api::getRemoteFile>(pids[i], nullptr);
  });
  std::printf("  remote repeat: changed file ids %zu\n", changed(remote1, remote2));

  // generate (#url#): URLs
  size_t nu = static_cast<size_t>(n) / 5;
  auto url1 = run_batch("getRemoteFile URL (new)", nu, [&](size_t i) {
    return td_api::make_object<td_api::getRemoteFile>(PSTRING() << "https://example.com/f/" << i << ".jpg", nullptr);
  });
  auto url2 = run_batch("getRemoteFile URL (repeat)", nu / 2, [&](size_t i) {
    return td_api::make_object<td_api::getRemoteFile>(PSTRING() << "https://example.com/f/" << i << ".jpg", nullptr);
  });
  std::printf("  url repeat: changed file ids %zu\n", changed(url1, url2));

  // local: real files
  size_t nl = 2000;
  string local_dir = dir + "/local";
  mkdir(local_dir.c_str(), 0700);
  for (size_t i = 0; i < nl; i++) {
    auto path = PSTRING() << local_dir << "/f" << i << ".bin";
    FILE *f = std::fopen(path.c_str(), "wb");
    std::fprintf(f, "file %zu\n", i);
    std::fclose(f);
  }
  auto local1 = run_batch("preliminaryUploadFile local (new)", nl, [&](size_t i) {
    return td_api::make_object<td_api::preliminaryUploadFile>(
        td_api::make_object<td_api::inputFileLocal>(PSTRING() << local_dir << "/f" << i << ".bin"),
        td_api::make_object<td_api::fileTypeDocument>(), 1);
  });
  auto local2 = run_batch("preliminaryUploadFile local (repeat)", nl / 2, [&](size_t i) {
    return td_api::make_object<td_api::preliminaryUploadFile>(
        td_api::make_object<td_api::inputFileLocal>(PSTRING() << local_dir << "/f" << i << ".bin"),
        td_api::make_object<td_api::fileTypeDocument>(), 1);
  });
  std::printf("  local repeat: changed file ids %zu\n", changed(local1, local2));

  // generate: conversions
  size_t ng = 2000;
  auto gen1 = run_batch("preliminaryUploadFile generated (new)", ng, [&](size_t i) {
    return td_api::make_object<td_api::preliminaryUploadFile>(
        td_api::make_object<td_api::inputFileGenerated>(PSTRING() << "/nonexistent/g" << i, PSTRING() << "conv" << i % 7, 0),
        td_api::make_object<td_api::fileTypeDocument>(), 1);
  });
  auto gen2 = run_batch("preliminaryUploadFile generated (repeat)", ng / 2, [&](size_t i) {
    return td_api::make_object<td_api::preliminaryUploadFile>(
        td_api::make_object<td_api::inputFileGenerated>(PSTRING() << "/nonexistent/g" << i, PSTRING() << "conv" << i % 7, 0),
        td_api::make_object<td_api::fileTypeDocument>(), 1);
  });
  std::printf("  generated repeat: changed file ids %zu\n", changed(gen1, gen2));
  for (auto id : local1) send(td_api::make_object<td_api::cancelPreliminaryUploadFile>(id));
  for (auto id : gen1) send(td_api::make_object<td_api::cancelPreliminaryUploadFile>(id));

  // every registered file answers getFile
  vector<int32> all;
  for (auto *v : {&remote1, &url1, &local1, &gen1}) all.insert(all.end(), v->begin(), v->end());
  auto again = run_batch("getFile of all", all.size(), [&](size_t i) { return td_api::make_object<td_api::getFile>(all[i]); });
  std::printf("  getFile: changed file ids %zu\n", changed(all, again));
  std::fprintf(stderr, "HEAP: +%.2f MiB for %zu file ids (%.1f B each); all requests %.3f s\n",
               (double(heap_used()) - double(heap_ready)) / 1048576.0, all.size(),
               (double(heap_used()) - double(heap_ready)) / double(all.size()), Time::now() - time_ready);
  std::printf("counts: %s\n", oneline(object_counts()).c_str());

  call(td_api::make_object<td_api::close>());
  start = Time::now();
  while (auth_state != td_api::authorizationStateClosed::ID && Time::now() - start < 30) {
    sched->run_main(0.05);
  }
  std::printf("closed: %s\n", auth_state == td_api::authorizationStateClosed::ID ? "yes" : "no");
  {
    auto guard = sched->get_main_guard();
    td_actor.reset();
  }
  sched->finish();
  return 0;
}

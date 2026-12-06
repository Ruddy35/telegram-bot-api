// Drives one offline TDLib instance (authorized by restart-test-fake-auth) on a single scheduler and checks that
// spilled FileNodes are restored transparently through the public API: getRemoteFile, getFile, merges.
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

static string spill_stats(const char *what, int32 magic) {
  auto r = call(td_api::make_object<td_api::getFile>(magic));
  CHECK(r->get_id() == td_api::file::ID);
  auto &f = static_cast<td_api::file &>(*r);
  return PSTRING() << what << ": spilled_now=" << f.size_ << " store_bytes=" << f.expected_size_ << " "
                   << f.local_->path_ << " restore_ns{p50=" << f.local_->download_offset_
                   << ",p99=" << f.local_->downloaded_prefix_size_ << ",max=" << f.local_->downloaded_size_ << "} "
                   << f.remote_->id_;
}

static string object_counts() {
  auto r = call(td_api::make_object<td_api::getMemoryObjectCounts>());
  return to_string(r);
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
  auto r = call(std::move(params));
  std::printf("setTdlibParameters: %s\n", oneline(to_string(r)).c_str());
  auto start = Time::now();
  while (auth_state != td_api::authorizationStateReady::ID && Time::now() - start < 30) {
    sched->run_main(0.05);
  }
  std::printf("authorization state ready: %s\n", auth_state == td_api::authorizationStateReady::ID ? "yes" : "no");
  CHECK(auth_state == td_api::authorizationStateReady::ID);

  // persistent identifiers of remote files of several kinds, as bots send them
  vector<string> persistent_ids;
  for (int i = 0; i < n; i++) {
    auto dc = DcId::internal(Random::fast(1, 5));
    string ref(25, '\0');
    for (auto &c : ref) c = static_cast<char>(Random::fast(0, 255));
    auto id = static_cast<int64>(Random::fast_uint64() >> 1), hash = static_cast<int64>(Random::fast_uint64());
    FullRemoteFileLocation location;
    switch (i % 4) {
      case 0:
        location = FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), id, hash, dc, ref);
        break;
      case 1:
        location = FullRemoteFileLocation(FileType::Document, id, hash, dc, ref);
        break;
      case 2:
        location = FullRemoteFileLocation(FileType::Sticker, id, hash, dc, ref);
        break;
      default:
        location = FullRemoteFileLocation(FileType::Video, id, hash, dc, ref);
        break;
    }
    persistent_ids.push_back(FileNode::get_persistent_id(location));
  }

  auto h_ready = heap_used();
  auto t0 = Time::now();
  uint64 first = next_id + 1;
  for (auto &pid : persistent_ids) {
    send(td_api::make_object<td_api::getRemoteFile>(pid, nullptr));
  }
  vector<int32> file_ids(n);
  vector<size_t> objects(n);  // hashes of the expected objects, so the driver allocates almost nothing
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) {
    CHECK(o->get_id() == td_api::file::ID);
    file_ids[i] = static_cast<td_api::file &>(*o).id_;
    objects[i] = std::hash<string>()(to_string(o));
  });
  auto t1 = Time::now();
  size_t driver_bytes = 0;
  driver_bytes = objects.size() * sizeof(size_t);
  auto h_created = heap_used();
  std::printf("driver keeps %.1f MiB of expected objects (included in the next line)\n", double(driver_bytes) / 1048576);
  std::printf("registered %d remote files in %.3f s; heap %+.1f MiB (%.1f B per file)\n", n, t1 - t0,
              (double(h_created) - double(h_ready)) / 1048576, (double(h_created) - double(h_ready)) / n);
  std::printf("counts: %s\n", oneline(object_counts()).c_str());

  // 1. spill everything idle
  auto rss_before_spill = rss_mib();
  auto ts = Time::now();
  std::printf("%s\n", spill_stats("spill", -777).c_str());
  auto h_spilled = heap_used();
  std::printf("spill took %.3f s; heap %+.1f MiB vs registered (%.1f B per file freed)\n", Time::now() - ts,
              (double(h_spilled) - double(h_created)) / 1048576, (double(h_created) - double(h_spilled)) / n);
  std::printf("RSS: before spill %.1f MiB, after spill %.1f MiB", rss_before_spill, rss_mib());
  malloc_trim(0);
  std::printf(", after malloc_trim(0) %.1f MiB\n", rss_mib());

  // 2. restore through getFile and compare with the objects before spilling
  auto tr = Time::now();
  vector<int> order(n);
  for (int i = 0; i < n; i++) order[i] = i;
  if (std::getenv("DRIVER_SHUFFLE") != nullptr) {
    for (int i = n - 1; i > 0; i--) std::swap(order[i], order[Random::fast(0, i)]);
  }
  first = next_id + 1;
  for (auto i : order) {
    send(td_api::make_object<td_api::getFile>(file_ids[i]));
  }
  int mismatches = 0;
  wait_each(first, next_id, [&](uint64 j, td_api::object_ptr<td_api::Object> &o) {
    auto i = order[j];
    if (std::hash<string>()(to_string(o)) != objects[i]) {
      if (mismatches++ < 3) std::printf("MISMATCH:\n%s\n", to_string(o).c_str());
    }
  });
  size_t k = 0;
  auto h_restored = heap_used();
  std::printf("getFile of %d spilled files took %.3f s, mismatches %d; heap %+.1f MiB vs registered\n", n,
              Time::now() - tr, mismatches, (double(h_restored) - double(h_created)) / 1048576);
  std::printf("%s\n", spill_stats("after restore", -778).c_str());

  // 3. spill again, then register the same remote locations again: register_remote finds the spilled node in
  //    remote_location_to_file_id_ and merges a new node with it (source FromUser, so no early return)
  std::printf("%s\n", spill_stats("spill 2", -777).c_str());
  auto h_spilled2 = heap_used();
  int m = n / 2;
  first = next_id + 1;
  for (int i = 0; i < m; i++) {
    send(td_api::make_object<td_api::getRemoteFile>(persistent_ids[i], nullptr));
  }
  int id_changes = 0, obj_changes = 0;
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) {
    if (static_cast<td_api::file &>(*o).id_ != file_ids[i]) id_changes++;
    if (std::hash<string>()(to_string(o)) != objects[i]) obj_changes++;
  });
  std::printf("re-registered %d spilled files: changed file ids %d, changed objects %d; heap %+.1f MiB vs spill 2\n", m,
              id_changes, obj_changes, (double(heap_used()) - double(h_spilled2)) / 1048576);
  std::printf("%s\n", spill_stats("after merges", -778).c_str());
  std::printf("counts: %s\n", oneline(object_counts()).c_str());

  // 4. every file still answers getFile as before
  first = next_id + 1;
  for (auto id : file_ids) {
    send(td_api::make_object<td_api::getFile>(id));
  }
  mismatches = 0;
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) {
    if (std::hash<string>()(to_string(o)) != objects[i]) mismatches++;
  });
  (void)k;
  std::printf("final getFile of all %d files: mismatches %d\n", n, mismatches);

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
  return mismatches == 0 ? 0 : 1;
}

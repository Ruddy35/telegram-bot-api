// Measures the duration of getFileRegistryStatistics (Stage-0 draft sampler) and getMemoryObjectCounts
// in one offline TDLib instance with N registered remote files, on a single scheduler (like scheduler 0).
#include <deque>
#include <map>
#include <vector>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "td/telegram/files/FileLocation.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/td_api.h"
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
struct Response { uint64 id; td_api::object_ptr<td_api::Object> object; };
static std::deque<Response> responses;
static int auth_state = 0;
static double last_result_time = 0;
class Callback final : public TdCallback {
 public:
  void on_result(std::uint64_t id, td_api::object_ptr<td_api::Object> result) final {
    if (id == 0 && result != nullptr && result->get_id() == td_api::updateAuthorizationState::ID) {
      auth_state = static_cast<td_api::updateAuthorizationState &>(*result).authorization_state_->get_id();
    }
    if (id != 0) { last_result_time = Time::now(); responses.push_back({id, std::move(result)}); }
  }
  void on_error(std::uint64_t id, td_api::object_ptr<td_api::error> error) final {
    last_result_time = Time::now(); responses.push_back({id, std::move(error)});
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
template <class F>
static void wait_each(uint64 first, uint64 last, F &&f) {
  uint64 done = 0;
  while (done < last - first + 1) {
    sched->run_main(0.01);
    while (!responses.empty()) {
      auto r = std::move(responses.front()); responses.pop_front();
      if (r.id >= first && r.id <= last) { f(r.id - first, r.object); done++; }
    }
  }
}
static std::vector<char> evict_buf(256 << 20);
static void evict() { for (size_t i = 0; i < evict_buf.size(); i += 64) evict_buf[i]++; }
// times one request from send to response; the time includes one wakeup of the scheduler
static double time_one(td_api::object_ptr<td_api::Function> f, std::string *out = nullptr) {
  auto t0 = Time::now();
  auto id = send(std::move(f));
  wait_each(id, id, [&](uint64, td_api::object_ptr<td_api::Object> &o) { if (out) *out = to_string(o); });
  return last_result_time - t0;
}
static void report(const char *what, std::vector<double> v) {
  std::sort(v.begin(), v.end());
  double sum = 0; for (auto x : v) sum += x;
  std::printf("%-44s n=%zu min=%.3f ms p50=%.3f ms mean=%.3f ms max=%.3f ms\n", what, v.size(), v.front() * 1e3,
              v[v.size() / 2] * 1e3, sum / v.size() * 1e3, v.back() * 1e3);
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
  params->database_directory_ = dir; params->files_directory_ = dir + "/files";
  params->use_message_database_ = false; params->api_id_ = 12345;
  params->api_hash_ = "0123456789abcdef0123456789abcdef"; params->system_language_code_ = "en";
  params->device_model_ = "server"; params->application_version_ = "1";
  time_one(std::move(params));
  auto start = Time::now();
  while (auth_state != td_api::authorizationStateReady::ID && Time::now() - start < 30) sched->run_main(0.05);
  CHECK(auth_state == td_api::authorizationStateReady::ID);
  vector<string> pids;
  for (int i = 0; i < n; i++) {
    auto dc = DcId::internal(Random::fast(1, 5));
    string ref(25, '\0'); for (auto &c : ref) c = static_cast<char>(Random::fast(0, 255));
    auto id = static_cast<int64>(Random::fast_uint64() >> 1), hash = static_cast<int64>(Random::fast_uint64());
    FullRemoteFileLocation location;
    switch (i % 4) {
      case 0: location = FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), id, hash, dc, ref); break;
      case 1: location = FullRemoteFileLocation(FileType::Document, id, hash, dc, ref); break;
      case 2: location = FullRemoteFileLocation(FileType::Sticker, id, hash, dc, ref); break;
      default: location = FullRemoteFileLocation(FileType::Video, id, hash, dc, ref); break;
    }
    pids.push_back(FileNode::get_persistent_id(location));
  }
  auto t0 = Time::now();
  uint64 first = next_id + 1;
  for (auto &pid : pids) send(td_api::make_object<td_api::getRemoteFile>(pid, nullptr));
  wait_each(first, next_id, [&](uint64, td_api::object_ptr<td_api::Object> &o) { CHECK(o->get_id() == td_api::file::ID); });
  std::printf("registered %d remote files in %.3f s\n", n, Time::now() - t0);
  td::vector<td::string>().swap(pids);
  std::string out;
  time_one(td_api::make_object<td_api::getFileRegistryStatistics>(), &out);
  std::printf("%s\n", oneline(out).substr(0, 600).c_str());
  int rounds = 30;
  std::vector<double> a, b, c, d;
  for (int r = 0; r < rounds; r++) {
    evict(); a.push_back(time_one(td_api::make_object<td_api::getFileRegistryStatistics>()));
    evict(); b.push_back(time_one(td_api::make_object<td_api::getMemoryObjectCounts>()));
    c.push_back(time_one(td_api::make_object<td_api::getFileRegistryStatistics>()));
    d.push_back(time_one(td_api::make_object<td_api::getOption>("version")));
  }
  report("getFileRegistryStatistics (cache evicted)", a);
  report("getMemoryObjectCounts (cache evicted)", b);
  report("getFileRegistryStatistics (back to back)", c);
  report("getOption version (round-trip baseline)", d);
  first = next_id + 1;
  send(td_api::make_object<td_api::close>());
  start = Time::now();
  while (auth_state != td_api::authorizationStateClosed::ID && Time::now() - start < 60) sched->run_main(0.05);
  { auto guard = sched->get_main_guard(); td_actor.reset(); }
  sched->finish();
  return 0;
}

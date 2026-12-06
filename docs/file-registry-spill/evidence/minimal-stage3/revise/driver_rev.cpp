// revise: copy of design-tl-minimal/driver_min.cpp for the PRODUCTION-SHAPED revised FileManager (cold_ is a member;
// Td.cpp.o, FileManager.cpp.o and Requests.cpp.o rebuilt against the revised FileManager.h). Additions: VmRSS,
// register_local nodes for real files (local-only and merged into FromServer nodes), a cold "sticker set" burst
// timed inside one Td event, and the per-pass hot / idle-ineligible gauges.
// Original header: design-tl-minimal in-TDLib check: one offline TDLib instance (DB from restart-test-fake-auth) linked against a copy of
// libtdcore.a whose FileManager.cpp.o is the minimal Stage 3.
// The same deterministic scenario runs with SPILL=1 (xfile_spill_delay = 1 s) and SPILL=0; every getFile answer and
// every returned file identifier must be identical between the two runs.
#include <malloc.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "td/actor/actor.h"
#include "td/actor/ConcurrentScheduler.h"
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
#include "td/telegram/net/NetQueryStats.h"
#include "td/telegram/PhotoSizeSource.h"
#include "td/telegram/Td.h"
#include "td/telegram/td_api.h"
#include "td/telegram/TdCallback.h"
#include "td/telegram/telegram_api.h"
#include "td/telegram/Version.h"
#include "td/utils/logging.h"
#include "td/utils/Time.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/tl_storers.h"

#define private public
#include "td/telegram/files/FileManager.h"
#undef private

#include <fstream>
#include <sys/stat.h>

using namespace td;

static double rss_mib() {
  std::ifstream f("/proc/self/status");
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind("VmRSS:", 0) == 0) return std::atof(line.c_str() + 6) / 1024.0;
  }
  return 0;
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
  td_api::object_ptr<td_api::Object> res;
  wait_each(id, id, [&](uint64, td_api::object_ptr<td_api::Object> &o) { res = std::move(o); });
  return res;
}
// runs f on the Td actor (G() and the Td context are set there) and waits for it
template <class F>
static void on_td(F &&f) {
  std::atomic<bool> done{false};
  {
    auto guard = sched->get_main_guard();
    send_lambda(td_actor, [&] {
      f(td_actor.get_actor_unsafe());
      done = true;
    });
  }
  while (!done) {
    sched->run_main(0.01);
  }
}
static void run_for(double seconds) {
  auto end = Time::now() + seconds;
  while (Time::now() < end) {
    sched->run_main(0.05);
  }
}
static FileManager::ColdState stats() {
  FileManager::ColdState s;
  on_td([&](Td *td) {
    auto &c = td->file_manager_->cold_;
    s.hot_nodes = c.hot_nodes;
    s.idle_ineligible_nodes = c.idle_ineligible_nodes;
    s.cold_nodes = c.cold_nodes;
    s.cold_bytes = c.cold_bytes;
    s.spills = c.spills;
    s.restores = c.restores;
    s.verify_failures = c.verify_failures;
  });
  return s;
}
static void print_stats(const char *what) {
  auto s = stats();
  std::printf("  [%s] cold %lld (%lld B, %.1f B/record), spills %lld, restores %lld, verify failures %lld; last pass: hot %lld, idle-ineligible %lld\n", what,
              static_cast<long long>(s.cold_nodes), static_cast<long long>(s.cold_bytes),
              s.cold_nodes ? double(s.cold_bytes) / double(s.cold_nodes) : 0.0, static_cast<long long>(s.spills),
              static_cast<long long>(s.restores), static_cast<long long>(s.verify_failures),
              static_cast<long long>(s.hot_nodes), static_cast<long long>(s.idle_ineligible_nodes));
}

static FullRemoteFileLocation full_legacy_location(int64 id, int64 ah, const string &fref) {
  TlStorerCalcLength calc;
  auto put = [&](auto &s) {
    td::store(static_cast<int32>(FileType::Photo) | (1 << 25), s);
    td::store(static_cast<int32>(2), s);
    td::store(fref, s);
    td::store(id, s);
    td::store(ah, s);
    td::store(PhotoSizeSource::full_legacy(id ^ 77, 789, 42), s);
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

static uint64 fnv(const string &s, uint64 h = 1469598103934665603ULL) {
  for (unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
  return h;
}
// digest of getFile answers for all ids (the answers depend only on the FileNode state, never on spilling)
static uint64 digest(const vector<int32> &ids, double *seconds = nullptr) {
  uint64 first = next_id + 1;
  auto t0 = Time::now();
  for (auto id : ids) send(td_api::make_object<td_api::getFile>(id));
  vector<uint64> h(ids.size());
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) { h[i] = fnv(to_string(o)); });
  if (seconds) *seconds = Time::now() - t0;
  uint64 r = 0;
  for (auto x : h) r = fnv(std::to_string(x), r);
  return r;
}

int main(int argc, char **argv) {
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  string dir = argv[1];
  int n = argc > 2 ? atoi(argv[2]) : 30000;
  bool spill = std::getenv("SPILL") != nullptr && std::string(std::getenv("SPILL")) == "1";
  double wait_seconds = std::getenv("WAIT") != nullptr ? std::atof(std::getenv("WAIT")) : 3.5;
  auto h_start = heap_used();
  sched = td::make_unique<ConcurrentScheduler>(0, 0);
  sched->start();
  {
    auto guard = sched->get_main_guard();
    Td::Options options;
    options.net_query_stats = std::make_shared<NetQueryStats>();
    td_actor = create_actor<Td>("Td", td::make_unique<Callback>(), options);
  }
  // like Client.cpp: options are sent in authorizationStateWaitTdlibParameters, without waiting for the answer
  send(td_api::make_object<td_api::setOption>(
      "xfile_spill_delay", spill ? td_api::object_ptr<td_api::OptionValue>(td_api::make_object<td_api::optionValueInteger>(1))
                                 : td_api::object_ptr<td_api::OptionValue>(td_api::make_object<td_api::optionValueEmpty>())));
  auto params = td_api::make_object<td_api::setTdlibParameters>();
  params->database_directory_ = dir;
  params->files_directory_ = dir + "/files";
  params->use_message_database_ = false;
  params->api_id_ = 12345;
  params->api_hash_ = "0123456789abcdef0123456789abcdef";
  params->system_language_code_ = "en";
  params->device_model_ = "server";
  params->application_version_ = "1";
  send(std::move(params));
  auto start = Time::now();
  while (auth_state != td_api::authorizationStateReady::ID && Time::now() - start < 30) {
    sched->run_main(0.05);
  }
  CHECK(auth_state == td_api::authorizationStateReady::ID);
  run_for(0.2);
  responses.clear();
  std::printf("mode SPILL=%d, n=%d\n", spill ? 1 : 0, n);

  // locations of every kind a bot sees
  std::mt19937_64 rng(4242);
  auto make_location = [&](int i) {
    auto dc = DcId::internal(static_cast<int32>(rng() % 5) + 1);
    string ref(i % 3 == 0 ? 29 : 25, '\0');
    for (auto &c : ref) c = static_cast<char>(rng() & 255);
    auto id = static_cast<int64>(rng() >> 1), hash = static_cast<int64>(rng());
    switch (i % 10) {
      case 0:
        return FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Photo, 'x'), id, hash, dc, ref);
      case 1:
        return FullRemoteFileLocation(FileType::Document, id, hash, dc, ref);
      case 2:
        return FullRemoteFileLocation(FileType::Sticker, id, hash, dc, ref);
      case 3:
        return FullRemoteFileLocation(FileType::Video, id, hash, dc, ref);
      case 4:
        return FullRemoteFileLocation(PhotoSizeSource::thumbnail(FileType::Thumbnail, 'm'), id, hash, dc, ref);
      case 5:
        return FullRemoteFileLocation(PhotoSizeSource::dialog_photo(DialogId(static_cast<int64>(-1001000000000LL - i)), hash, i % 20 == 5), id, hash, dc, "");
      case 6:
        return FullRemoteFileLocation(PhotoSizeSource::sticker_set_thumbnail(id ^ 5, hash, 7), id, hash, dc, "");
      case 7:
        return full_legacy_location(id, hash, ref);
      case 8:
        return FullRemoteFileLocation(FileType::Photo, PSTRING() << "https://example.org/p" << i << ".jpg", hash);
      default:
        return FullRemoteFileLocation(FileType::Audio, id, hash, dc, ref);
    }
  };
  int third = n / 3;
  vector<FullRemoteFileLocation> user_locs, server_locs;
  for (int i = 0; i < third; i++) user_locs.push_back(make_location(i));
  for (int i = 0; i < third; i++) server_locs.push_back(make_location(i + 1000003));

  // P0: FromUser via getRemoteFile, FromServer via register_remote, #url# generate nodes via getRemoteFile(URL)
  vector<int32> user_ids(third), server_ids(third), url_ids(n - 2 * third);
  uint64 first = next_id + 1;
  for (auto &l : user_locs) send(td_api::make_object<td_api::getRemoteFile>(FileNode::get_persistent_id(l), nullptr));
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) {
    CHECK(o->get_id() == td_api::file::ID);
    user_ids[i] = static_cast<td_api::file &>(*o).id_;
  });
  on_td([&](Td *td) {
    for (int i = 0; i < third; i++) {
      server_ids[i] = td->file_manager_
                          ->register_remote(server_locs[i], FileLocationSource::FromServer, DialogId(static_cast<int64>(777 + i % 50)),
                                            1000 + i, 0, PSTRING() << "file" << i << ".bin")
                          .get();
    }
  });
  first = next_id + 1;
  for (size_t i = 0; i < url_ids.size(); i++) {
    send(td_api::make_object<td_api::getRemoteFile>(PSTRING() << "https://cdn.example.org/u" << i << ".jpg",
                                                    td_api::make_object<td_api::fileTypePhoto>()));
  }
  wait_each(first, next_id, [&](uint64 i, td_api::object_ptr<td_api::Object> &o) {
    CHECK(o->get_id() == td_api::file::ID);
    url_ids[i] = static_cast<td_api::file &>(*o).id_;
  });
  // local nodes for real files: n/30 merged into FromServer nodes (like on_download_ok), n/30 local-only
  int n_local = n / 30;
  vector<int32> local_ids(2 * n_local);
  mkdir((dir + "/data").c_str(), 0755);
  for (int i = 0; i < 2 * n_local; i++) {
    std::ofstream(PSTRING() << dir << "/data/f" << i << ".bin") << string(i < n_local ? 1000 + i : 100 + i % 900, 'a' + i % 26);  // merged: the size of the server node
  }
  on_td([&](Td *td) {
    for (int i = 0; i < 2 * n_local; i++) {
      FileId merge_id = i < n_local ? FileId(server_ids[i], 0) : FileId();
      auto r = td->file_manager_->register_local(
          FullLocalFileLocation(FileType::Document, PSTRING() << dir << "/data/f" << i << ".bin", 0),
          DialogId(static_cast<int64>(888)), 0, false, false, merge_id);
      LOG_CHECK(r.is_ok()) << r.error();
      local_ids[i] = r.ok().get();
    }
  });
  vector<int32> all = user_ids;
  all.insert(all.end(), server_ids.begin(), server_ids.end());
  all.insert(all.end(), url_ids.begin(), url_ids.end());
  all.insert(all.end(), local_ids.begin() + n_local, local_ids.end());  // the merged ones share nodes with server_ids
  auto h_registered = heap_used();
  uint64 ids_digest = 0;
  for (auto id : all) ids_digest = fnv(std::to_string(id), ids_digest);
  double t_hot;
  auto d1 = digest(all, &t_hot);
  uint64 local_digest = 0;
  for (auto id : local_ids) local_digest = fnv(std::to_string(id), local_digest);
  ids_digest = fnv(std::to_string(local_digest), ids_digest);
  std::printf("  RSS %.1f MiB after registration\n", rss_mib());
  std::printf("P1 registered %zu files; ids digest %016llx; getFile digest %016llx (%.3f s, hot)\n", all.size(),
              static_cast<unsigned long long>(ids_digest), static_cast<unsigned long long>(d1), t_hot);

  // P2: idle -> spill; report when the whole registry is cold
  {
    auto t0 = Time::now();
    double first_spill = 0;
    while (Time::now() - t0 < wait_seconds) {
      run_for(0.25);
      auto st = stats();
      if (first_spill == 0 && st.spills > 0) first_spill = Time::now() - t0;
      if (st.cold_nodes == static_cast<int64>(all.size())) {
        std::printf("  all %zu nodes cold %.2f s after P1 (first spill after %.2f s): drain %.0f nodes/s at the 1%% budget\n",
                    all.size(), Time::now() - t0, first_spill, double(all.size()) / (Time::now() - t0 - first_spill + 0.125));
        break;
      }
    }
  }
  print_stats("after idle");
  auto h_spilled = heap_used();
  std::printf("  heap: registered %+.1f MiB vs start; after spill %+.1f MiB vs registered (%.1f B per file)\n",
              (double(h_registered) - double(h_start)) / 1048576, (double(h_spilled) - double(h_registered)) / 1048576,
              (double(h_spilled) - double(h_registered)) / double(all.size()));

  std::printf("  RSS %.1f MiB after spill\n", rss_mib());
  // burst: a cold "sticker set" of 120 or 400 stickers = 240 or 800 file objects built in ONE Td event
  for (int rep = 0; rep < 6; rep++) {
    int burst = rep % 2 == 0 ? 240 : 800;
    int offset = (rep / 2) * 1040 + (burst == 240 ? 0 : 240);
    double t = 0;
    on_td([&](Td *td) {
      auto t0 = Time::now();
      for (int i = offset; i < offset + burst; i++) {
        auto obj = td->file_manager_->get_file_object(FileId(server_ids[i], 0));
        CHECK(obj != nullptr);
      }
      t = Time::now() - t0;
    });
    std::printf("  burst %d: %d get_file_object in one event: %.3f ms (%s)\n", rep / 2, burst, t * 1e3, spill ? "cold, restores" : "hot");
  }
  // P3: restore everything through getFile
  double t_cold;
  auto d2 = digest(all, &t_cold);
  std::printf("P3 getFile digest %016llx (%.3f s, %s)\n", static_cast<unsigned long long>(d2), t_cold,
              spill ? "restoring cold nodes" : "hot");
  print_stats("after getFile");
  std::printf("  RSS %.1f MiB after restoring everything\n", rss_mib());

  // P4/P5: spill again; the register_remote hit path on cold FromServer nodes must return the same ids
  run_for(wait_seconds);
  print_stats("after idle 2");
  int hit_changed = 0;
  on_td([&](Td *td) {
    for (int i = 0; i < third; i++) {
      auto id = td->file_manager_->register_remote(server_locs[i], FileLocationSource::FromServer, DialogId(), 0, 0, "");
      hit_changed += id.get() != server_ids[i];
    }
  });
  std::printf("P5 register_remote(FromServer) of %d known locations: changed ids %d\n", third, hit_changed);
  print_stats("after hit path");

  // P6: spill again; merge FromServer registrations into the cold FromUser nodes
  run_for(wait_seconds);
  print_stats("after idle 3");
  vector<int32> merged_ids(third);
  on_td([&](Td *td) {
    for (int i = 0; i < third; i++) {
      merged_ids[i] = td->file_manager_
                          ->register_remote(user_locs[i], FileLocationSource::FromServer, DialogId(static_cast<int64>(555)),
                                            2000 + i, 0, PSTRING() << "merged" << i)
                          .get();
    }
  });
  vector<int32> all2 = all;
  all2.insert(all2.end(), merged_ids.begin(), merged_ids.end());
  uint64 merged_digest = 0;
  for (auto id : merged_ids) merged_digest = fnv(std::to_string(id), merged_digest);
  auto d3 = digest(all2);
  std::printf("P6 merged %d FromServer registrations into cold FromUser nodes; ids digest %016llx; getFile digest %016llx\n",
              third, static_cast<unsigned long long>(merged_digest), static_cast<unsigned long long>(d3));
  print_stats("after merges");

  // P7: one more spill/restore cycle over the merged nodes
  run_for(wait_seconds);
  print_stats("after idle 4");
  auto d4 = digest(all2);
  std::printf("P7 getFile digest %016llx\n", static_cast<unsigned long long>(d4));
  run_for(wait_seconds);
  print_stats("before close");

  // P8: close with cold nodes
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
  sched.reset();
  responses.clear();
  responses.shrink_to_fit();
  malloc_trim(0);
  std::printf("heap after destroying the instance: %+.2f MiB vs start; RSS %.1f MiB\n", (double(heap_used()) - double(h_start)) / 1048576, rss_mib());
  std::printf("RESULT ids=%016llx d1=%016llx d2=%016llx hit_changed=%d merged=%016llx d3=%016llx d4=%016llx\n",
              static_cast<unsigned long long>(ids_digest), static_cast<unsigned long long>(d1),
              static_cast<unsigned long long>(d2), hit_changed, static_cast<unsigned long long>(merged_digest),
              static_cast<unsigned long long>(d3), static_cast<unsigned long long>(d4));
  return 0;
}

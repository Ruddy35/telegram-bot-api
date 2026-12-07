// Offline test of runtime changes of the number of main MTProto sessions of a running TDLib instance, through the
// real TDLib code, without network. Based on handover/wire_test.cpp and an extended copy of handover/fake_dc.h.
//
// The fake DC answers like a server: pongs, acknowledgements, help.getConfig (with a chosen tmp_sessions), getState,
// getNearestDc and dropTempAuthKeys at once. It holds every bots.setBotCommands, which the test uses as a long
// request in flight (identified by its lang_code, the tag), until the test answers it. Every main session has a
// saved bound temporary key, because the fake DC can't create new ones: TDLib checks the server's RSA key.
//
// Usage: elastic_test <work dir> <telegram_api.tl> <mtproto_api.tl> --mode=today|elastic|elastic-guard [--only=T1,T2]
// mode today: TDLib with 0001-0003 (session counts are applied by recreating all sessions);
// mode elastic: TDLib with patches/0004-elastic-main-sessions.patch;
// mode elastic-guard: TDLib with 0004 and patches/0005-fresh-temp-keys-while-kept.patch.

#include "fake_dc.h"

#include "td/telegram/Client.h"
#include "td/telegram/net/Proxy.h"
#include "td/telegram/td_api.h"
#include "td/telegram/telegram_api.h"
#include "td/telegram/Version.h"

#include "td/mtproto/AuthData.h"
#include "td/mtproto/AuthKey.h"
#include "td/mtproto/KDF.h"

#include "td/db/binlog/Binlog.h"
#include "td/db/binlog/BinlogEvent.h"
#include "td/db/BinlogKeyValue.h"
#include "td/db/DbKey.h"

#include "td/utils/as.h"
#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/crypto.h"
#include "td/utils/filesystem.h"
#include "td/utils/Gzip.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/path.h"
#include "td/utils/Slice.h"
#include "td/utils/Time.h"
#include "td/utils/tl_helpers.h"
#include "td/utils/tl_parsers.h"
#include "td/utils/UInt.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace {

using td::int32;
using td::int64;
using td::string;
using td::uint32;
using td::uint64;
using td::vector;
namespace td_api = td::td_api;

using namespace fake_dc;

// ---------------------------------------------------------------- TDLib log
struct LogLine {
  double time;
  int client;
  string text;
};
std::mutex log_mutex;
vector<LogLine> log_lines;

void on_log_message(int verbosity_level, const char *message) {
  int client = 0;
  const char *tag = std::strstr(message, "[#");
  if (tag != nullptr) {
    client = std::atoi(tag + 2);
  }
  std::lock_guard<std::mutex> guard(log_mutex);
  log_lines.push_back({now(), client, message});
}

vector<LogLine> get_log(int client, double since) {
  std::lock_guard<std::mutex> guard(log_mutex);
  vector<LogLine> result;
  for (auto &line : log_lines) {
    if (line.client == client && line.time >= since) {
      result.push_back(line);
    }
  }
  return result;
}

size_t count_log(const vector<LogLine> &lines, std::initializer_list<const char *> parts, double since = 0,
                 double until = 1e100) {
  size_t result = 0;
  for (auto &line : lines) {
    if (line.time < since || line.time > until) {
      continue;
    }
    bool ok = true;
    for (auto part : parts) {
      ok &= line.text.find(part) != string::npos;
    }
    result += ok;
  }
  return result;
}

// ---------------------------------------------------------------- TDLib driver
class Driver {
 public:
  int create() {
    return client_manager_.create_client_id();
  }

  uint64 send(int client, td_api::object_ptr<td_api::Function> f) {
    auto request_id = next_request_id_++;
    client_manager_.send(client, request_id, std::move(f));
    return request_id;
  }

  td_api::object_ptr<td_api::Object> call(int client, td_api::object_ptr<td_api::Function> f, double timeout = 10) {
    auto request_id = send(client, std::move(f));
    auto end = now() + timeout;
    while (now() < end) {
      pump(0.01);
      auto it = responses_.find(request_id);
      if (it != responses_.end()) {
        auto result = std::move(it->second);
        responses_.erase(it);
        return result;
      }
    }
    return nullptr;
  }

  void pump(double seconds) {
    auto end = now() + seconds;
    do {
      auto response = client_manager_.receive(0.005);
      if (response.object == nullptr) {
        continue;
      }
      if (response.request_id != 0) {
        response_count_[response.request_id]++;
        response_ok_[response.request_id] = response.object->get_id() == td_api::ok::ID;
        if (response.object->get_id() == td_api::error::ID) {
          response_error_[response.request_id] = static_cast<td_api::error &>(*response.object).message_;
        }
        responses_[response.request_id] = std::move(response.object);
      } else if (response.object->get_id() == td_api::updateAuthorizationState::ID) {
        auto &update = static_cast<td_api::updateAuthorizationState &>(*response.object);
        auth_state_[response.client_id] = update.authorization_state_->get_id();
      } else if (response.object->get_id() == td_api::updateMessageSendSucceeded::ID) {
        sent_messages_[response.client_id]++;
      } else if (response.object->get_id() == td_api::updateMessageSendFailed::ID) {
        failed_messages_[response.client_id]++;
      }
    } while (now() < end);
  }

  bool wait_auth_state(int client, int32 state_id, double timeout) {
    auto end = now() + timeout;
    while (now() < end) {
      if (auth_state_[client] == state_id) {
        return true;
      }
      pump(0.02);
    }
    return auth_state_[client] == state_id;
  }

  int response_count(uint64 request_id) const {
    auto it = response_count_.find(request_id);
    return it == response_count_.end() ? 0 : it->second;
  }
  bool response_ok(uint64 request_id) const {
    auto it = response_ok_.find(request_id);
    return it != response_ok_.end() && it->second;
  }
  string response_error(uint64 request_id) const {
    auto it = response_error_.find(request_id);
    return it == response_error_.end() ? string() : it->second;
  }
  int sent_messages(int client) {
    return sent_messages_[client];
  }
  int failed_messages(int client) {
    return failed_messages_[client];
  }

 private:
  td::ClientManager client_manager_;
  uint64 next_request_id_ = 1;
  std::map<uint64, td_api::object_ptr<td_api::Object>> responses_;
  std::map<uint64, int> response_count_;
  std::map<uint64, bool> response_ok_;
  std::map<uint64, string> response_error_;
  std::map<int, int32> auth_state_;
  std::map<int, int> sent_messages_;
  std::map<int, int> failed_messages_;
};

// ---------------------------------------------------------------- checks
bool elastic_mode = false;
bool guard_mode = false;
int checks_passed = 0;
int checks_failed = 0;

// the expected value of a measured property in each mode
void expect(bool today_value, bool elastic_value, bool observed, const string &text) {
  bool expected = elastic_mode ? elastic_value : today_value;
  bool ok = observed == expected;
  ok ? checks_passed++ : checks_failed++;
  std::printf("  [%s] %s: %s  %s\n", today_value == elastic_value ? "both" : (elastic_mode ? "elastic" : "today"),
              ok ? "PASS" : "FAIL", observed ? "yes" : "no", text.c_str());
}
void same(bool observed, const string &text) {
  expect(true, true, observed, text);
}
void expect3(bool today_value, bool elastic_value, bool guard_value, bool observed, const string &text) {
  bool expected = guard_mode ? guard_value : elastic_mode ? elastic_value : today_value;
  bool ok = observed == expected;
  ok ? checks_passed++ : checks_failed++;
  std::printf("  [%s] %s: %s  %s\n", guard_mode ? "guard" : elastic_mode ? "elastic" : "today", ok ? "PASS" : "FAIL",
              observed ? "yes" : "no", text.c_str());
}

string str(size_t x) {
  return td::to_string(x);
}

double cpu_seconds() {  // of all threads of the process
  rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
         static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1e-6;
}

// ---------------------------------------------------------------- the fake server
const uint64 TMP_KEY_BASE = 0x7000000001;

struct Server {
  td::unique_ptr<FakeDc> dc;
  std::mutex mutex;
  std::map<string, vector<WireMessage>> arrivals;  // tag -> every arrival of its bots.setBotCommands
  vector<WireMessage> held_configs;
  std::atomic<int> config_tmp_sessions{-1};  // -1: help.getConfig is held
  std::map<string, int> answered;
  int32 date = static_cast<int32>(td::Clocks::system());

  void handle(FakeDc &fake_dc, const WireMessage &m) {
    if (m.key != "temp" && m.key != "main") {
      return;
    }
    std::lock_guard<std::mutex> guard(mutex);
    if (m.name == "bots.setBotCommands" || m.name == "messages.sendMessage") {
      arrivals[m.tag].push_back(m);
      return;
    }
    if (m.name == "help.getConfig" && config_tmp_sessions < 0) {
      held_configs.push_back(m);
      return;
    }
    string answer;
    if (m.name == "help.getConfig") {
      answer = tl_config(config_tmp_sessions, date);
    } else if (m.name == "updates.getState") {
      answer = tl_updates_state(100, 50, date);
    } else if (m.name == "updates.getDifference") {
      answer = tl_difference_empty(date, 1);
    } else if (m.name == "help.getNearestDc") {
      answer = tl_nearest_dc();
    } else if (m.name == "auth.dropTempAuthKeys") {
      answer = tl_bool_true();
    } else if (m.name == "users.getUsers") {
      vector<string> users;
      for (auto user_id : m.long_args) {
        users.push_back(tl_user(user_id));
      }
      answer = Tl().vec(users).s;
    } else {
      answer = tl_rpc_error(400, "FAKE_DC_UNSUPPORTED");
    }
    answered[m.name]++;
    fake_dc.send_result_to_session(m.session_id, m.msg_id, answer);
  }
};

TmpKey tmp_key(int slot) {
  return {"SessionProxy:2:main#" + td::to_string(slot), TMP_KEY_BASE + static_cast<uint64>(slot),
          string(256, static_cast<char>('A' + slot))};
}
vector<TmpKey> tmp_keys(int count) {
  vector<TmpKey> result;
  for (int i = 0; i < count; i++) {
    result.push_back(tmp_key(i));
  }
  return result;
}
// the slot of a main session is the index of its saved temporary key; -1 for other keys
int slot_of_key(uint64 key_id) {
  return key_id >= TMP_KEY_BASE && key_id < TMP_KEY_BASE + 100 ? static_cast<int>(key_id - TMP_KEY_BASE) : -1;
}

struct Opt {
  string name;
  char kind;  // 'b': boolean, 'i': integer, 'e': empty
  int64 value;
};

td_api::object_ptr<td_api::setOption> set_option(const Opt &opt) {
  td_api::object_ptr<td_api::OptionValue> value;
  if (opt.kind == 'b') {
    value = td_api::make_object<td_api::optionValueBoolean>(opt.value != 0);
  } else if (opt.kind == 'i') {
    value = td_api::make_object<td_api::optionValueInteger>(opt.value);
  } else {
    value = td_api::make_object<td_api::optionValueEmpty>();
  }
  return td_api::make_object<td_api::setOption>(opt.name, std::move(value));
}

struct Instance {
  string name;
  string dir;
  int client = 0;
  double start = 0;
  Server server;
  bool ready = false;
  std::map<string, uint64> requests;  // tag -> request_id
  bool closed = false;
};

// session_count < 0: reuse the database in dir, only the proxy is changed
td::unique_ptr<Instance> open_instance(Driver &driver, const string &dir, const string &name, int session_count,
                                       const vector<TmpKey> &keys, const vector<Opt> &options, int config_tmp_sessions) {
  auto instance = td::make_unique<Instance>();
  instance->name = name;
  instance->dir = dir;
  std::map<uint64, std::pair<string, string>> key_map;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    key_map[main_key_id(dc_id)] = {"main", main_key(dc_id)};
  }
  for (auto &key : keys) {
    key_map[key.id] = {"temp", key.key};
  }
  auto *server = &instance->server;
  server->config_tmp_sessions = config_tmp_sessions;
  server->dc = td::make_unique<FakeDc>(std::move(key_map));
  server->dc->set_auto_service(true);
  server->dc->set_query_handler([server](FakeDc &dc, const WireMessage &m) { server->handle(dc, m); });
  auto port = server->dc->start();
  if (session_count >= 0) {
    create_fake_db(dir, session_count, keys, port);
  } else {
    with_pmc(dir, [&](auto &pmc, auto &config) { pmc.set("proxy", serialize_proxy(port)); });
  }
  instance->start = now();
  instance->client = driver.create();
  for (auto &option : options) {
    driver.send(instance->client, set_option(option));
  }
  auto parameters = td_api::make_object<td_api::setTdlibParameters>();
  parameters->database_directory_ = dir;
  parameters->files_directory_ = dir + "/files";
  parameters->use_message_database_ = false;
  parameters->api_id_ = 1;
  parameters->api_hash_ = "0123456789abcdef0123456789abcdef";
  parameters->system_language_code_ = "en";
  parameters->device_model_ = "server";
  parameters->application_version_ = "elastic-test";
  driver.send(instance->client, std::move(parameters));
  instance->ready = driver.wait_auth_state(instance->client, td_api::authorizationStateReady::ID, 15);
  return instance;
}

void close_instance(Driver &driver, Instance &instance) {
  if (instance.closed) {
    return;
  }
  instance.closed = true;
  driver.send(instance.client, td_api::make_object<td_api::close>());
  driver.wait_auth_state(instance.client, td_api::authorizationStateClosed::ID, 15);
  instance.server.dc->stop();
  std::lock_guard<std::mutex> guard(instance.server.mutex);
  std::printf("  fake DC %s: %d connections; answered at once:", instance.name.c_str(),
              instance.server.dc->connection_count());
  for (auto &it : instance.server.answered) {
    std::printf(" %s x%d;", it.first.c_str(), it.second);
  }
  std::printf("\n");
}

bool ok_result(const td_api::object_ptr<td_api::Object> &r) {
  return r != nullptr && r->get_id() == td_api::ok::ID;
}

// a request which the fake DC holds in flight until the test answers it
void send_tag(Driver &driver, Instance &instance, const string &tag) {
  vector<td_api::object_ptr<td_api::botCommand>> commands;
  commands.push_back(td_api::make_object<td_api::botCommand>("start", "Start", false));
  instance.requests[tag] =
      driver.send(instance.client, td_api::make_object<td_api::setCommands>(nullptr, tag, std::move(commands)));
}
vector<string> make_tags(char prefix, int count) {
  vector<string> result;
  for (int i = 0; i < count; i++) {
    result.push_back(string(1, prefix) + static_cast<char>('a' + i));
  }
  return result;
}
void send_tags(Driver &driver, Instance &instance, const vector<string> &tags) {
  for (auto &tag : tags) {
    send_tag(driver, instance, tag);
  }
}

std::map<string, vector<WireMessage>> arrivals(Instance &instance) {
  std::lock_guard<std::mutex> guard(instance.server.mutex);
  return instance.server.arrivals;
}

bool wait_arrivals(Driver &driver, Instance &instance, const vector<string> &tags, double timeout = 5) {
  auto end = now() + timeout;
  while (true) {
    auto a = arrivals(instance);
    bool all = true;
    for (auto &tag : tags) {
      all &= a.count(tag) != 0;
    }
    if (all || now() > end) {
      return all;
    }
    driver.pump(0.02);
  }
}

bool wait_open_sessions(Driver &driver, Instance &instance, size_t count, double timeout = 5) {
  auto end = now() + timeout;
  while (instance.server.dc->open_sessions().size() < count && now() < end) {
    driver.pump(0.02);
  }
  return instance.server.dc->open_sessions().size() >= count;
}

// slot of each session_id seen on the wire, by its temporary key
std::map<uint64, int> session_slots(Instance &instance) {
  std::map<uint64, int> result;
  for (auto &m : instance.server.dc->messages()) {
    if (m.session_id != 0) {
      result[m.session_id] = slot_of_key(m.key_id);
    }
  }
  return result;
}

// the slots of the open sessions, e.g. "0,1,2,3"
string open_slots(Instance &instance) {
  auto slots = session_slots(instance);
  string result;
  for (auto session_id : instance.server.dc->open_sessions()) {
    if (!result.empty()) {
      result += ',';
    }
    auto it = slots.find(session_id);
    result += it == slots.end() ? string("?") : td::to_string(it->second);
  }
  return result.empty() ? string("none") : result;
}

// answers every arrival of the tags; with only_slots, only the arrivals in sessions of these slots
int answer_tags(Instance &instance, const vector<string> &tags, const std::set<int> &only_slots = {}) {
  auto a = arrivals(instance);
  int sent = 0;
  for (auto &tag : tags) {
    for (auto &m : a[tag]) {
      if (!only_slots.empty() && only_slots.count(slot_of_key(m.key_id)) == 0) {
        continue;
      }
      sent += instance.server.dc->send_result_to_session(m.session_id, m.msg_id, tl_bool_true());
    }
  }
  return sent;
}

bool wait_responses(Driver &driver, Instance &instance, const vector<string> &tags, double timeout = 5) {
  auto end = now() + timeout;
  while (true) {
    bool all = true;
    for (auto &tag : tags) {
      all &= driver.response_count(instance.requests[tag]) > 0;
    }
    if (all || now() > end) {
      return all;
    }
    driver.pump(0.02);
  }
}

struct TagStats {
  size_t arrivals = 0;           // queries received by the server, i.e. executions on a real server
  size_t resent = 0;             // tags received more than once
  size_t in_other_session = 0;   // tags received again in another session
  size_t responses = 0;          // responses to the requests
  size_t ok = 0;                 // ok responses
  size_t exactly_once = 0;       // requests with exactly one response
  std::set<uint64> sessions;     // sessions of the first arrivals
  std::map<int, int> per_slot;   // first arrivals per slot
  std::set<string> errors;
};

TagStats tag_stats(Driver &driver, Instance &instance, const vector<string> &tags) {
  TagStats s;
  auto a = arrivals(instance);
  for (auto &tag : tags) {
    auto &list = a[tag];
    s.arrivals += list.size();
    s.resent += list.size() > 1;
    std::set<uint64> sessions;
    for (auto &m : list) {
      sessions.insert(m.session_id);
    }
    s.in_other_session += sessions.size() > 1;
    if (!list.empty()) {
      s.sessions.insert(list[0].session_id);
      s.per_slot[slot_of_key(list[0].key_id)]++;
    }
    auto request_id = instance.requests[tag];
    auto count = driver.response_count(request_id);
    s.responses += count;
    s.exactly_once += count == 1;
    s.ok += driver.response_ok(request_id);
    if (count > 0 && !driver.response_ok(request_id)) {
      s.errors.insert(driver.response_error(request_id));
    }
  }
  return s;
}

string per_slot(const TagStats &s) {
  string result;
  for (auto &it : s.per_slot) {
    result += PSTRING() << (result.empty() ? "" : ", ") << "slot " << it.first << ": " << it.second;
  }
  return result;
}

void print_tags(const char *what, const TagStats &s, size_t count) {
  std::printf("  %s: %zu requests, %zu arrivals at the server, %zu resent (%zu in another session), %zu responses "
              "(%zu ok, %zu exactly once); first arrivals in %zu sessions (%s)\n",
              what, count, s.arrivals, s.resent, s.in_other_session, s.responses, s.ok, s.exactly_once,
              s.sessions.size(), per_slot(s).c_str());
  for (auto &error : s.errors) {
    std::printf("    error: %s\n", error.c_str());
  }
}

size_t created_main_sessions(Instance &instance, double since) {
  return count_log(get_log(instance.client, instance.start), {"Generate new session_id", "for main DC2"}, since);
}
size_t closed_idle_sessions(Instance &instance, double since) {
  return count_log(get_log(instance.client, instance.start), {"Close idle session"}, since);
}

bool want(const string &only, const char *scenario) {
  return only.empty() || (string(",") + only + ",").find(string(",") + scenario + ",") != string::npos;
}

vector<string> concat(std::initializer_list<vector<string>> lists) {
  vector<string> result;
  for (auto &list : lists) {
    result.insert(result.end(), list.begin(), list.end());
  }
  return result;
}

// the close time of the connections of the sessions in the slots, 0 if one of them is open
double slots_closed_at(Instance &instance, const std::set<int> &slots) {
  auto slot_map = session_slots(instance);
  double result = 0;
  for (auto &life : instance.server.dc->connection_lives()) {
    auto it = slot_map.find(life.session_id);
    if (life.session_id == 0 || it == slot_map.end() || slots.count(it->second) == 0) {
      continue;
    }
    if (life.close_time == 0) {
      return 0;
    }
    result = std::max(result, life.close_time);
  }
  return result;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 5) {
    std::printf("Usage: %s <work dir> <telegram_api.tl> <mtproto_api.tl> --mode=today|elastic [--only=T1,T2]\n",
                argv[0]);
    return 2;
  }
  string work_dir = argv[1];
  load_tl_names(argv[2], false);
  load_tl_names(argv[3], true);
  elastic_mode = string(argv[4]) == "--mode=elastic" || string(argv[4]) == "--mode=elastic-guard";
  guard_mode = string(argv[4]) == "--mode=elastic-guard";
  string only = argc > 5 && string(argv[5]).substr(0, 7) == "--only=" ? string(argv[5]).substr(7) : string();
  td::mkpath(work_dir + "/").ensure();

  td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(
      td_api::make_object<td_api::logStreamFile>(work_dir + "/tdlib.log", 1 << 30, false)));
  td::ClientManager::execute(td_api::make_object<td_api::setLogVerbosityLevel>(2));
  td::ClientManager::set_log_message_callback(2, on_log_message);
  std::printf("mode: %s\n", guard_mode     ? "elastic-guard (0004 and 0005)"
                            : elastic_mode ? "elastic (0004)"
                                           : "today (TDLib with 0001-0003)");

  Driver driver;
  auto keys4 = tmp_keys(4);

  // ------------------------------------------------------------------ T1
  if (want(only, "T1")) {
    std::printf("T1 distribution of queries over 4 main sessions; invokeWithoutUpdates on all of them (question 2)\n");
    auto inst = open_instance(driver, work_dir + "/t1", "t1", 4, keys4, {}, 4);
    bool up = wait_open_sessions(driver, *inst, 4);
    driver.pump(0.5);  // the start queries are answered, so that every session has 0 queries in flight
    auto sessions_before = inst->server.dc->open_sessions();
    auto a = make_tags('a', 8);
    send_tags(driver, *inst, a);
    bool arrived = wait_arrivals(driver, *inst, a);
    auto r = driver.call(inst->client, set_option({"xinvoke_without_updates", 'b', 1}));
    auto b = make_tags('b', 8);
    send_tags(driver, *inst, b);
    bool arrived_b = wait_arrivals(driver, *inst, b);
    auto sa = tag_stats(driver, *inst, a);
    auto sb = tag_stats(driver, *inst, b);
    size_t wrapped = 0;
    for (auto &it : arrivals(*inst)) {
      if (it.first[0] == 'b') {
        for (auto &m : it.second) {
          wrapped += m.wrap_count == 1 && !m.chain.empty() && m.chain.back() == "invokeWithoutUpdates";
        }
      }
    }
    std::printf("  open slots %s\n", open_slots(*inst).c_str());
    print_tags("before xinvoke", sa, a.size());
    print_tags("after xinvoke", sb, b.size());
    same(inst->ready && up && sessions_before.size() == 4, "4 main sessions with the saved temporary keys");
    same(arrived && sa.sessions.size() == 4 && sa.per_slot.size() == 4,
         "8 queries in flight are spread over all 4 sessions (least query_count, random among equal)");
    same(ok_result(r) && arrived_b && sb.sessions.size() == 4 && wrapped == b.size(),
         "after setOption(xinvoke_without_updates) all 8 new queries, in all 4 sessions, are wrapped once, "
         "innermost: " + str(wrapped));
    answer_tags(*inst, concat({a, b}));
    wait_responses(driver, *inst, concat({a, b}));
    auto all = tag_stats(driver, *inst, concat({a, b}));
    same(all.ok == 16 && all.exactly_once == 16 && all.arrivals == 16, "16 ok responses, each request sent once");
    driver.call(inst->client, set_option({"xinvoke_without_updates", 'e', 0}));
    close_instance(driver, *inst);
  }

  // ------------------------------------------------------------------ T2
  if (want(only, "T2")) {
    std::printf("T2 the server lowers tmp_sessions from 4 to 2 while 8 queries are in flight (question 1)\n");
    auto inst = open_instance(driver, work_dir + "/t2", "t2", 4, keys4, {}, -1);
    bool up = wait_open_sessions(driver, *inst, 4);
    auto sessions_before = inst->server.dc->open_sessions();
    auto c = make_tags('c', 8);
    send_tags(driver, *inst, c);
    bool arrived = wait_arrivals(driver, *inst, c);
    auto before = tag_stats(driver, *inst, c);
    WireMessage config;
    {
      std::lock_guard<std::mutex> guard(inst->server.mutex);
      if (!inst->server.held_configs.empty()) {
        config = inst->server.held_configs[0];
      }
      inst->server.config_tmp_sessions = 2;
    }
    auto t_change = now();
    bool config_sent =
        config.msg_id != 0 &&
        inst->server.dc->send_result_to_session(config.session_id, config.msg_id, tl_config(2, inst->server.date));
    driver.pump(2.0);
    auto created = created_main_sessions(*inst, t_change);
    auto after_change = tag_stats(driver, *inst, c);
    auto open_after = inst->server.dc->open_sessions();
    size_t old_open = 0;
    for (auto id : sessions_before) {
      old_open += open_after.count(id);
    }
    double first_resend = 0;
    for (auto &it : arrivals(*inst)) {
      if (it.second.size() > 1 && (first_resend == 0 || it.second[1].time - t_change < first_resend)) {
        first_resend = it.second[1].time - t_change;
      }
    }
    auto loaded = count_log(get_log(inst->client, inst->start), {"Loaded tmp_auth_key"}, t_change);
    std::printf("  %.3f s after the config: %zu new main sessions (%zu loaded a saved temporary key), %zu of the 4 old "
                "sessions open, open slots %s; first resend %.3f s after the config\n",
                now() - t_change, created, loaded, old_open, open_slots(*inst).c_str(), first_resend);
    print_tags("in flight, after the change", after_change, c.size());
    auto d = make_tags('d', 8);
    send_tags(driver, *inst, d);
    bool arrived_d = wait_arrivals(driver, *inst, d);
    auto sd = tag_stats(driver, *inst, d);
    print_tags("new queries", sd, d.size());
    // the queries in slots 0 and 1 first, then those in slots 2 and 3
    answer_tags(*inst, d);
    answer_tags(*inst, c, {0, 1});
    driver.pump(0.5);
    double closed_23_early = slots_closed_at(*inst, {2, 3});
    auto t_last = now();
    answer_tags(*inst, c, {2, 3});
    wait_responses(driver, *inst, concat({c, d}));
    driver.pump(0.5);
    double closed_23 = slots_closed_at(*inst, {2, 3});
    auto final_c = tag_stats(driver, *inst, c);
    auto final_d = tag_stats(driver, *inst, d);
    print_tags("in flight, final", final_c, c.size());
    std::printf("  sessions of slots 2 and 3 closed %.3f s after their last answer; open slots %s\n",
                closed_23 == 0 ? -1.0 : closed_23 - t_last, open_slots(*inst).c_str());
    same(inst->ready && up && arrived && before.sessions.size() == 4 && config_sent,
         "4 sessions, 8 queries in flight in all of them, then the held help.getConfig is answered");
    expect(true, false, created > 0, "new main sessions are created: " + str(created));
    expect(true, false, old_open == 0, "the 4 old sessions are closed at once");
    expect(true, false, after_change.in_other_session > 0,
           "queries in flight are sent again in other sessions: " + str(after_change.in_other_session) + " of 8");
    same(final_c.ok == 8 && final_c.exactly_once == 8 && final_d.ok == 8 && final_d.exactly_once == 8,
         "every request gets exactly one ok response");
    expect(false, true, arrived_d && sd.per_slot.size() == 2 && sd.per_slot.count(0) && sd.per_slot.count(1) &&
                            sd.sessions.size() == 2 && open_after.count(*sd.sessions.begin()) &&
                            sessions_before.count(*sd.sessions.begin()),
           "new queries go only to the 2 kept sessions of slots 0 and 1");
    expect(false, true, after_change.arrivals == 8 && final_c.arrivals == 8,
           "every query in flight reached the server exactly once: " + str(final_c.arrivals) + " arrivals");
    expect(false, true, closed_23_early == 0 && closed_23 != 0 && closed_idle_sessions(*inst, t_change) == 2,
           "the sessions of slots 2 and 3 stay open while their queries are in flight and close after them");
    close_instance(driver, *inst);
  }

  // ------------------------------------------------------------------ T3
  if (want(only, "T3")) {
    std::printf("T3 the server raises tmp_sessions from 2 to 4 while 4 queries are in flight (question 1)\n");
    auto inst = open_instance(driver, work_dir + "/t3", "t3", 2, keys4, {}, -1);
    bool up = wait_open_sessions(driver, *inst, 2);
    driver.pump(0.3);
    auto sessions_before = inst->server.dc->open_sessions();
    auto e = make_tags('e', 4);
    send_tags(driver, *inst, e);
    bool arrived = wait_arrivals(driver, *inst, e);
    WireMessage config;
    {
      std::lock_guard<std::mutex> guard(inst->server.mutex);
      if (!inst->server.held_configs.empty()) {
        config = inst->server.held_configs[0];
      }
      inst->server.config_tmp_sessions = 4;
    }
    auto t_change = now();
    bool config_sent =
        config.msg_id != 0 &&
        inst->server.dc->send_result_to_session(config.session_id, config.msg_id, tl_config(4, inst->server.date));
    driver.pump(2.0);
    auto created = created_main_sessions(*inst, t_change);
    auto after_change = tag_stats(driver, *inst, e);
    auto open_after = inst->server.dc->open_sessions();
    size_t old_open = 0;
    for (auto id : sessions_before) {
      old_open += open_after.count(id);
    }
    std::printf("  before: %zu sessions; after the config: %zu new main sessions, %zu of the old sessions open, "
                "open slots %s\n",
                sessions_before.size(), created, old_open, open_slots(*inst).c_str());
    print_tags("in flight, after the change", after_change, e.size());
    auto f = make_tags('f', 8);
    send_tags(driver, *inst, f);
    bool arrived_f = wait_arrivals(driver, *inst, f);
    auto sf = tag_stats(driver, *inst, f);
    print_tags("new queries", sf, f.size());
    answer_tags(*inst, concat({e, f}));
    wait_responses(driver, *inst, concat({e, f}));
    auto final_e = tag_stats(driver, *inst, e);
    print_tags("in flight, final", final_e, e.size());
    same(inst->ready && up && sessions_before.size() == 2 && arrived && config_sent,
         "2 sessions, 4 queries in flight, then help.getConfig is answered with tmp_sessions = 4");
    expect(true, false, old_open == 0, "the 2 old sessions are closed");
    expect(true, false, after_change.in_other_session > 0,
           "queries in flight are sent again in other sessions: " + str(after_change.in_other_session) + " of 4");
    expect(false, true, old_open == 2 && created == 2 && final_e.arrivals == 4,
           "the 2 old sessions are kept, 2 sessions are added, every query in flight reached the server once");
    same(arrived_f && sf.per_slot.count(2) && sf.per_slot.count(3),
         "the sessions of slots 2 and 3 get new queries (the least loaded sessions are chosen)");
    same(arrived_f && sf.sessions.size() >= 3, "new queries are spread over at least 3 sessions");
    same(final_e.ok == 4 && final_e.exactly_once == 4, "every request gets exactly one ok response");
    close_instance(driver, *inst);
  }

  // ------------------------------------------------------------------ T4
  if (want(only, "T4")) {
    std::printf("T4 xreserved_main_session_count = 2 of 4 at runtime, then empty before the drained sessions finish\n");
    auto inst = open_instance(driver, work_dir + "/t4", "t4", 4, keys4, {}, 4);
    bool up = wait_open_sessions(driver, *inst, 4);
    auto sessions_before = inst->server.dc->open_sessions();
    auto g = make_tags('g', 8);
    send_tags(driver, *inst, g);
    bool arrived = wait_arrivals(driver, *inst, g);
    auto t_change = now();
    auto r1 = driver.call(inst->client, set_option({"xreserved_main_session_count", 'i', 2}));
    driver.pump(0.5);
    auto h = make_tags('h', 4);
    send_tags(driver, *inst, h);
    bool arrived_h = wait_arrivals(driver, *inst, h);
    auto sh = tag_stats(driver, *inst, h);
    print_tags("new queries with 2 sessions reserved", sh, h.size());
    auto r2 = driver.call(inst->client, set_option({"xreserved_main_session_count", 'e', 0}));
    driver.pump(0.5);
    auto i = make_tags('i', 4);
    send_tags(driver, *inst, i);
    bool arrived_i = wait_arrivals(driver, *inst, i);
    auto si = tag_stats(driver, *inst, i);
    print_tags("new queries without the reserve", si, i.size());
    auto open_after = inst->server.dc->open_sessions();
    auto created = created_main_sessions(*inst, t_change);
    answer_tags(*inst, concat({g, h, i}));
    wait_responses(driver, *inst, concat({g, h, i}));
    auto all = tag_stats(driver, *inst, concat({g, h, i}));
    print_tags("all", all, 16);
    same(inst->ready && up && arrived && ok_result(r1) && ok_result(r2) && arrived_h && arrived_i,
         "4 sessions, 8 queries in flight, both setOption calls succeed");
    expect(false, true, sh.per_slot.size() == 2 && sh.per_slot.count(0) && sh.per_slot.count(1),
           "with 2 of 4 sessions reserved, new queries go only to slots 0 and 1");
    same(created == 0 && open_after == sessions_before,
         "no session is created or closed: the draining sessions of slots 2 and 3 are taken back: " + str(created));
    same(all.arrivals == 16 && all.ok == 16 && all.exactly_once == 16,
         "each of the 16 requests reached the server once and got one ok response");
    same(si.per_slot.count(2) + si.per_slot.count(3) > 0, "after the reserve is removed, new queries use slots 2 and 3");
    close_instance(driver, *inst);
  }

  // ------------------------------------------------------------------ T5
  if (want(only, "T5")) {
    std::printf("T5 xsingle_main_session at runtime: 4 -> 1 with queries in flight, then 1 -> 4\n");
    auto inst = open_instance(driver, work_dir + "/t5", "t5", 4, keys4, {}, 4);
    bool up = wait_open_sessions(driver, *inst, 4);
    auto j = make_tags('j', 8);
    send_tags(driver, *inst, j);
    bool arrived = wait_arrivals(driver, *inst, j);
    auto t_shrink = now();
    auto r1 = driver.call(inst->client, set_option({"xsingle_main_session", 'b', 1}));
    driver.pump(0.5);
    auto k = make_tags('k', 4);
    send_tags(driver, *inst, k);
    bool arrived_k = wait_arrivals(driver, *inst, k);
    auto sk = tag_stats(driver, *inst, k);
    print_tags("new queries after xsingle", sk, k.size());
    auto open_draining = open_slots(*inst);
    auto t_last = now();
    answer_tags(*inst, concat({j, k}), {1, 2, 3});
    driver.pump(0.5);
    double closed_123 = slots_closed_at(*inst, {1, 2, 3});
    auto open_single = inst->server.dc->open_sessions().size();
    std::printf("  open slots while draining %s; after the answers in slots 1-3: %s; closed %.3f s after them\n",
                open_draining.c_str(), open_slots(*inst).c_str(), closed_123 == 0 ? -1.0 : closed_123 - t_last);
    auto log = get_log(inst->client, inst->start);
    auto drops = count_log(log, {"Drop saved tmp_auth_key"}, t_shrink);
    size_t handshakes = 0;
    for (auto &m : inst->server.dc->messages()) {
      handshakes += m.time >= t_shrink && m.key == "none";
    }
    auto t_grow = now();
    auto r2 = driver.call(inst->client, set_option({"xsingle_main_session", 'e', 0}));
    driver.pump(1.0);
    auto created = created_main_sessions(*inst, t_grow);
    auto loaded = count_log(get_log(inst->client, inst->start), {"Loaded tmp_auth_key"}, t_grow);
    auto l = make_tags('l', 8);
    send_tags(driver, *inst, l);
    bool arrived_l = wait_arrivals(driver, *inst, l);
    auto sl = tag_stats(driver, *inst, l);
    print_tags("new queries after xsingle is cleared", sl, l.size());
    answer_tags(*inst, concat({j, k, l}));
    wait_responses(driver, *inst, concat({j, k, l}));
    auto all = tag_stats(driver, *inst, concat({j, k, l}));
    print_tags("all", all, 20);
    same(inst->ready && up && arrived && ok_result(r1) && ok_result(r2), "4 sessions, 8 queries in flight");
    expect(false, true, arrived_k && sk.per_slot.size() == 1 && sk.per_slot.count(0),
           "after xsingle new queries go only to slot 0");
    expect(false, true, closed_123 != 0 && open_single == 1 && closed_idle_sessions(*inst, t_shrink) == 3,
           "slots 1-3 close after their queries; one session stays");
    same(drops == 0 && handshakes == 0, "no saved temporary key is dropped and no new key is created");
    expect(false, true, created == 3 && loaded == 3 && arrived_l && sl.sessions.size() == 3 && !sl.per_slot.count(0),
           "clearing xsingle adds 3 sessions with their saved temporary keys; slot 0 keeps its 6 queries in flight, so "
           "the least loaded sessions, the 3 new ones, get the new queries");
    same(all.arrivals == 20 && all.ok == 20 && all.exactly_once == 20,
         "each of the 20 requests reached the server once and got one ok response");
    close_instance(driver, *inst);
  }


  // ------------------------------------------------------------------ T6
  if (want(only, "T6")) {
    std::printf("T6 chained queries (messages to one chat, invokeAfterMsg) when their session is drained: 4 -> 1\n");
    auto inst = open_instance(driver, work_dir + "/t6", "t6", 4, keys4, {}, 4);
    bool up = wait_open_sessions(driver, *inst, 4);
    driver.pump(0.5);
    vector<int64> users{1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008};
    size_t chats = 0;
    for (auto user_id : users) {
      auto r = driver.call(inst->client, td_api::make_object<td_api::getUser>(user_id));
      auto c = driver.call(inst->client, td_api::make_object<td_api::createPrivateChat>(user_id, false));
      chats += r != nullptr && r->get_id() == td_api::user::ID && c != nullptr && c->get_id() == td_api::chat::ID;
    }
    auto send_text = [&](int64 chat_id, const string &text) {
      auto content = td_api::make_object<td_api::inputMessageText>(
          td_api::make_object<td_api::formattedText>(text, vector<td_api::object_ptr<td_api::textEntity>>()), nullptr,
          false);
      driver.send(inst->client,
                  td_api::make_object<td_api::sendMessage>(chat_id, nullptr, nullptr, nullptr, nullptr,
                                                           std::move(content)));
    };
    vector<string> parents;
    vector<string> children;
    for (auto user_id : users) {
      parents.push_back("p" + td::to_string(user_id));
      children.push_back("c" + td::to_string(user_id));
      send_text(user_id, parents.back());
    }
    bool arrived = wait_arrivals(driver, *inst, parents);
    auto sp = tag_stats(driver, *inst, parents);
    print_tags("first messages", sp, parents.size());
    std::set<string> parent_in_drained;
    for (auto &it : arrivals(*inst)) {
      if (it.first[0] == 'p' && !it.second.empty() && slot_of_key(it.second[0].key_id) != 0) {
        parent_in_drained.insert(it.first.substr(1));
      }
    }
    auto r1 = driver.call(inst->client, set_option({"xsingle_main_session", 'b', 1}));
    driver.pump(0.3);
    for (auto user_id : users) {
      send_text(user_id, "c" + td::to_string(user_id));
    }
    driver.pump(0.1);
    auto cpu_before = cpu_seconds();
    driver.pump(1.0);
    auto cpu_wait = cpu_seconds() - cpu_before;
    // children whose first message is in a drained session must wait for it; the others are sent at once
    size_t early_children_of_drained = 0;
    size_t children_of_kept = 0;
    size_t invoke_after = 0;
    for (auto &it : arrivals(*inst)) {
      if (it.first[0] != 'c') {
        continue;
      }
      if (parent_in_drained.count(it.first.substr(1))) {
        early_children_of_drained += it.second.size();
      } else {
        children_of_kept += it.second.size() > 0;
        for (auto &m : it.second) {
          for (auto &w : m.chain) {
            invoke_after += w == "invokeAfterMsg";
          }
        }
      }
    }
    std::printf("  %zu of %zu first messages in drained sessions; 1 s after the second messages: %zu of their "
                "children at the server, %zu of %zu children of kept chains at the server (%zu with invokeAfterMsg); "
                "CPU time of the process in that second: %.3f s\n",
                parent_in_drained.size(), parents.size(), early_children_of_drained, children_of_kept,
                parents.size() - parent_in_drained.size(), invoke_after, cpu_wait);
    int32 pts = 101;
    int32 message_id = 1;
    for (auto &tag : parents) {
      for (auto &m : arrivals(*inst)[tag]) {
        inst->server.dc->send_result_to_session(m.session_id, m.msg_id,
                                                tl_short_sent_message(message_id++, pts++, inst->server.date));
      }
      driver.pump(0.05);
    }
    bool children_arrived = wait_arrivals(driver, *inst, children);
    for (auto &tag : children) {
      for (auto &m : arrivals(*inst)[tag]) {
        inst->server.dc->send_result_to_session(m.session_id, m.msg_id,
                                                tl_short_sent_message(message_id++, pts++, inst->server.date));
      }
      driver.pump(0.05);
    }
    driver.pump(1.0);
    auto sc = tag_stats(driver, *inst, children);
    auto sp2 = tag_stats(driver, *inst, parents);
    print_tags("second messages", sc, children.size());
    std::printf("  messages sent: %d, failed: %d; open slots %s\n", driver.sent_messages(inst->client),
                driver.failed_messages(inst->client), open_slots(*inst).c_str());
    same(inst->ready && up && chats == users.size() && arrived && ok_result(r1),
         "8 private chats, the first message to each is in flight, then xsingle_main_session is set");
    expect(false, true, early_children_of_drained == 0 && !parent_in_drained.empty(),
           "a second message whose first message is in a drained session isn't sent before the first one finishes");
    same(cpu_wait < 0.2, "the waiting messages aren't resent in a loop (CPU time < 0.2 s in 1 s)");
    same(children_arrived && sc.arrivals == children.size() && sp2.arrivals == parents.size(),
         "every message reached the server exactly once: " + str(sp2.arrivals + sc.arrivals) + " arrivals");
    expect(false, true, sc.per_slot.size() == 1 && sc.per_slot.count(0), "the second messages are sent in slot 0");
    same(driver.sent_messages(inst->client) == 16 && driver.failed_messages(inst->client) == 0,
         "all 16 messages are sent, none failed");
    close_instance(driver, *inst);
  }

  // ------------------------------------------------------------------ T7
  struct Variant {
    const char *name;
    int a_reserve;   // xreserved_main_session_count of A from its start; -1: xsingle_main_session
    int b_reserve;   // of B at its start; -1: xsingle_main_session
    bool a_shrinks;  // A sets xsingle_main_session at the cut
    bool b_follows;  // B reserves the open sessions of A while A drains
    int b_final;     // the reserve of B after A closed; -1: unchanged
  };
  const Variant variants[] = {{"cap1", -1, -1, false, false, -1},  {"half", 2, 2, false, false, -1},
                              {"n_plus_1", 0, -1, false, false, 0}, {"n_minus_1", 1, -1, false, false, 1},
                              {"elastic", 0, -1, true, true, 0}};
  for (auto &v : variants) {
    if (!want(only, "T7") && !want(only, (string("T7.") + v.name).c_str())) {
      continue;
    }
    const int N = 4;
    std::printf("T7.%s hot handover with N = %d: A at %s; B starts at %s%s%s\n", v.name, N,
                v.a_reserve < 0 ? "1 (xsingle)" : (td::to_string(N - v.a_reserve) + " (reserve " + td::to_string(v.a_reserve) + ")").c_str(),
                v.b_reserve < 0 ? "1 (xsingle)" : (td::to_string(N - v.b_reserve) + " (reserve " + td::to_string(v.b_reserve) + ")").c_str(),
                v.a_shrinks ? "; A shrinks to 1 at the cut and B reserves the open sessions of A" : "",
                v.b_final < 0 ? "; B stays" : ("; B grows to " + td::to_string(N - v.b_final) + " after A closed").c_str());
    string dir_a = work_dir + "/t7-" + v.name + "-a";
    string dir_b = work_dir + "/t7-" + v.name + "-b";
    vector<Opt> a_options;
    if (v.a_reserve < 0) {
      a_options.push_back({"xsingle_main_session", 'b', 1});
    } else if (v.a_reserve > 0) {
      a_options.push_back({"xreserved_main_session_count", 'i', v.a_reserve});
    }
    auto a = open_instance(driver, dir_a, "A", N, keys4, a_options, N);
    int a_sessions = v.a_reserve < 0 ? 1 : N - v.a_reserve;
    // offline limitation: a single main session is named without "#0" and never loads a saved temporary key, and the
    // fake DC can't create a new one, so it sends nothing
    bool offline_single = v.a_reserve < 0;
    bool a_up = offline_single ? true : wait_open_sessions(driver, *a, static_cast<size_t>(a_sessions));
    driver.pump(0.5);
    auto m = make_tags('m', 8);
    send_tags(driver, *a, m);
    bool a_arrived = offline_single ? true : wait_arrivals(driver, *a, m);
    // drain groups: the queries of one slot, highest slot first
    std::map<int, vector<string>, std::greater<int>> groups;
    for (auto &it : arrivals(*a)) {
      groups[slot_of_key(it.second[0].key_id)].push_back(it.first);
    }
    auto group_it = groups.begin();
    if (v.a_shrinks && group_it != groups.end()) {  // one idle session of A at the cut, so that B may start at once
      answer_tags(*a, group_it->second);
      ++group_it;
      driver.pump(0.1);
    }
    // the cut
    auto t_cut = now();
    driver.call(a->client, set_option({"xkeep_temp_auth_keys", 'b', 1}));
    driver.call(a->client, set_option({"xinvoke_without_updates", 'b', 1}));
    if (v.a_shrinks) {
      driver.call(a->client, set_option({"xsingle_main_session", 'b', 1}));
    }
    driver.call(a->client, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()));
    td::rmrf(dir_b).ignore();
    td::mkpath(dir_b + "/").ensure();
    td::write_file(dir_b + "/td.binlog", td::read_file_str(dir_a + "/td.binlog").move_as_ok()).ensure();
    vector<Opt> b_options{{"xkeep_temp_auth_keys", 'b', 1}, {"xinvoke_without_updates", 'e', 0}};
    if (v.b_reserve < 0) {
      b_options.push_back({"xsingle_main_session", 'b', 1});
    } else {
      b_options.push_back({"xsingle_main_session", 'e', 0});
      b_options.push_back({"xreserved_main_session_count", 'i', v.b_reserve});
    }
    auto b = open_instance(driver, dir_b, "B", -1, keys4, b_options, N);
    std::printf("  cut and start of B took %.3f s; A: %zu requests in flight in %zu slots\n", now() - t_cut,
                m.size(), groups.size());
    int b_reserve = v.b_reserve < 0 ? N - 1 : v.b_reserve;
    bool b_single = v.b_reserve < 0;
    double next_answer = now() + 0.3;
    bool a_done = group_it == groups.end();
    double t_a_closed = 0;
    double t_b_final = 0;
    size_t max_sum = 0;
    size_t key_overlaps = 0;
    double b_session_seconds = 0;
    double last_sample = now();
    string timeline;
    string last_state;
    auto t_end = now() + 4.0;
    while (now() < t_end) {
      driver.pump(0.02);
      auto t = now();
      if (!a_done && t >= next_answer) {
        answer_tags(*a, group_it->second);
        ++group_it;
        next_answer = t + 0.3;
        a_done = group_it == groups.end();
      }
      if (a_done && t_a_closed == 0 && wait_responses(driver, *a, m, 0)) {
        driver.pump(0.05);
        close_instance(driver, *a);
        t_a_closed = now();
      }
      size_t a_open = a->closed ? 0 : (offline_single ? 1 : a->server.dc->open_sessions().size());
      size_t b_open = created_main_sessions(*b, b->start) - closed_idle_sessions(*b, b->start);
      // B grows when A closed, or follows A; the test reads the open sessions of A from the fake DC of A
      int want_reserve = b_reserve;
      if (t_a_closed != 0 && v.b_final >= 0) {
        want_reserve = v.b_final;
      } else if (v.b_follows) {
        want_reserve = std::min(b_reserve, static_cast<int>(a_open));
      }
      if (want_reserve != b_reserve || (b_single && t_a_closed != 0 && v.b_final >= 0)) {
        if (want_reserve == 0) {
          driver.call(b->client, set_option({"xreserved_main_session_count", 'e', 0}));
        } else {
          driver.call(b->client, set_option({"xreserved_main_session_count", 'i', want_reserve}));
        }
        if (b_single) {
          driver.call(b->client, set_option({"xsingle_main_session", 'e', 0}));
          b_single = false;
        }
        b_reserve = want_reserve;
        if (t_a_closed != 0) {
          t_b_final = now();
        }
      }
      // temporary keys used at the same time by an open session of A and by B
      if (!a->closed) {
        std::set<uint64> a_keys;
        auto a_slots = session_slots(*a);
        for (auto session_id : a->server.dc->open_sessions()) {
          a_keys.insert(TMP_KEY_BASE + static_cast<uint64>(a_slots[session_id]));
        }
        auto b_slots = session_slots(*b);
        for (auto session_id : b->server.dc->open_sessions()) {
          key_overlaps += a_keys.count(TMP_KEY_BASE + static_cast<uint64>(b_slots[session_id])) != 0;
        }
      }
      max_sum = std::max(max_sum, a_open + b_open);
      if (t_a_closed == 0) {
        b_session_seconds += static_cast<double>(b_open) * (t - last_sample);
      }
      last_sample = t;
      string state = PSTRING() << "A " << a_open << " + B " << b_open << " = " << (a_open + b_open);
      if (state != last_state) {
        timeline += PSTRING() << "    +" << td::StringBuilder::FixedDouble(t - t_cut, 2) << " s: " << state << "\n";
        last_state = state;
      }
      if (t_a_closed != 0 && t > t_a_closed + 1.0) {
        break;
      }
    }
    if (v.b_final >= 0) {
      driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e', 0}));
    }
    driver.pump(0.3);
    std::printf("  sessions over time (A: open sessions at its fake DC; B: sessions created - closed):\n%s",
                timeline.c_str());
    auto sm = tag_stats(driver, *a, m);
    print_tags("in flight in A", sm, m.size());
    auto b_log = get_log(b->client, b->start);
    auto b_loaded = count_log(b_log, {"Loaded tmp_auth_key"});
    auto b_dropped = count_log(b_log, {"Drop saved tmp_auth_key"});
    size_t b_final_sessions = created_main_sessions(*b, b->start) - closed_idle_sessions(*b, b->start);
    double drain = t_a_closed == 0 ? -1 : t_a_closed - t_cut;
    std::printf("  A closed %.2f s after the cut; B: %zu main sessions at the end, %.2f session-seconds until A "
                "closed (mean %.2f sessions), its final size %.2f s after the cut; B loaded %zu saved temporary keys "
                "(of A), dropped %zu; key overlaps with open sessions of A: %zu samples; max A + B = %zu\n",
                drain, b_final_sessions, b_session_seconds, drain > 0 ? b_session_seconds / drain : 0.0,
                t_b_final == 0 ? -1.0 : t_b_final - t_cut,
                b_loaded, b_dropped, key_overlaps, max_sum);
    same(a->ready && a_up && a_arrived && b->ready, "A is up with 8 requests in flight; B starts from the copy");
    if (offline_single) {
      std::printf("  (offline limitation: the single sessions can't get a temporary key, so A's requests aren't sent)\n");
    } else {
      same(sm.arrivals == 8 && sm.ok == 8 && sm.exactly_once == 8,
           "A's requests in flight finish in A: each reached the server once and got one ok response");
    }
    size_t expected_final = static_cast<size_t>(v.b_final < 0 ? (v.b_reserve < 0 ? 1 : N - v.b_reserve) : N - v.b_final);
    if (v.b_final >= 0 || v.b_follows) {
      expect(false, true, b_final_sessions == expected_final, "B grows to " + str(expected_final) + " sessions");
    } else {
      bool uses_reserve = v.a_reserve > 0 || v.b_reserve > 0;  // the option doesn't exist in today's TDLib
      expect(!uses_reserve, true, b_final_sessions == expected_final, "B keeps " + str(expected_final) + " sessions");
    }
    if (v.a_shrinks) {
      expect(false, true, max_sum <= static_cast<size_t>(N), "A + B <= N at every sample");
    } else if (string(v.name) == "n_plus_1") {
      same(max_sum == static_cast<size_t>(N + 1), "A + B = N + 1 while A drains");
    } else {
      bool uses_reserve = v.a_reserve > 0 || v.b_reserve > 0;
      expect(!uses_reserve, true, max_sum <= static_cast<size_t>(N), "A + B <= N at every sample");
    }
    // B opens sessions named #i, whose temporary keys are saved in the copied database, while A is alive
    bool concurrent = v.b_reserve > 0 || v.b_follows;
    expect3(v.b_reserve > 0, concurrent, false, key_overlaps > 0,
            "B uses a saved temporary key of an open session of A at the same time (forbidden by the docs)");
    if (concurrent) {
      expect3(v.b_reserve > 0, true, false, b_loaded > 0, "B loads saved temporary keys while A is alive");
      expect3(false, false, true, b_dropped > 0, "B drops the saved temporary keys and creates its own");
    }
    close_instance(driver, *b);
    if (!a->closed) {
      close_instance(driver, *a);
    }
  }

  std::printf("checks: %d passed, %d failed\n", checks_passed, checks_failed);
  std::printf("%s (mode %s)\n", checks_failed == 0 ? "ALL OK" : "FAILED",
              guard_mode ? "elastic-guard" : elastic_mode ? "elastic" : "today");
  std::fflush(stdout);
  std::_Exit(checks_failed == 0 ? 0 : 1);
}

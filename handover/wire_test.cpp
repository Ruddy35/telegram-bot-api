// Offline end-to-end test of td-patch 0003 (hot handover sessions) through the real TDLib code, without network.
//
// A fake DC listens as a local SOCKS5 proxy. The proxy is written into the database of a TDLib instance together
// with fake permanent keys (as test/restart/fake_auth.cpp does) and, optionally, the option session_count and saved
// temporary keys. The fake DC decodes the obfuscated transport, decrypts every MTProto message with the known keys
// and records the chain of wrappers of each query. It never answers, so nothing checked here depends on a server:
// only what TDLib sends and logs. Run it twice: linked with the patched libtdcore all checks must pass; linked with
// the unpatched one (--expect-unpatched) all baseline checks must pass and all checks of the patch must fail.
//
// Usage: wire_test <work dir> <path to telegram_api.tl> <path to mtproto_api.tl> [--expect-unpatched]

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

  void send(int client, td_api::object_ptr<td_api::Function> f) {
    client_manager_.send(client, next_request_id_++, std::move(f));
  }

  td_api::object_ptr<td_api::Object> call(int client, td_api::object_ptr<td_api::Function> f, double timeout = 10) {
    auto request_id = next_request_id_++;
    client_manager_.send(client, request_id, std::move(f));
    auto end = now() + timeout;
    while (now() < end) {
      pump(0.02);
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
      auto response = client_manager_.receive(0.01);
      if (response.object == nullptr) {
        continue;
      }
      if (response.request_id != 0) {
        responses_[response.request_id] = std::move(response.object);
      } else if (response.object->get_id() == td_api::updateAuthorizationState::ID) {
        auto &update = static_cast<td_api::updateAuthorizationState &>(*response.object);
        auth_state_[response.client_id] = update.authorization_state_->get_id();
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

 private:
  td::ClientManager client_manager_;
  uint64 next_request_id_ = 1;
  std::map<uint64, td_api::object_ptr<td_api::Object>> responses_;
  std::map<int, int32> auth_state_;
};

// ---------------------------------------------------------------- checks
bool expect_unpatched = false;
int baseline_failed = 0;
int patch_failed = 0;
int patch_passed = 0;
int baseline_passed = 0;

// kind 'B': baseline, true with and without the patch; kind 'P': true only with the patch
void check(char kind, bool ok, const string &text) {
  if (kind == 'B') {
    ok ? baseline_passed++ : baseline_failed++;
  } else {
    ok ? patch_passed++ : patch_failed++;
  }
  std::printf("  [%c] %s  %s\n", kind, ok ? "PASS" : "FAIL", text.c_str());
}

string str(size_t x) {
  return td::to_string(x);
}

td_api::object_ptr<td_api::setOption> set_bool(const string &name, bool value) {
  return td_api::make_object<td_api::setOption>(name, td_api::make_object<td_api::optionValueBoolean>(value));
}
td_api::object_ptr<td_api::setOption> set_empty(const string &name) {
  return td_api::make_object<td_api::setOption>(name, td_api::make_object<td_api::optionValueEmpty>());
}

string option_value(Driver &driver, int client, const string &name) {
  auto r = driver.call(client, td_api::make_object<td_api::getOption>(name));
  if (r == nullptr) {
    return "timeout";
  }
  switch (r->get_id()) {
    case td_api::optionValueBoolean::ID:
      return static_cast<td_api::optionValueBoolean &>(*r).value_ ? "true" : "false";
    case td_api::optionValueInteger::ID:
      return td::to_string(static_cast<td_api::optionValueInteger &>(*r).value_);
    case td_api::optionValueEmpty::ID:
      return "empty";
    default:
      return "other";
  }
}

// a large compressible query, which TDLib sends as gzip_packed: bots.setBotCommands with 100 commands
td_api::object_ptr<td_api::setCommands> big_query() {
  vector<td_api::object_ptr<td_api::botCommand>> commands;
  for (int i = 0; i < 100; i++) {
    commands.push_back(td_api::make_object<td_api::botCommand>(PSTRING() << "command" << i,
                                                               string(200, static_cast<char>('a' + i % 26)), false));
  }
  return td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands));
}

using Options = vector<std::pair<string, int>>;

struct Instance {
  string name;
  string dir;
  int client = 0;
  double start = 0;
  td::unique_ptr<FakeDc> dc;
  bool ready = false;
};

Instance open_instance(Driver &driver, const string &work_dir, const string &name, int session_count,
                       const vector<TmpKey> &tmp_keys, const Options &options, bool create_db = true,
                       const string &reuse_dir = string()) {
  Instance instance;
  instance.name = name;
  instance.dir = reuse_dir.empty() ? work_dir + "/" + name : reuse_dir;
  std::map<uint64, std::pair<string, string>> keys;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    keys[main_key_id(dc_id)] = {"main", main_key(dc_id)};
  }
  for (auto &tmp_key : tmp_keys) {
    keys[tmp_key.id] = {"temp", tmp_key.key};
  }
  instance.dc = td::make_unique<FakeDc>(std::move(keys));
  auto port = instance.dc->start();
  if (create_db) {
    create_fake_db(instance.dir, session_count, tmp_keys, port);
  } else {
    with_pmc(instance.dir, [&](auto &pmc, auto &config) { pmc.set("proxy", serialize_proxy(port)); });
  }
  instance.start = now();
  instance.client = driver.create();
  for (auto &option : options) {  // value: 1 - true, 0 - false, -1 - empty
    driver.send(instance.client,
                option.second < 0 ? set_empty(option.first) : set_bool(option.first, option.second > 0));
  }
  auto parameters = td_api::make_object<td_api::setTdlibParameters>();
  parameters->database_directory_ = instance.dir;
  parameters->files_directory_ = instance.dir + "/files";
  parameters->use_message_database_ = false;
  parameters->api_id_ = 1;
  parameters->api_hash_ = "0123456789abcdef0123456789abcdef";
  parameters->system_language_code_ = "en";
  parameters->device_model_ = "server";
  parameters->application_version_ = "wire-test";
  driver.send(instance.client, std::move(parameters));
  instance.ready = driver.wait_auth_state(instance.client, td_api::authorizationStateReady::ID, 15);
  return instance;
}

void close_instance(Driver &driver, Instance &instance) {
  driver.send(instance.client, td_api::make_object<td_api::close>());
  driver.wait_auth_state(instance.client, td_api::authorizationStateClosed::ID, 15);
  instance.dc->stop();
  std::map<string, int> counts;  // what the fake DC received, for the log of the test
  for (auto &m : instance.dc->messages()) {
    counts[m.key + (m.is_query ? " query " : " ") + m.name + (m.wrap_count > 0 ? " (wrapped)" : "")]++;
  }
  std::printf("  fake DC: %d connections;", instance.dc->connection_count());
  for (auto &it : counts) {
    std::printf(" %s x%d;", it.first.c_str(), it.second);
  }
  std::printf("\n");
}

struct WireStats {
  size_t queries = 0;
  size_t wrapped_once = 0;
  size_t wrapped_twice = 0;
  size_t wrapper_not_innermost = 0;
  size_t gzip_inside_wrapper = 0;
  size_t parse_errors = 0;
  size_t main_key_queries = 0;
  size_t temp_key_queries = 0;
  std::set<string> names;
  std::set<string> wrapped_names;
  std::set<string> unwrapped_names;
};

WireStats stats(const vector<WireMessage> &messages, double since = 0, double until = 1e100, int min_connection = 0) {
  WireStats s;
  for (auto &m : messages) {
    if (!m.is_query || m.time < since || m.time > until || m.connection < min_connection) {
      continue;
    }
    s.queries++;
    s.parse_errors += m.parse_error;
    s.main_key_queries += m.key == "main";
    s.temp_key_queries += m.key == "temp";
    s.names.insert(m.name);
    if (m.wrap_count == 1) {
      s.wrapped_once++;
      s.wrapped_names.insert(m.name);
      // the wrapper is applied to the query itself, inside invokeWithLayer, initConnection and invokeAfterMsg
      if (m.chain.empty() || m.chain.back() != "invokeWithoutUpdates") {
        s.wrapper_not_innermost++;
      }
      bool after_wrapper = false;
      for (auto &c : m.chain) {
        after_wrapper |= c == "invokeWithoutUpdates";
        s.gzip_inside_wrapper += after_wrapper && c == "gzip_packed";
      }
    } else if (m.wrap_count > 1) {
      s.wrapped_twice++;
    } else {
      s.unwrapped_names.insert(m.name);
    }
  }
  return s;
}

string join(const std::set<string> &names) {
  string result;
  for (auto &name : names) {
    if (!result.empty()) {
      result += ',';
    }
    result += name;
  }
  return result;
}

bool has_query(const vector<WireMessage> &messages, const string &name, int wrap_count, bool gzipped,
               double since = 0) {
  for (auto &m : messages) {
    if (m.is_query && m.time >= since && m.name == name && m.wrap_count == wrap_count) {
      bool has_gzip = false;
      for (auto &c : m.chain) {
        has_gzip |= c == "gzip_packed";
      }
      if (has_gzip == gzipped) {
        return true;
      }
    }
  }
  return false;
}

vector<TmpKey> tmp_keys_for(std::initializer_list<const char *> names, uint64 base_id) {
  vector<TmpKey> result;
  for (auto name : names) {
    result.push_back({name, base_id++, string(256, static_cast<char>('A' + (base_id % 26)))});
  }
  return result;
}

const char *GENERATE = "Generate new session_id";

// waits until the fake DC receives a query with the name after the time
const WireMessage *wait_query(Driver &driver, FakeDc &dc, vector<WireMessage> &storage, const string &name,
                              double since, double timeout = 10) {
  auto end = now() + timeout;
  while (now() < end) {
    storage = dc.messages();
    for (auto &m : storage) {
      if (m.is_query && m.name == name && m.time >= since) {
        return &m;
      }
    }
    driver.pump(0.02);
  }
  return nullptr;
}

// the saved state in a byte copy of td.binlog of a running instance, as a new instance would see it
std::pair<string, string> copied_state(const string &dir, const string &copy_dir) {
  td::rmrf(copy_dir).ignore();
  td::mkpath(copy_dir + "/").ensure();
  auto data = td::read_file_str(dir + "/td.binlog").move_as_ok();
  td::write_file(copy_dir + "/td.binlog", data).ensure();
  std::pair<string, string> result;
  with_pmc(copy_dir, [&](auto &pmc, auto &config) {
    result.first = pmc.get("updates.pts");
    result.second = pmc.get("updates.qts");
  });
  return result;
}

bool want(const char *scenario) {  // WIRE_TEST_ONLY=S1,S3 runs only these scenarios
  const char *only = std::getenv("WIRE_TEST_ONLY");
  if (only == nullptr || *only == 0) {
    return true;
  }
  return (string(",") + only + ",").find(string(",") + scenario + ",") != string::npos;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 4) {
    std::printf("Usage: %s <work dir> <telegram_api.tl> <mtproto_api.tl> [--expect-unpatched]\n", argv[0]);
    return 2;
  }
  string work_dir = argv[1];
  load_tl_names(argv[2], false);
  load_tl_names(argv[3], true);
  expect_unpatched = argc > 4 && string(argv[4]) == "--expect-unpatched";
  td::mkpath(work_dir + "/").ensure();

  td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(
      td_api::make_object<td_api::logStreamFile>(work_dir + "/tdlib.log", 1 << 30, false)));
  td::ClientManager::execute(td_api::make_object<td_api::setLogVerbosityLevel>(2));
  td::ClientManager::set_log_message_callback(2, on_log_message);

  Driver driver;
  auto main_dc_temp_names = {"SessionProxy:2:main#0", "SessionProxy:2:main#1", "SessionProxy:2:main#2",
                             "SessionProxy:2:main#3"};

  // ------------------------------------------------------------------ S1
  if (want("S1")) {
    std::printf("S1 control: no x-options, session_count unset\n");
    auto inst = open_instance(driver, work_dir, "s1", 0, {}, {});
    driver.pump(2.0);
    driver.send(inst.client, big_query());
    driver.send(inst.client, td_api::make_object<td_api::testNetwork>());
    driver.pump(3.0);
    close_instance(driver, inst);
    auto wire = inst.dc->messages();
    auto log = get_log(inst.client, inst.start);
    auto s = stats(wire);
    check('B', inst.ready, "the instance is authorized from the fake database");
    check('B', s.queries >= 3 && s.parse_errors == 0,
          "queries are decrypted with the fake keys: " + str(s.queries) + " (" + join(s.names) + ")");
    check('B', s.wrapped_once + s.wrapped_twice == 0, "no query is wrapped in invokeWithoutUpdates");
    check('B', has_query(wire, "bots.setBotCommands", 0, true), "the large query is sent as gzip_packed");
    check('B', count_log(log, {GENERATE, "for main DC2"}) == 1 && count_log(log, {GENERATE, "temp"}) == 0,
          "one main session on the main DC, without temporary keys");
    check('B', count_log(log, {"[session_count:"}) == 0, "no session_count warning");
  }

  // ------------------------------------------------------------------ S2
  Options wrap_options{{"xinvoke_without_updates", 1}};
  string s2_dir;
  if (want("S2")) {
    std::printf("S2 xinvoke_without_updates=true before setTdlibParameters\n");
    auto inst = open_instance(driver, work_dir, "s2", 0, {}, wrap_options);
    s2_dir = inst.dir;
    driver.pump(2.0);
    driver.send(inst.client, big_query());
    driver.send(inst.client, td_api::make_object<td_api::testNetwork>());
    driver.pump(3.0);
    auto value = option_value(driver, inst.client, "xinvoke_without_updates");
    close_instance(driver, inst);
    auto wire = inst.dc->messages();
    auto s = stats(wire);
    check('B', inst.ready && s.queries >= 3 && s.parse_errors == 0,
          "queries are decrypted: " + str(s.queries) + " (" + join(s.names) + ")");
    check('B', value == "true", "getOption returns the x-option: " + value);
    check('P', s.queries > 0 && s.wrapped_once == s.queries,
          "every query is wrapped exactly once: " + str(s.wrapped_once) + "/" + str(s.queries) +
              ", unwrapped: " + join(s.unwrapped_names));
    check('B', s.wrapped_twice == 0 && s.wrapper_not_innermost == 0 && s.gzip_inside_wrapper == 0,
          "no double wrapping; the wrapper is innermost, directly around the query; nothing gzipped inside it");
    check('P', has_query(wire, "bots.setBotCommands", 1, false),
          "the large query is sent uncompressed inside invokeWithoutUpdates");
    check('P', has_query(wire, "updates.getState", 1, false) || has_query(wire, "updates.getDifference", 1, false),
          "updates.getState/getDifference are wrapped too");
  }

  // ------------------------------------------------------------------ S3
  if (want("S3")) {
    std::printf("S3 retirement at runtime: setOption, then setNetworkType(None) and (Other)\n");
    auto inst = open_instance(driver, work_dir, "s3", 0, {}, {});
    driver.pump(3.0);
    auto connections_before = inst.dc->connection_count();
    auto t_request = now();
    auto r = driver.call(inst.client, set_bool("xinvoke_without_updates", true));
    auto t_ok = now();
    driver.call(inst.client,
                td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeNone>()));
    driver.pump(0.5);
    driver.call(inst.client,
                td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeOther>()));
    driver.send(inst.client, big_query());
    driver.send(inst.client, td_api::make_object<td_api::testNetwork>());
    driver.pump(4.0);
    close_instance(driver, inst);
    auto wire = inst.dc->messages();
    auto before = stats(wire, 0, t_request);
    auto after = stats(wire, t_ok);
    auto new_connections = stats(wire, t_ok, 1e100, connections_before + 1);
    check('B', inst.ready && r != nullptr && r->get_id() == td_api::ok::ID, "setOption succeeded at runtime");
    check('B', before.queries > 0 && before.wrapped_once == 0,
          "before the option: " + str(before.queries) + " queries, none wrapped");
    check('B', new_connections.queries > 0,
          "queries are sent on new connections after the network toggle: " + str(new_connections.queries));
    check('P', after.queries > 0 && after.wrapped_once == after.queries && after.wrapped_twice == 0,
          "after the option every query is wrapped exactly once: " + str(after.wrapped_once) + "/" +
              str(after.queries) + ", unwrapped: " + join(after.unwrapped_names));
    // queries sent before the toggle and never answered are asked about with msgs_state_req, not sent again
    size_t state_requests = 0;
    for (auto &m : wire) {
      state_requests += m.time >= t_ok && m.name == "msgs_state_req";
    }
    check('B', after.names.count("updates.getState") == 0 && state_requests > 0,
          "an unanswered query isn't resent after the reconnection; msgs_state_req is sent instead: " +
              str(state_requests));
  }

  // ------------------------------------------------------------------ S4
  Options single_options{{"xsingle_main_session", 1}};
  if (want("S4")) {
    std::printf("S4 control: session_count=4 without x-options\n");
    auto inst = open_instance(driver, work_dir, "s4c", 4, {}, {});
    driver.pump(3.0);
    auto value = option_value(driver, inst.client, "session_count");
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    check('B', value == "4", "getOption(session_count) = " + value);
    check('B', count_log(log, {"[session_count:4]"}) >= 1, "TDLib warns about 4 main sessions");
    check('B', count_log(log, {GENERATE, "temp", "for main DC2"}) == 4,
          "4 main sessions on the main DC with temporary keys: " + str(count_log(log, {GENERATE, "for main DC2"})));
  }
  if (want("S5")) {
    std::printf("S5 xsingle_main_session=true, session_count=4\n");
    auto inst = open_instance(driver, work_dir, "s5", 4, {}, single_options);
    driver.pump(3.0);
    auto value = option_value(driver, inst.client, "session_count");
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    auto wire = inst.dc->messages();
    auto s = stats(wire);
    check('B', inst.ready && value == "4",
          "getOption(session_count) still returns the server value for the guard: " + value);
    check('P', count_log(log, {"[session_count:"}) == 0, "no session_count warning");
    check('P', count_log(log, {GENERATE, "for main DC2"}) == 1,
          "exactly one main session on the main DC: " + str(count_log(log, {GENERATE, "for main DC2"})));
    check('B', count_log(log, {GENERATE, "temp", "for main DC2"}) == count_log(log, {GENERATE, "for main DC2"}),
          "perfect forward secrecy stays on: every main session uses a temporary key");
    check('B', s.main_key_queries == 0, "no query is sent with the permanent key: " + str(s.main_key_queries));
  }

  // ------------------------------------------------------------------ S6, S7: TempAuthKeyWatchdog
  if (want("S6")) {
    std::printf("S6 control: 4 saved bound temporary keys, no x-options: the watchdog drops other keys\n");
    auto keys = tmp_keys_for(main_dc_temp_names, 0x7000000001);
    auto inst = open_instance(driver, work_dir, "s6", 4, keys, {});
    auto t_ready = now();
    driver.pump(4.0);
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    auto wire = inst.dc->messages();
    bool drop_on_wire = false;
    std::set<int64> except;
    for (auto &m : wire) {
      if (m.name == "auth.dropTempAuthKeys" && m.key == "temp") {
        drop_on_wire = true;
        except.insert(m.long_args.begin(), m.long_args.end());
      }
    }
    std::set<int64> expected;
    for (auto &k : keys) {
      expected.insert(static_cast<int64>(k.id));
    }
    check('B', count_log(log, {"Loaded tmp_auth_key"}) == 4, "the 4 saved temporary keys are loaded");
    check('B', count_log(log, {"Start auth_dropTempAuthKeys"}, t_ready - 15, t_ready + 3) >= 1,
          "the watchdog starts auth.dropTempAuthKeys within 3 s");
    check('B', drop_on_wire && except == expected,
          "auth.dropTempAuthKeys is sent with the temporary key, except exactly the 4 main keys");
  }
  if (want("S7")) {
    std::printf("S7 xkeep_temp_auth_keys=true: the watchdog postpones auth.dropTempAuthKeys until it is cleared\n");
    auto keys = tmp_keys_for(main_dc_temp_names, 0x7100000001);
    Options keep_options{{"xkeep_temp_auth_keys", 1}};
    auto inst = open_instance(driver, work_dir, "s7", 4, keys, keep_options);
    driver.pump(12.0);
    auto t_clear = now();
    driver.call(inst.client, set_empty("xkeep_temp_auth_keys"));
    driver.pump(7.0);
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    auto wire = inst.dc->messages();
    size_t drops_before = 0;
    size_t drops_after = 0;
    double first_drop_after = 0;
    for (auto &m : wire) {
      if (m.name == "auth.dropTempAuthKeys") {
        if (m.time < t_clear) {
          drops_before++;
        } else {
          drops_after++;
          if (first_drop_after == 0) {
            first_drop_after = m.time - t_clear;
          }
        }
      }
    }
    auto s = stats(wire, 0, t_clear);
    check('B', inst.ready && count_log(log, {"Loaded tmp_auth_key"}) == 4 && s.temp_key_queries > 0,
          "the saved keys are loaded and used: " + str(s.temp_key_queries) + " queries with temporary keys");
    check('P', count_log(log, {"Start auth_dropTempAuthKeys"}, 0, t_clear) == 0 && drops_before == 0,
          "no auth.dropTempAuthKeys during 12 s while the option is set");
    check('P',
          count_log(log, {"Start auth_dropTempAuthKeys"}, t_clear) >= 1 && drops_after >= 1 && first_drop_after < 6.0,
          "after the option is cleared it is sent within " + td::to_string(first_drop_after) + " s (limit 6 s)");
  }

  // ------------------------------------------------------------------ S8: saved keys and a single main session
  if (want("S8")) {
    std::printf("S8 xsingle_main_session=true with saved keys of 4 sessions and of a single session\n");
    auto keys = tmp_keys_for({"SessionProxy:2:main", "SessionProxy:2:main#0", "SessionProxy:2:main#1",
                              "SessionProxy:2:main#2", "SessionProxy:2:main#3"},
                             0x7200000001);
    auto inst = open_instance(driver, work_dir, "s8", 4, keys, single_options);
    driver.pump(3.0);
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    auto s = stats(inst.dc->messages());
    auto saved = read_pmc(inst.dir, "tmp_authSessionProxy:2:main");
    check('P', count_log(log, {"Loaded tmp_auth_key"}) == 0, "no saved temporary key is used");
    // td-patch 0003 of the server branch at 29e2b8f: the single session is main session #0 of the bot, whose key
    // isn't loaded while xsingle_main_session is set (td-patch 0004); no session has the name without a number
    auto saved0 = read_pmc(inst.dir, "tmp_authSessionProxy:2:main#0");
    check('P', count_log(log, {"Drop saved tmp_auth_key"}) == 0 && !saved.empty() && !saved0.empty(),
          "the single session is main session #0, which neither loads nor drops the saved keys");
    check('P', count_log(log, {GENERATE, "temp auth key 0 for main DC2"}) == 1,
          "the single main session starts without a temporary key, so it creates its own");
    check('P', s.temp_key_queries == 0, "no query is sent with a saved temporary key");
  }

  // ------------------------------------------------------------------ S9: persistence of x-options
  if (want("S9")) {
    std::printf("S9 x-options are persistent: reopen the database of S2 without and with resetting the option\n");
    auto inst = open_instance(driver, work_dir, "s9", 0, {}, {}, false, s2_dir);
    driver.pump(2.0);
    driver.send(inst.client, td_api::make_object<td_api::testNetwork>());
    driver.pump(2.0);
    auto value = option_value(driver, inst.client, "xinvoke_without_updates");
    close_instance(driver, inst);
    auto s = stats(inst.dc->messages());
    check('B', value == "true", "the option set in S2 is still set after a restart: " + value);
    check('P', s.queries > 0 && s.wrapped_once == s.queries,
          "so the reopened instance still wraps its queries: " + str(s.wrapped_once) + "/" + str(s.queries));

    Options reset{{"xinvoke_without_updates", -1}};
    auto inst2 = open_instance(driver, work_dir, "s9b", 0, {}, reset, false, s2_dir);
    driver.pump(2.0);
    driver.send(inst2.client, td_api::make_object<td_api::testNetwork>());
    driver.pump(2.0);
    close_instance(driver, inst2);
    auto s2 = stats(inst2.dc->messages());
    check('B', s2.queries > 0 && s2.wrapped_once == 0,
          "after setOption(empty) before setTdlibParameters nothing is wrapped: " + str(s2.queries) + " queries");
  }

  // ------------------------------------------------------------------ S10: the saved state of a retired instance
  if (want("S10")) {
    std::printf("S10 retirement freezes the saved state and caps the acknowledged QTS (the fake DC answers)\n");
    string dir = work_dir + "/s10";
    auto date = static_cast<int32>(td::Clocks::system());
    // a database with an update state, so that the instance starts with getDifference
    create_fake_db(dir, 0, {}, 1);  // the real port of the fake DC is set by open_instance
    with_pmc(dir, [&](auto &pmc, auto &config) {
      pmc.set("updates.pts", "100");
      pmc.set("updates.qts", "50");
      pmc.set("updates.date", td::to_string(date - 10));
    });
    auto inst = open_instance(driver, work_dir, "s10", 0, {}, {}, false, dir);
    auto &dc = *inst.dc;
    vector<WireMessage> wire;
    auto *first = wait_query(driver, dc, wire, "updates.getDifference", 0);
    bool first_ok = first != nullptr && first->int_args.size() == 3 && first->int_args[0] == 100 &&
                    first->int_args[2] == 50;
    check('B', inst.ready && first_ok, "the instance starts with updates.getDifference(pts = 100, qts = 50)");
    int connection = first != nullptr ? first->connection : 0;  // the pointer is invalidated by the next wait_query
    bool answered = first != nullptr && dc.send_result(connection, first->msg_id, tl_difference_empty(date, 1));
    driver.pump(0.3);
    int pushed = 0;
    auto push = [&](const string &body) {
      pushed += dc.send_push(connection, body);
    };
    // applied and saved before the retirement
    push(tl_update_short(tl_update_bot_stopped(777, date, 51), date));
    push(tl_update_short(tl_update_delete_messages(1, 101), date));
    driver.pump(0.3);
    auto before = copied_state(dir, work_dir + "/s10-copy0");
    check('B', answered && before.first == "101" && before.second == "51",
          "pushed updates are applied and their PTS and QTS are saved: pts " + before.first + ", qts " + before.second);
    // two more updates: the second PTS and QTS are saved by TDLib only MAX_PTS_SAVE_DELAY = 0.05 s later
    push(tl_updates({tl_update_bot_stopped(777, date, 52), tl_update_bot_stopped(777, date, 53),
                     tl_update_delete_messages(2, 102), tl_update_delete_messages(3, 103)},
                    date));
    driver.pump(0.015);
    auto t_option = now();
    auto r_option = driver.call(inst.client, set_bool("xinvoke_without_updates", true));
    usleep(3000);  // the binlog thread writes within 1 ms
    auto flushed = copied_state(dir, work_dir + "/s10-copy1a");
    auto t_flushed = now();
    auto r_barrier = driver.call(inst.client, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()));
    auto cut = copied_state(dir, work_dir + "/s10-copy1");  // the copy for the new instance
    std::printf("  saved state %.3f s after setOption, before the barrier: pts %s, qts %s; after the barrier: pts %s, qts %s\n",
                t_flushed - t_option, flushed.first.c_str(), flushed.second.c_str(), cut.first.c_str(), cut.second.c_str());
    // updates applied by the retired instance
    push(tl_update_short(tl_update_bot_stopped(777, date, 54), date));
    push(tl_update_short(tl_update_delete_messages(4, 104), date));
    driver.pump(0.3);
    auto later = copied_state(dir, work_dir + "/s10-copy2");
    std::printf("  saved state 0.3 s after two more updates: pts %s, qts %s\n", later.first.c_str(),
                later.second.c_str());
    check('B', r_option != nullptr && r_option->get_id() == td_api::ok::ID && r_barrier != nullptr &&
                   r_barrier->get_id() == td_api::ok::ID,
          "setOption and the binlog barrier succeed");
    check('P', flushed.first == "103" && flushed.second == "53" && cut == flushed && later == flushed,
          "retirement saves the delayed PTS and QTS at once (pts " + flushed.first + ", qts " + flushed.second +
              " before the barrier, " + cut.first + ", " + cut.second + " in the copy) and nothing after it (pts " +
              later.first + ", qts " + later.second + ")");
    // a getDifference of the retired instance, e.g. to fill a gap after its own request
    auto t_long = now();
    push(tl_updates_too_long());
    auto *second = wait_query(driver, dc, wire, "updates.getDifference", t_long);
    string args = second == nullptr || second->int_args.size() != 3
                      ? string("none")
                      : PSTRING() << "pts " << second->int_args[0] << ", qts " << second->int_args[2];
    check('B', second != nullptr && second->int_args.size() == 3 && second->int_args[0] == 104,
          "the retired instance still fills gaps with updates.getDifference from its own PTS: " + args);
    check('P', second != nullptr && second->int_args.size() == 3 && second->int_args[2] == 53,
          "but it never acknowledges a QTS after the copy (53), although it applied 54: " + args);
    check('P', second != nullptr && second->wrap_count == 1, "and the getDifference is sent in invokeWithoutUpdates");
    // a cancelled handover: clearing the option makes the instance save its state again
    bool answered2 = second != nullptr && dc.send_result(second->connection, second->msg_id, tl_difference_empty(date, 2));
    driver.pump(0.2);
    auto r_clear = driver.call(inst.client, set_empty("xinvoke_without_updates"));
    push(tl_update_short(tl_update_bot_stopped(777, date, 55), date));
    push(tl_update_short(tl_update_delete_messages(5, 105), date));
    driver.pump(0.3);
    close_instance(driver, inst);
    auto final_pts = read_pmc(dir, "updates.pts");
    auto final_qts = read_pmc(dir, "updates.qts");
    check('B', answered2 && pushed == 8 && r_clear != nullptr && final_pts == "105" && final_qts == "55",
          "after the option is cleared the state is saved again: pts " + final_pts + ", qts " + final_qts);
    auto log = get_log(inst.client, inst.start);
    check('B', count_log(log, {"Receive packet from different session"}) + count_log(log, {"message_key mismatch"}) == 0,
          "TDLib accepts every message of the fake DC");
  }

  std::printf("baseline: %d passed, %d failed; patch: %d passed, %d failed\n", baseline_passed, baseline_failed,
              patch_passed, patch_failed);
  bool ok = expect_unpatched ? baseline_failed == 0 && patch_passed == 0 : baseline_failed == 0 && patch_failed == 0;
  std::printf("%s (%s)\n", ok ? "ALL OK" : "FAILED", expect_unpatched ? "unpatched TDLib expected" : "patched TDLib");
  std::fflush(stdout);
  std::_Exit(ok ? 0 : 1);
}

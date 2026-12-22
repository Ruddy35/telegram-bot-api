// Offline test of td-patch 0004 (successor temporary key; draft 0005 of the research) through the real TDLib code,
// without network.
//
// The fake DC (fake_dc.h) creates keys like a server: it answers the MTProto key exchange with a test RSA key,
// generated at the start of the test, which TDLib trusts through the test-only patch
// handover/0007-test-only-trust-test-rsa-key.patch (the environment variable XTEST_RSA_PUBLIC_KEY). It answers pings,
// acknowledges queries, answers help.getConfig (tmp_sessions = 4), getState, getDifference, getNearestDc,
// dropTempAuthKeys and auth.bindTempAuthKey at once (binds can be held), and holds every bots.setBotCommands (a request
// in flight, named by its lang_code, the tag) until the test answers it. All instances of one bot share one fake DC, so
// a key created for one instance is known when another instance uses it. The fake DC accepts only the salt of the key
// exchange for a key it created and answers other salts with bad_server_salt, so the test counts the round trips that
// a successor needs for its salt.
//
// N = 4 main sessions allowed (the policy "reserve 1": an instance runs 3; a successor starts with 1 and grows to 3
// after its predecessor closed). The database of the first instance has saved bound temporary keys for #0-#3.
//
// Usage: successor_key_test <work dir> <telegram_api.tl> <mtproto_api.tl> [--expect-unpatched] [--only=S1,S2]
// Without td-patch 0004 in TDLib (--expect-unpatched) the checks of the patch must fail and the baseline checks must
// pass.

#include "fake_dc.h"

#include "td/telegram/Client.h"
#include "td/telegram/td_api.h"

#include "td/mtproto/AuthKey.h"
#include "td/mtproto/RSA.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/path.h"
#include "td/utils/Slice.h"
#include "td/utils/Time.h"
#include "td/utils/tl_helpers.h"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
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
  string text;
};
std::mutex log_mutex;
vector<LogLine> log_lines;

void on_log_message(int verbosity_level, const char *message) {
  std::lock_guard<std::mutex> guard(log_mutex);
  log_lines.push_back({now(), message});
}

// lines containing all parts, logged in [since, until]
size_t count_log(std::initializer_list<const char *> parts, double since = 0, double until = 1e100) {
  std::lock_guard<std::mutex> guard(log_mutex);
  size_t result = 0;
  for (auto &line : log_lines) {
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
struct OptionUpdate {
  double time;
  string value;  // "true", "false", "empty" or the integer
};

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
      pump(0.005);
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
      auto response = client_manager_.receive(0.002);
      if (response.object == nullptr) {
        continue;
      }
      if (response.request_id != 0) {
        response_count_[response.request_id]++;
        response_ok_[response.request_id] = response.object->get_id() == td_api::ok::ID;
        responses_[response.request_id] = std::move(response.object);
      } else if (response.object->get_id() == td_api::updateAuthorizationState::ID) {
        auto &update = static_cast<td_api::updateAuthorizationState &>(*response.object);
        auth_state_[response.client_id] = update.authorization_state_->get_id();
      } else if (response.object->get_id() == td_api::updateOption::ID) {
        auto &update = static_cast<td_api::updateOption &>(*response.object);
        string value = "empty";
        if (update.value_->get_id() == td_api::optionValueBoolean::ID) {
          value = static_cast<td_api::optionValueBoolean &>(*update.value_).value_ ? "true" : "false";
        } else if (update.value_->get_id() == td_api::optionValueInteger::ID) {
          value = td::to_string(static_cast<td_api::optionValueInteger &>(*update.value_).value_);
        }
        options_[response.client_id][update.name_].push_back({now(), value});
      }
    } while (now() < end);
  }

  bool wait_auth_state(int client, int32 state_id, double timeout) {
    auto end = now() + timeout;
    while (now() < end) {
      if (auth_state_[client] == state_id) {
        return true;
      }
      pump(0.01);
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
  // updates of the option received since the time
  vector<OptionUpdate> option_updates(int client, const string &name, double since) {
    vector<OptionUpdate> result;
    for (auto &update : options_[client][name]) {
      if (update.time >= since) {
        result.push_back(update);
      }
    }
    return result;
  }
  // waits for an update of the option to the value after the time; returns its time or 0
  double wait_option(int client, const string &name, const string &value, double since, double timeout) {
    auto end = now() + timeout;
    while (true) {
      for (auto &update : option_updates(client, name, since)) {
        if (update.value == value) {
          return update.time;
        }
      }
      if (now() > end) {
        return 0;
      }
      pump(0.005);
    }
  }

 private:
  td::ClientManager client_manager_;
  uint64 next_request_id_ = 1;
  std::map<uint64, td_api::object_ptr<td_api::Object>> responses_;
  std::map<uint64, int> response_count_;
  std::map<uint64, bool> response_ok_;
  std::map<int, int32> auth_state_;
  std::map<int, std::map<string, vector<OptionUpdate>>> options_;
};

// ---------------------------------------------------------------- checks
bool expect_unpatched = false;
int baseline_passed = 0;
int baseline_failed = 0;
int patch_passed = 0;
int patch_failed = 0;

// a check of a behavior or an invariant that must hold with and without the patch
void baseline(bool ok, const string &text) {
  ok ? baseline_passed++ : baseline_failed++;
  std::printf("  [baseline] %s  %s\n", ok ? "PASS" : "FAIL", text.c_str());
}
// a check of the patch: passes with the patch; with --expect-unpatched it is expected to fail
void patch(bool ok, const string &text) {
  ok ? patch_passed++ : patch_failed++;
  std::printf("  [patch]    %s  %s\n", ok ? "PASS" : "FAIL", text.c_str());
}

string hex(uint64 x) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(x));
  return buf;
}
string ids(const std::set<uint64> &keys) {
  string result;
  for (auto key : keys) {
    result += (result.empty() ? "" : ",") + hex(key);
  }
  return "{" + result + "}";
}

// ---------------------------------------------------------------- test RSA key of the fake DC
struct TestRsaKey {
  td::BigNum n;
  td::BigNum d;
  string public_pem;
};

td::BigNum to_big_num(const BIGNUM *x) {
  string binary(static_cast<size_t>(BN_num_bytes(x)), '\0');
  BN_bn2bin(x, reinterpret_cast<unsigned char *>(&binary[0]));
  return td::BigNum::from_binary(binary);
}

TestRsaKey generate_rsa_key() {
  TestRsaKey result;
  EVP_PKEY *key = EVP_RSA_gen(2048);
  CHECK(key != nullptr);
  BIGNUM *n = nullptr;
  BIGNUM *d = nullptr;
  CHECK(EVP_PKEY_get_bn_param(key, "n", &n) == 1 && EVP_PKEY_get_bn_param(key, "d", &d) == 1);
  result.n = to_big_num(n);
  result.d = to_big_num(d);
  BN_free(n);
  BN_clear_free(d);
  BIO *bio = BIO_new(BIO_s_mem());
  CHECK(PEM_write_bio_PUBKEY(bio, key) == 1);
  char *data = nullptr;
  auto size = BIO_get_mem_data(bio, &data);
  result.public_pem = string(data, static_cast<size_t>(size));
  BIO_free(bio);
  EVP_PKEY_free(key);
  return result;
}

// ---------------------------------------------------------------- the fake server
const uint64 TMP_KEY_BASE = 0x7000000001;
const int N = 4;  // tmp_sessions of the server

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

struct DropQuery {
  double time;
  uint64 key_id;
  std::set<uint64> except;
};

struct Server {
  td::unique_ptr<FakeDc> dc;
  int port = 0;
  std::mutex mutex;
  std::map<string, vector<WireMessage>> arrivals;  // tag -> every arrival of its bots.setBotCommands
  std::atomic<bool> hold_binds{false};
  vector<WireMessage> binds;       // every auth.bindTempAuthKey
  vector<WireMessage> held_binds;  // not answered yet
  vector<DropQuery> drops;         // every auth.dropTempAuthKeys
  std::map<string, int> answered;
  int32 date = static_cast<int32>(td::Clocks::system());

  void handle(FakeDc &fake_dc, const WireMessage &m) {
    if (m.key != "temp" && m.key != "main") {
      return;
    }
    std::lock_guard<std::mutex> guard(mutex);
    if (m.name == "bots.setBotCommands") {
      arrivals[m.tag].push_back(m);
      return;
    }
    string answer;
    if (m.name == "auth.bindTempAuthKey") {
      binds.push_back(m);
      if (hold_binds) {
        held_binds.push_back(m);
        return;
      }
      answer = tl_bool_true();
    } else if (m.name == "help.getConfig") {
      answer = tl_config(N, date);
    } else if (m.name == "updates.getState") {
      answer = tl_updates_state(100, 50, date);
    } else if (m.name == "updates.getDifference") {
      answer = tl_difference_empty(date, 1);
    } else if (m.name == "help.getNearestDc") {
      answer = tl_nearest_dc();
    } else if (m.name == "auth.dropTempAuthKeys") {
      DropQuery drop{m.time, m.key_id, {}};
      for (auto id : m.long_args) {
        drop.except.insert(static_cast<uint64>(id));
      }
      drops.push_back(drop);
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

  vector<DropQuery> drops_since(double since) {
    std::lock_guard<std::mutex> guard(mutex);
    vector<DropQuery> result;
    for (auto &drop : drops) {
      if (drop.time >= since) {
        result.push_back(drop);
      }
    }
    return result;
  }
  vector<WireMessage> binds_since(double since) {
    std::lock_guard<std::mutex> guard(mutex);
    vector<WireMessage> result;
    for (auto &bind : binds) {
      if (bind.time >= since) {
        result.push_back(bind);
      }
    }
    return result;
  }
  void release_held_binds() {
    std::lock_guard<std::mutex> guard(mutex);
    for (auto &bind : held_binds) {
      dc->send_result_to_session(bind.session_id, bind.msg_id, tl_bool_true());
    }
    held_binds.clear();
  }
  std::map<string, vector<WireMessage>> get_arrivals() {
    std::lock_guard<std::mutex> guard(mutex);
    return arrivals;
  }
};

td::unique_ptr<Server> create_server(const TestRsaKey &rsa, int64 fingerprint) {
  auto server = td::make_unique<Server>();
  std::map<uint64, std::pair<string, string>> key_map;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    key_map[main_key_id(dc_id)] = {"main", main_key(dc_id)};
  }
  for (auto &key : tmp_keys(N)) {
    key_map[key.id] = {"temp", key.key};
  }
  server->dc = td::make_unique<FakeDc>(std::move(key_map));
  server->dc->set_rsa_key(rsa.n.clone(), rsa.d.clone(), fingerprint);
  server->dc->set_auto_service(true);
  auto *raw = server.get();
  server->dc->set_query_handler([raw](FakeDc &dc, const WireMessage &m) { raw->handle(dc, m); });
  server->port = server->dc->start();
  return server;
}

// the sessions with an open connection, sampled on a thread every 2 ms
class Sampler {
 public:
  explicit Sampler(FakeDc *dc) : dc_(dc), thread_([this] { run(); }) {
  }
  Sampler(const Sampler &) = delete;
  Sampler &operator=(const Sampler &) = delete;
  ~Sampler() {
    stop_ = true;
    thread_.join();
  }
  void set_phase(const string &phase) {
    std::lock_guard<std::mutex> guard(mutex_);
    phase_ = phase;
  }
  size_t max_open(const string &phase) {
    std::lock_guard<std::mutex> guard(mutex_);
    return max_[phase];
  }

 private:
  FakeDc *dc_;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  string phase_ = "start";
  std::map<string, size_t> max_;
  std::thread thread_;

  void run() {
    while (!stop_) {
      auto open = dc_->open_sessions().size();
      {
        std::lock_guard<std::mutex> guard(mutex_);
        max_[phase_] = std::max(max_[phase_], open);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
};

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

bool ok_result(const td_api::object_ptr<td_api::Object> &r) {
  return r != nullptr && r->get_id() == td_api::ok::ID;
}

struct Instance {
  string name;
  string dir;
  int client = 0;
  double start = 0;  // when setTdlibParameters was sent
  bool ready = false;
  double ready_time = 0;
  std::map<string, uint64> requests;  // tag -> request_id
  bool closed = false;
};

// the x-options every instance sets before setTdlibParameters, as the server does at every start (0003 rule)
vector<Opt> start_options(bool is_successor) {
  return {{"xreserved_main_session_count", 'i', 1},
          {"xsingle_main_session", is_successor ? 'b' : 'e', 1},
          {"xkeep_temp_auth_keys", is_successor ? 'b' : 'e', 1},
          {"xinvoke_without_updates", 'e', 0},
          {"xprepare_successor_key", 'e', 0},
          {"xsuccessor_key_ready", 'e', 0}};
}

// session_count >= 0: a new fake database; otherwise the database in dir is used as it is
td::unique_ptr<Instance> open_instance(Driver &driver, Server &server, const string &dir, const string &name,
                                       int session_count, const vector<Opt> &options) {
  auto instance = td::make_unique<Instance>();
  instance->name = name;
  instance->dir = dir;
  if (session_count >= 0) {
    create_fake_db(dir, session_count, tmp_keys(N), server.port);
  }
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
  parameters->application_version_ = "successor-key-test";
  instance->start = now();
  driver.send(instance->client, std::move(parameters));
  instance->ready = driver.wait_auth_state(instance->client, td_api::authorizationStateReady::ID, 15);
  instance->ready_time = now();
  return instance;
}

void close_instance(Driver &driver, Instance &instance) {
  if (instance.closed) {
    return;
  }
  instance.closed = true;
  driver.send(instance.client, td_api::make_object<td_api::close>());
  driver.wait_auth_state(instance.client, td_api::authorizationStateClosed::ID, 15);
}

void send_tag(Driver &driver, Instance &instance, const string &tag) {
  vector<td_api::object_ptr<td_api::botCommand>> commands;
  commands.push_back(td_api::make_object<td_api::botCommand>("start", "Start", false));
  instance.requests[tag] =
      driver.send(instance.client, td_api::make_object<td_api::setCommands>(nullptr, tag, std::move(commands)));
}
vector<string> make_tags(const string &prefix, int count) {
  vector<string> result;
  for (int i = 0; i < count; i++) {
    result.push_back(prefix + static_cast<char>('a' + i));
  }
  return result;
}
void send_tags(Driver &driver, Instance &instance, const vector<string> &tags) {
  for (auto &tag : tags) {
    send_tag(driver, instance, tag);
  }
}
bool wait_arrivals(Driver &driver, Server &server, const vector<string> &tags, double timeout = 5) {
  auto end = now() + timeout;
  while (true) {
    auto a = server.get_arrivals();
    bool all = true;
    for (auto &tag : tags) {
      all &= a.count(tag) != 0;
    }
    if (all || now() > end) {
      return all;
    }
    driver.pump(0.01);
  }
}
void answer_tags(Server &server, const vector<string> &tags) {
  auto a = server.get_arrivals();
  for (auto &tag : tags) {
    for (auto &m : a[tag]) {
      server.dc->send_result_to_session(m.session_id, m.msg_id, tl_bool_true());
    }
  }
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
    driver.pump(0.01);
  }
}
// every tag reached the server exactly once and got exactly one ok response
bool exactly_once(Driver &driver, Server &server, Instance &instance, const vector<string> &tags) {
  auto a = server.get_arrivals();
  for (auto &tag : tags) {
    auto request_id = instance.requests[tag];
    if (a[tag].size() != 1 || driver.response_count(request_id) != 1 || !driver.response_ok(request_id)) {
      return false;
    }
  }
  return true;
}
// the temporary keys and sessions of the first arrivals of the tags
std::set<uint64> tag_keys(Server &server, const vector<string> &tags) {
  std::set<uint64> result;
  auto a = server.get_arrivals();
  for (auto &tag : tags) {
    if (!a[tag].empty()) {
      result.insert(a[tag][0].key_id);
    }
  }
  return result;
}
std::set<uint64> tag_sessions(Server &server, const vector<string> &tags) {
  std::set<uint64> result;
  auto a = server.get_arrivals();
  for (auto &tag : tags) {
    if (!a[tag].empty()) {
      result.insert(a[tag][0].session_id);
    }
  }
  return result;
}

// messages on the wire in [since, until]
vector<WireMessage> wire(Server &server, double since, double until = 1e100) {
  vector<WireMessage> result;
  for (auto &m : server.dc->messages()) {
    if (m.time >= since && m.time <= until) {
      result.push_back(m);
    }
  }
  return result;
}
size_t count_unencrypted(Server &server, double since, double until = 1e100) {
  size_t result = 0;
  for (auto &m : wire(server, since, until)) {
    result += m.key == "none";
  }
  return result;
}
vector<CreatedKey> created_since(Server &server, double since) {
  vector<CreatedKey> result;
  for (auto &key : server.dc->created_keys()) {
    if (key.time >= since) {
      result.push_back(key);
    }
  }
  return result;
}
// names of the queries sent with the key in the session (0: any session)
std::set<string> query_names(Server &server, uint64 key_id, uint64 session_id, double since, double until = 1e100) {
  std::set<string> result;
  for (auto &m : wire(server, since, until)) {
    if (m.is_query && m.key_id == key_id && (session_id == 0 || m.session_id == session_id)) {
      result.insert(m.name);
    }
  }
  return result;
}
// whether every connection that carried the session is closed; the time of the last close
double session_closed_at(Server &server, uint64 session_id) {
  double result = 0;
  for (auto &life : server.dc->connection_lives()) {
    if (life.session_id != session_id) {
      continue;
    }
    if (life.close_time == 0) {
      return 0;
    }
    result = std::max(result, life.close_time);
  }
  return result;
}

// the cut of a hot handover (0003): xkeep, xinvoke, binlog barrier, copy of the binlog
double cut(Driver &driver, Instance &from, const string &to_dir) {
  auto t = now();
  driver.call(from.client, set_option({"xkeep_temp_auth_keys", 'b', 1}));
  driver.call(from.client, set_option({"xinvoke_without_updates", 'b', 1}));
  driver.call(from.client, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()));
  td::rmrf(to_dir).ignore();
  td::mkpath(to_dir + "/").ensure();
  td::write_file(to_dir + "/td.binlog", td::read_file_str(from.dir + "/td.binlog").move_as_ok()).ensure();
  return now() - t;
}

// the successor key saved in the binlog of a running instance: after a barrier, read from a copy
td::mtproto::AuthKey saved_successor_key(Driver &driver, Instance &instance, const string &scratch_dir) {
  driver.call(instance.client, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()));
  td::rmrf(scratch_dir).ignore();
  td::mkpath(scratch_dir + "/").ensure();
  td::write_file(scratch_dir + "/td.binlog", td::read_file_str(instance.dir + "/td.binlog").move_as_ok()).ensure();
  td::mtproto::AuthKey key;
  auto value = read_pmc(scratch_dir, "tmp_auth_successor");
  if (!value.empty()) {
    td::unserialize(key, value).ensure();
  }
  return key;
}
string saved_successor_key_raw(const string &dir) {
  return read_pmc(dir, "tmp_auth_successor");
}
// the server salts saved with the successor key, read from a copy of the database
vector<td::mtproto::ServerSalt> saved_successor_salts(const string &dir) {
  vector<td::mtproto::ServerSalt> salts;
  auto value = read_pmc(dir, "tmp_auth_successor_salts");
  if (!value.empty() && td::unserialize(salts, value).is_error()) {
    salts.clear();
  }
  return salts;
}
bool has_salt(const vector<td::mtproto::ServerSalt> &salts, uint64 salt) {
  return std::any_of(salts.begin(), salts.end(),
                     [salt](const td::mtproto::ServerSalt &s) { return static_cast<uint64>(s.salt) == salt; });
}
// messages with the key that the fake DC answered with bad_server_salt since the time
size_t bad_salts(Server &server, uint64 key_id, double since) {
  size_t result = 0;
  for (auto &bad : server.dc->bad_salts()) {
    result += bad.key_id == key_id && bad.time >= since;
  }
  return result;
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

// waits until the instance has the number of main sessions with an open connection, whose keys are among keys
bool wait_sessions_with_keys(Driver &driver, Server &server, size_t count, double timeout = 5) {
  auto end = now() + timeout;
  while (server.dc->open_sessions().size() != count && now() < end) {
    driver.pump(0.01);
  }
  return server.dc->open_sessions().size() == count;
}

// the last except list of auth.dropTempAuthKeys since the time
std::set<uint64> last_drop(Server &server, double since, size_t *count) {
  auto drops = server.drops_since(since);
  *count = drops.size();
  return drops.empty() ? std::set<uint64>() : drops.back().except;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 4) {
    std::printf(
        "Usage: %s <work dir> <telegram_api.tl> <mtproto_api.tl> "
        "[--expect-unpatched] [--only=S1,S2]\n",
        argv[0]);
    return 2;
  }
  string work_dir = argv[1];
  load_tl_names(argv[2], false);
  load_tl_names(argv[3], true);
  string only;
  for (int i = 4; i < argc; i++) {
    string arg = argv[i];
    if (arg == "--expect-unpatched") {
      expect_unpatched = true;
    } else if (arg.substr(0, 7) == "--only=") {
      only = arg.substr(7);
    }
  }
  td::mkpath(work_dir + "/").ensure();

  auto rsa = generate_rsa_key();
  setenv("XTEST_RSA_PUBLIC_KEY", rsa.public_pem.c_str(), 1);
  auto fingerprint = td::mtproto::RSA::from_pem_public_key(rsa.public_pem).move_as_ok().get_fingerprint();
  std::printf(
      "test RSA key of the fake DC: fingerprint %s (generated now, "
      "trusted through XTEST_RSA_PUBLIC_KEY)\n",
      hex(static_cast<uint64>(fingerprint)).c_str());

  td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(
      td_api::make_object<td_api::logStreamFile>(work_dir + "/tdlib.log", 1 << 30, false)));
  td::ClientManager::execute(td_api::make_object<td_api::setLogVerbosityLevel>(2));
  td::ClientManager::set_log_message_callback(2, on_log_message);

  Driver driver;
  const uint64 K0 = TMP_KEY_BASE;
  const uint64 K1 = TMP_KEY_BASE + 1;
  const uint64 K2 = TMP_KEY_BASE + 2;

  // ================================================================== a chain of two hot handovers: A -> B -> C
  if (want(only, "S1")) {
    auto server = create_server(rsa, fingerprint);
    Sampler sampler(server->dc.get());
    string dir_a = work_dir + "/a";
    string dir_b = work_dir + "/b";
    string dir_c = work_dir + "/c";

    std::printf(
        "S1 A prepares the key of its successor before the restart "
        "(reserve 1, N = %d)\n",
        N);
    sampler.set_phase("A");
    auto a = open_instance(driver, *server, dir_a, "A", N, start_options(false));
    bool a_up = wait_sessions_with_keys(driver, *server, N - 1);
    auto a_keys_at_start = server->dc->open_sessions().size();
    driver.pump(0.5);  // the start-up queries finish, so that they don't skew the distribution of the requests
    auto m = make_tags("m", 6);
    send_tags(driver, *a, m);
    bool m_arrived = wait_arrivals(driver, *server, m);
    auto m_keys = tag_keys(*server, m);
    bool m_in_a_keys = !m_keys.empty();
    for (auto key : m_keys) {
      m_in_a_keys &= key == TMP_KEY_BASE || key == TMP_KEY_BASE + 1 || key == TMP_KEY_BASE + 2;
    }
    baseline(a->ready && a_up && a_keys_at_start == N - 1 && m_arrived && m_in_a_keys,
             "A runs N - 1 = 3 main sessions with its saved keys #0-#2; 6 requests in flight in them (keys " +
                 ids(m_keys) + ")");
    baseline(count_unencrypted(*server, 0) == 0, "no key exchange before the preparation");

    sampler.set_phase("prepare");
    auto t_prep = now();
    auto r_prep = driver.call(a->client, set_option({"xprepare_successor_key", 'b', 1}));
    auto n = make_tags("n", 6);
    send_tags(driver, *a, n);  // the bot keeps working during the preparation
    auto t_ready = driver.wait_option(a->client, "xsuccessor_key_ready", "true", t_prep, 10);
    bool n_arrived = wait_arrivals(driver, *server, n);
    driver.pump(0.3);
    auto created = created_since(*server, t_prep);
    uint64 P = created.empty() ? 0 : created[0].id;
    auto binds = server->binds_since(t_prep);
    uint64 prep_session = binds.empty() ? 0 : binds[0].session_id;
    auto ready_updates = driver.option_updates(a->client, "xsuccessor_key_ready", t_prep);
    string ready_sequence;
    for (auto &update : ready_updates) {
      ready_sequence += (ready_sequence.empty() ? "" : ",") + update.value;
    }
    std::printf(
        "  preparation: setOption answered %s, xsuccessor_key_ready = "
        "%s, ready %.3f s after the setOption; "
        "key %s, created by the fake DC %.3f s after it\n",
        ok_result(r_prep) ? "ok" : "error", ready_sequence.c_str(), t_ready == 0 ? -1.0 : t_ready - t_prep,
        hex(P).c_str(), created.empty() ? -1.0 : created[0].time - t_prep);
    patch(t_ready != 0 && ready_sequence == "false,true",
          "TDLib reports xsuccessor_key_ready = false at once, then true when "
          "the key is ready");
    patch(created.size() == 1 && created[0].is_temp && created[0].expires_in >= 23 * 3600 &&
              created[0].expires_in <= 24 * 3600,
          "exactly one new temporary key, valid for 23-24 h, was created at "
          "the start of the restart");
    patch(binds.size() == 1 && binds[0].key_id == P, "the key was bound once, by a session using it");
    patch(P != 0 && query_names(*server, P, 0, 0) == std::set<string>{"auth.bindTempAuthKey"},
          "the preparing session sent nothing but auth.bindTempAuthKey");
    auto prep_closed = prep_session == 0 ? 0 : session_closed_at(*server, prep_session);
    patch(prep_closed != 0 && t_ready != 0,
          string("the preparing session's connection is closed, when the key is ready (") +
              (prep_closed == 0 ? "open" : "closed") + ")");
    patch(sampler.max_open("prepare") == static_cast<size_t>(N), "the preparing session was open next to A's 3");
    baseline(sampler.max_open("prepare") <= static_cast<size_t>(N),
             "A + the preparing session = " + td::to_string(sampler.max_open("prepare")) +
                 " open main sessions at most, <= N");
    baseline(n_arrived && tag_keys(*server, n).size() <= 3 && tag_keys(*server, n).count(P) == 0,
             "requests sent during the preparation went to A's 3 sessions, "
             "none to the new key");
    auto saved = saved_successor_key(driver, *a, work_dir + "/a-copy");
    patch(saved.id() == P && P != 0 && saved.auth_flag() && saved.expires_at() > td::Time::now() + 23 * 3600 - 60,
          "the binlog holds the bound key under tmp_auth_successor");
    auto saved_salts = saved_successor_salts(work_dir + "/a-copy");
    patch(!created.empty() && has_salt(saved_salts, created[0].salt),
          "and the salt of its key exchange under tmp_auth_successor_salts (" + td::to_string(saved_salts.size()) +
              " salts saved)");
    patch(P != 0 && bad_salts(*server, P, t_prep) == 0,
          "the preparing session used the salt of its key exchange: no bad_server_salt");
    patch(count_log({"Saved successor tmp_auth_key", hex(P).c_str()}, t_prep) +
                  count_log({"Saved successor tmp_auth_key", td::to_string(P).c_str()}, t_prep) ==
              1,
          "TDLib logs \"Saved successor tmp_auth_key\"");
    // A has no xkeep: its watchdog syncs when the preparing session registers the key and when it closes
    auto drops = server->drops_since(binds.empty() ? t_prep : binds[0].time);
    bool drops_keep_p = true;
    size_t drops_after_close = 0;
    for (auto &drop : drops) {
      drops_keep_p &=
          drop.except.count(P) != 0 && drop.except.count(K0) && drop.except.count(K1) && drop.except.count(K2);
      drops_after_close += prep_closed != 0 && drop.time > prep_closed;
    }
    patch(drops_after_close > 0 && drops_keep_p,
          "every auth.dropTempAuthKeys of A after the bind keeps the key with "
          "A's keys, also after the preparing "
          "session closed (" +
              td::to_string(drops.size()) + " queries, " + td::to_string(drops_after_close) +
              " after the close, last except " + (drops.empty() ? string("-") : ids(drops.back().except)) + ")");

    std::printf("S2 the cut; B starts with xsingle and takes the prepared key\n");
    sampler.set_phase("cut");
    auto cut_time = cut(driver, *a, dir_b);
    auto t_cut = now();
    std::printf("  cut took %.3f s\n", cut_time);
    bool copy_has_key = !saved_successor_key_raw(dir_b).empty() && !saved_successor_salts(dir_b).empty();
    sampler.set_phase("A+B");
    auto b = open_instance(driver, *server, dir_b, "B", -1, start_options(true));
    auto o = make_tags("o", 4);
    send_tags(driver, *b, o);
    bool o_arrived = wait_arrivals(driver, *server, o);
    auto a_o = server->get_arrivals();
    double first_o = 1e100;
    for (auto &tag : o) {
      if (!a_o[tag].empty()) {
        first_o = std::min(first_o, a_o[tag][0].time);
      }
    }
    std::printf(
        "  B: authorized %.3f s after setTdlibParameters; first "
        "request at the fake DC %.3f s after it; bad_server_salt answers: %zu\n",
        b->ready_time - b->start, o_arrived ? first_o - b->start : -1.0, bad_salts(*server, P, t_cut));
    baseline(b->ready && o_arrived, "B is authorized from the copy and its requests reach the server");
    patch(count_unencrypted(*server, t_cut) == 0 && created_since(*server, t_cut).empty(), "B made no key exchange");
    uint64 b_session = tag_sessions(*server, o).empty() ? 0 : *tag_sessions(*server, o).begin();
    patch(P != 0 && o_arrived && tag_keys(*server, o) == std::set<uint64>{P} && b_session != prep_session &&
              tag_sessions(*server, o).size() == 1,
          "B's requests use the prepared key, in one new session of B");
    patch(server->binds_since(t_cut).empty(), "B didn't bind the key again");
    bool init_by_b = false;
    for (auto &msg : wire(*server, t_cut)) {
      if (msg.is_query && msg.key_id == P) {
        init_by_b = std::find(msg.chain.begin(), msg.chain.end(), "initConnection") != msg.chain.end();
        break;
      }
    }
    patch(init_by_b, "B's first query with the key carries initConnection");
    patch(count_log({"Loaded successor tmp_auth_key"}, t_cut) == 1,
          "TDLib of B logs \"Loaded successor tmp_auth_key\"");
    patch(P != 0 && o_arrived && bad_salts(*server, P, t_cut) == 0,
          "B's messages with the prepared key carry its saved salt: no bad_server_salt round trip");
    patch(copy_has_key && saved_successor_key(driver, *b, work_dir + "/b-copy").empty() &&
              saved_successor_salts(work_dir + "/b-copy").empty(),
          "the copy of the database carried the key and its salts, and B consumed them: its "
          "database no longer holds them");
    baseline(sampler.max_open("A+B") <= static_cast<size_t>(N),
             "A + B = " + td::to_string(sampler.max_open("A+B")) + " open main sessions at most, <= N");
    baseline(server->drops_since(t_cut).empty(), "no auth.dropTempAuthKeys while A and B both keep their keys");

    std::printf(
        "S3 A finishes its requests and closes; B grows to 3 sessions "
        "and drops the stale keys\n");
    answer_tags(*server, concat({m, n}));
    bool a_done = wait_responses(driver, *a, concat({m, n}));
    baseline(a_done && exactly_once(driver, *server, *a, concat({m, n})),
             "each of A's 12 requests reached the server once and got one ok "
             "response");
    close_instance(driver, *a);
    sampler.set_phase("B");
    auto t_grow = now();
    auto r_grow = driver.call(b->client, set_option({"xsingle_main_session", 'e', 0}));
    bool b_grown = wait_sessions_with_keys(driver, *server, N - 1);
    auto t_keep = now();
    auto r_keep = driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e', 0}));
    driver.pump(1.5);
    auto p = make_tags("p", 6);
    send_tags(driver, *b, p);
    bool p_arrived = wait_arrivals(driver, *server, p);
    auto p_keys = tag_keys(*server, p);
    auto all_b_keys = tag_keys(*server, concat({o, p}));
    std::printf("  B's keys after growing: %s (P = %s)\n", ids(all_b_keys).c_str(), hex(P).c_str());
    baseline(ok_result(r_grow) && ok_result(r_keep) && b_grown && p_arrived, "B grew to N - 1 = 3 main sessions");
    patch(all_b_keys == std::set<uint64>{P, K1, K2}, "B's sessions use the prepared key and A's saved keys #1, #2");
    baseline(count_unencrypted(*server, t_grow) == 0, "growing needed no key exchange (A's saved keys #1, #2)");
    std::set<uint64> p_sessions;
    for (auto &msg : wire(*server, t_cut)) {
      if (msg.is_query && msg.key_id == P) {
        p_sessions.insert(msg.session_id);
      }
    }
    patch(p_sessions == std::set<uint64>{b_session} &&
              count_log({"Generate new session_id", "for main DC2"}, t_grow, t_keep) == 2,
          "growing created 2 sessions; the first session kept its session_id "
          "and key");
    size_t drop_count = 0;
    auto except = last_drop(*server, t_keep, &drop_count);
    std::printf("  B's auth.dropTempAuthKeys after xkeep was cleared: %zu, except %s\n", drop_count,
                ids(except).c_str());
    patch(drop_count > 0 && except == std::set<uint64>{P, K1, K2},
          "B's watchdog keeps exactly its keys {P, #1, #2}; A's key #0 and "
          "nothing B uses is dropped");
    answer_tags(*server, concat({o, p}));
    bool b_done = wait_responses(driver, *b, concat({o, p}));
    baseline(b_done && exactly_once(driver, *server, *b, concat({o, p})),
             "each of B's 10 requests reached the server once and got one ok "
             "response");

    std::printf(
        "S4 the next restart: B prepares a key for C; C takes it, "
        "never B's keys\n");
    sampler.set_phase("prepare2");
    auto q = make_tags("q", 4);
    send_tags(driver, *b, q);
    bool q_arrived = wait_arrivals(driver, *server, q);
    auto t_prep2 = now();
    driver.call(b->client, set_option({"xprepare_successor_key", 'b', 1}));
    auto t_ready2 = driver.wait_option(b->client, "xsuccessor_key_ready", "true", t_prep2, 10);
    driver.pump(0.2);
    auto created2 = created_since(*server, t_prep2);
    uint64 P2 = created2.empty() ? 0 : created2[0].id;
    std::printf("  B prepared %s in %.3f s\n", hex(P2).c_str(), t_ready2 == 0 ? -1.0 : t_ready2 - t_prep2);
    patch(t_ready2 != 0 && created2.size() == 1 && P2 != P, "B prepared a new key P2");
    baseline(sampler.max_open("prepare2") <= static_cast<size_t>(N),
             "B + its preparing session = " + td::to_string(sampler.max_open("prepare2")) + " <= N");
    sampler.set_phase("cut2");
    cut(driver, *b, dir_c);
    auto t_cut2 = now();
    sampler.set_phase("B+C");
    auto c = open_instance(driver, *server, dir_c, "C", -1, start_options(true));
    auto r = make_tags("r", 4);
    send_tags(driver, *c, r);
    bool r_arrived = wait_arrivals(driver, *server, r);
    patch(r_arrived && tag_keys(*server, r) == std::set<uint64>{P2}, "C's requests use P2");
    patch(count_unencrypted(*server, t_cut2) == 0, "C made no key exchange");
    patch(P2 != 0 && r_arrived && bad_salts(*server, P2, t_cut2) == 0, "C got no bad_server_salt");
    std::set<uint64> c_sessions = tag_sessions(*server, r);
    bool c_used_b_key = false;
    for (auto &msg : wire(*server, t_cut2)) {
      c_used_b_key |= msg.is_query && c_sessions.count(msg.session_id) != 0 && msg.key_id != P2;
    }
    patch(!c_used_b_key, "C's session never used a key of B");
    baseline(sampler.max_open("B+C") <= static_cast<size_t>(N),
             "B + C = " + td::to_string(sampler.max_open("B+C")) + " open main sessions at most, <= N");
    answer_tags(*server, q);
    wait_responses(driver, *b, q);
    baseline(q_arrived && exactly_once(driver, *server, *b, q), "B's 4 requests in flight at the cut finished once");
    close_instance(driver, *b);
    sampler.set_phase("C");
    driver.call(c->client, set_option({"xsingle_main_session", 'e', 0}));
    wait_sessions_with_keys(driver, *server, N - 1);
    auto t_keep2 = now();
    driver.call(c->client, set_option({"xkeep_temp_auth_keys", 'e', 0}));
    driver.pump(1.5);
    auto s = make_tags("s", 6);
    send_tags(driver, *c, s);
    wait_arrivals(driver, *server, s);
    auto c_keys = tag_keys(*server, concat({r, s}));
    except = last_drop(*server, t_keep2, &drop_count);
    std::printf("  C's keys: %s; C's last auth.dropTempAuthKeys except %s\n", ids(c_keys).c_str(), ids(except).c_str());
    patch(c_keys == std::set<uint64>{P2, K1, K2}, "C runs {P2, #1, #2}: the slots stay consistent over handovers");
    patch(drop_count > 0 && except == std::set<uint64>{P2, K1, K2}, "C's watchdog drops B's first key P");
    answer_tags(*server, concat({r, s}));
    wait_responses(driver, *c, concat({r, s}));
    baseline(exactly_once(driver, *server, *c, concat({r, s})), "each of C's 10 requests finished once");
    close_instance(driver, *c);
    td::mtproto::AuthKey retired_key;
    auto retired_value = saved_successor_key_raw(dir_b);
    if (!retired_value.empty()) {
      td::unserialize(retired_key, retired_value).ensure();
    }
    patch(P2 != 0 && saved_successor_key_raw(dir_c).empty() && retired_key.id() == P2,
          "C consumed P2; only the retired database of B still holds it");

    // td-patches 0003 and 0004 of the server branch at 29e2b8f: a successor saves the prepared key under the name of
    // its main session #0
    std::printf("S4b a cold restart of C after the handovers: its main sessions load their saved keys\n");
    sampler.set_phase("C cold");
    auto t_cold = now();
    auto c2 = open_instance(driver, *server, dir_c, "C2", -1, start_options(false));
    bool c2_up = wait_sessions_with_keys(driver, *server, N - 1);
    auto u = make_tags("u", 6);
    send_tags(driver, *c2, u);
    bool u_arrived = wait_arrivals(driver, *server, u);
    std::set<uint64> cold_keys;
    for (auto &msg : wire(*server, t_cold)) {
      if (msg.key == "temp") {
        cold_keys.insert(msg.key_id);
      }
    }
    std::printf("  keys of the cold instance: %s (P2 = %s)\n", ids(cold_keys).c_str(), hex(P2).c_str());
    baseline(c2->ready && c2_up && u_arrived, "the cold instance runs N - 1 = 3 main sessions");
    patch(P2 != 0 && cold_keys == std::set<uint64>{P2, K1, K2} && count_log({"Loaded tmp_auth_key"}, t_cold) == 3,
          "its main sessions load {P2, #1, #2}: main session #0 loads P2, a valid key, instead of A's dropped key #0");
    baseline(count_unencrypted(*server, t_cold) == 0 && created_since(*server, t_cold).empty(),
             "the cold instance made no key exchange");
    // TDLib saves no salts with the keys saved under the names of sessions, so a cold start pays a round trip
    auto cold_bad_salts = bad_salts(*server, P2, t_cold);
    patch(P2 != 0 && u_arrived && cold_bad_salts >= 1,
          "control: session #0 loaded P2 without salts, and the fake DC answered it with bad_server_salt (" +
              td::to_string(cold_bad_salts) + "), as a server does; its requests arrived after the round trip");
    answer_tags(*server, u);
    wait_responses(driver, *c2, u);
    close_instance(driver, *c2);
    server->dc->stop();
  }

  // ================================================================== cancel and fallback
  if (want(only, "S5")) {
    auto server = create_server(rsa, fingerprint);
    Sampler sampler(server->dc.get());
    string dir_d = work_dir + "/d";
    string dir_e = work_dir + "/e";
    std::printf(
        "S5 a restart is cancelled during the preparation, then after "
        "it; the fallback successor\n");
    auto d = open_instance(driver, *server, dir_d, "D", N, start_options(false));
    bool d_up = wait_sessions_with_keys(driver, *server, N - 1);
    baseline(d->ready && d_up, "D runs 3 main sessions");

    // cancelled while the bind is held by the server
    server->hold_binds = true;
    auto t_prep = now();
    driver.call(d->client, set_option({"xprepare_successor_key", 'b', 1}));
    auto end = now() + 5;
    while (server->binds_since(t_prep).empty() && now() < end) {
      driver.pump(0.01);
    }
    auto binds = server->binds_since(t_prep);
    uint64 P3 = created_since(*server, t_prep).empty() ? 0 : created_since(*server, t_prep)[0].id;
    uint64 prep_session = binds.empty() ? 0 : binds[0].session_id;
    auto t_cancel = now();
    auto r_cancel = driver.call(d->client, set_option({"xprepare_successor_key", 'e', 0}));
    // the cancel closes the preparing session, while the server still holds its bind (the safety net of a failure: 10 s)
    for (int i = 0; i < 1000 && prep_session != 0 && session_closed_at(*server, prep_session) == 0; i++) {
      driver.pump(0.01);
    }
    bool closed_while_held = prep_session != 0 && session_closed_at(*server, prep_session) != 0;
    server->release_held_binds();  // the answer comes too late
    server->hold_binds = false;
    driver.pump(1.5);
    auto ready = driver.option_updates(d->client, "xsuccessor_key_ready", t_prep);
    bool got_true = false;
    for (auto &update : ready) {
      got_true |= update.value == "true";
    }
    patch(P3 != 0 && !binds.empty() && binds[0].key_id == P3, "the preparation created a key and sent the bind");
    patch(ok_result(r_cancel) && closed_while_held,
          "cancelling closes the preparing session, while the server still holds its bind");
    baseline(!got_true,
             "a cancelled preparation never reports the key as "
             "ready, even when the bind is answered later");
    baseline(saved_successor_key(driver, *d, work_dir + "/d-copy").empty(), "nothing is saved in the binlog");
    size_t drop_count = 0;
    auto except = last_drop(*server, t_cancel, &drop_count);
    patch(
        P3 != 0 && drop_count > 0 && except.count(P3) == 0 && except.count(K0) && except.count(K1) && except.count(K2),
        "D's watchdog drops the unused key: except " + ids(except));

    // cancelled after the key was ready
    auto t_prep4 = now();
    driver.call(d->client, set_option({"xprepare_successor_key", 'b', 1}));
    auto t_ready4 = driver.wait_option(d->client, "xsuccessor_key_ready", "true", t_prep4, 10);
    auto P4 = created_since(*server, t_prep4).empty() ? 0 : created_since(*server, t_prep4)[0].id;
    bool saved4 = saved_successor_key(driver, *d, work_dir + "/d-copy").id() == P4;
    auto t_cancel4 = now();
    driver.call(d->client, set_option({"xprepare_successor_key", 'e', 0}));
    driver.pump(1.5);
    bool erased4 = saved_successor_key(driver, *d, work_dir + "/d-copy").empty();
    except = last_drop(*server, t_cancel4, &drop_count);
    patch(t_ready4 != 0 && P4 != 0 && saved4 && erased4,
          "a ready key is saved, and cancelling the restart erases it from the "
          "binlog");
    patch(drop_count > 0 && except.count(P4) == 0 && except.count(K0) && except.count(K1) && except.count(K2),
          "and D's watchdog drops it: except " + ids(except));
    auto f = make_tags("f", 4);
    send_tags(driver, *d, f);
    bool f_arrived = wait_arrivals(driver, *server, f);
    baseline(f_arrived && tag_keys(*server, f).count(P3) == 0 && tag_keys(*server, f).count(P4) == 0,
             "D kept working on its own keys");

    // the fallback: a successor without a prepared key creates its own, as without the patch
    cut(driver, *d, dir_e);
    auto t_cut = now();
    auto e = open_instance(driver, *server, dir_e, "E", -1, start_options(true));
    auto g = make_tags("g", 4);
    send_tags(driver, *e, g);
    bool g_arrived = wait_arrivals(driver, *server, g, 10);
    auto e_created = created_since(*server, t_cut);
    auto e_keys = tag_keys(*server, g);
    auto a_g = server->get_arrivals();
    double first_g = 1e100;
    for (auto &tag : g) {
      if (!a_g[tag].empty()) {
        first_g = std::min(first_g, a_g[tag][0].time);
      }
    }
    std::set<string> before_first;
    size_t unencrypted_before_first = 0;
    for (auto &msg : wire(*server, t_cut, first_g)) {
      unencrypted_before_first += msg.key == "none";
      if (msg.key == "none" || msg.name == "auth.bindTempAuthKey") {
        before_first.insert(msg.name);
      }
    }
    std::printf(
        "  E: %zu keys created; requests with %s; first request at the fake DC "
        "%.3f s after "
        "setTdlibParameters, after %zu unencrypted messages and a bind (%s)\n",
        e_created.size(), ids(e_keys).c_str(), g_arrived ? first_g - e->start : -1.0, unencrypted_before_first,
        [&] {
          string r;
          for (auto &name : before_first) {
            r += (r.empty() ? "" : ", ") + name;
          }
          return r;
        }()
            .c_str());
    baseline(e->ready && g_arrived && e_created.size() == 1 && e_keys.size() == 1 && *e_keys.begin() == e_created[0].id,
             "the successor without a prepared key creates and binds its own "
             "key (the fallback, as today)");
    baseline(count_log({"Loaded successor tmp_auth_key"}, t_cut) == 0, "and loads nothing");
    answer_tags(*server, concat({f, g}));
    wait_responses(driver, *d, f);
    wait_responses(driver, *e, g);
    baseline(exactly_once(driver, *server, *d, f) && exactly_once(driver, *server, *e, g),
             "D's and E's requests finished once");
    close_instance(driver, *d);
    close_instance(driver, *e);
    server->dc->stop();
  }

  // ================================================================== control: a prepared key without its salts
  if (want(only, "S6")) {
    auto server = create_server(rsa, fingerprint);
    string dir_g = work_dir + "/g";
    string dir_h = work_dir + "/h";
    std::printf(
        "S6 control: the copy holds the prepared key without its salts, as with the former td-patch 0004, which "
        "saved no salts\n");
    auto g = open_instance(driver, *server, dir_g, "G", N, start_options(false));
    bool g_up = wait_sessions_with_keys(driver, *server, N - 1);
    auto t_prep = now();
    driver.call(g->client, set_option({"xprepare_successor_key", 'b', 1}));
    auto t_ready = driver.wait_option(g->client, "xsuccessor_key_ready", "true", t_prep, 10);
    uint64 P5 = created_since(*server, t_prep).empty() ? 0 : created_since(*server, t_prep)[0].id;
    cut(driver, *g, dir_h);
    with_pmc(dir_h, [](auto &pmc, auto &config) { pmc.erase("tmp_auth_successor_salts"); });
    auto t_cut = now();
    auto h = open_instance(driver, *server, dir_h, "H", -1, start_options(true));
    auto k = make_tags("k", 4);
    send_tags(driver, *h, k);
    bool k_arrived = wait_arrivals(driver, *server, k);
    auto h_bad_salts = bad_salts(*server, P5, t_cut);
    std::printf("  H: bad_server_salt answers: %zu\n", h_bad_salts);
    baseline(g->ready && g_up && h->ready, "G runs 3 main sessions, and H is authorized from the copy");
    patch(t_ready != 0 && P5 != 0 && k_arrived && h_bad_salts >= 1,
          "H loaded the key without salts, so its first message carried the salt of the permanent key and got "
          "bad_server_salt (" +
              td::to_string(h_bad_salts) + ")");
    answer_tags(*server, k);
    wait_responses(driver, *h, k);
    patch(tag_keys(*server, k) == std::set<uint64>{P5} && exactly_once(driver, *server, *h, k),
          "after the round trip H's requests used the prepared key and finished once");
    close_instance(driver, *g);
    close_instance(driver, *h);
    server->dc->stop();
  }

  std::printf("baseline: %d passed, %d failed; patch: %d passed, %d failed\n", baseline_passed, baseline_failed,
              patch_passed, patch_failed);
  bool ok = baseline_failed == 0 && (expect_unpatched ? patch_passed == 0 : patch_failed == 0);
  std::printf("%s\n", ok ? (expect_unpatched ? "ALL OK (unpatched TDLib)" : "ALL OK (patched TDLib)") : "FAILED");
  std::fflush(stdout);
  std::_Exit(ok ? 0 : 1);
}

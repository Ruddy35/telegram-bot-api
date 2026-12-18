// Offline test of the main sessions of a bot across a hot handover, the ground of session continuation (the root fix of
// the losses at the close of the retired TDLib instance), through the real TDLib code, without network.
//
// The fake DC (fake_dc.h) runs the MTProto session layer of a server (FakeDc::set_session_layer): a server seq_no and
// an outbox of unacknowledged content-related messages per (key_id, session_id), a queue for messages to a session
// without a connection, the re-send of the outbox on a new connection of the session, new_session_created for an
// unknown session, the checks of the client's msg_id and seq_no, and a record of two live connections of one session.
// As in successor_key_test.cpp all instances of the bot share one fake DC, which creates keys with a test RSA key,
// which TDLib trusts through the test-only patch handover/0007-test-only-trust-test-rsa-key.patch. It answers pings,
// acknowledges queries, answers help.getConfig (tmp_sessions = 4), getNearestDc, dropTempAuthKeys and bindTempAuthKey,
// and answers getState and getDifference from a log of new messages with PTS. A message of the log in the omit mode
// (M2) is covered by the PTS of a getDifference, but not returned by it: Telegram's answers of getDifference sometimes
// omit a message, which was already pushed (docs/hot-handover/README.md, the losses "overlap" and "unseen").
//
// N = 4 main sessions allowed (the policy "reserve 1": an instance runs 3; a successor starts with 1 and grows to 3
// after its predecessor closed). The database of the first instance has saved bound temporary keys for #0-#3.
//
// C0, the model: a raw MTProto client without TDLib checks the session layer itself: new_session_created, msgs_ack,
// each bad_msg_notification, the queue of a session without a connection and its re-send on the next connection,
// forget_session, and, as a positive control, the record of two live connections of one session.
//
// C1, today's behaviour, without session continuation. A runs main sessions S_0-S_2 on its keys K_0-K_2. The model
// first: A goes offline, a callback query Q1 and a message M1 are queued for S_1, and A gets both, once it reconnects
// S_1, because the fake DC re-sends them in the same session. Then the hot handover: A prepares the key of its
// successor (td-patch 0004), the cut, B starts with one main session on the prepared key, A goes offline (the
// network-off close of the retired instance), a callback query Q2, a message M2 in the omit mode and a message M3 are
// queued for S_2, A closes, and B grows to 3 main sessions on K_1 and K_2 with new session_ids, which get
// new_session_created, so B runs getDifference. The checks marked "today" document the loss, which session
// continuation is to remove: Q2 is never delivered, and M2 is lost in the omit mode; M3, which getDifference returns,
// is delivered by B (a control).
//
// Usage: continuation_test <work dir> <telegram_api.tl> <mtproto_api.tl> [--only=C0,C1]
// Every check must pass: the baseline checks hold the model and today's invariants, the "today" checks the loss.

#include "fake_dc.h"

#include "td/telegram/Client.h"
#include "td/telegram/td_api.h"

#include "td/mtproto/RSA.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/path.h"
#include "td/utils/Slice.h"
#include "td/utils/Time.h"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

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
    bool ok = line.time >= since && line.time <= until;
    for (auto part : parts) {
      ok &= line.text.find(part) != string::npos;
    }
    result += ok;
  }
  return result;
}

uint64 parse_after(const string &text, const string &prefix) {
  auto pos = text.find(prefix);
  return pos == string::npos ? 0 : std::strtoull(text.c_str() + pos + prefix.size(), nullptr, 10);
}

// the session_ids, which TDLib generated for main sessions with the temporary key since the time: "Generate new
// session_id <session_id> for temp auth key <key_id> for main DC2" (Session.cpp)
std::set<uint64> generated_sessions(uint64 key_id, double since, double until = 1e100) {
  std::lock_guard<std::mutex> guard(log_mutex);
  std::set<uint64> result;
  for (auto &line : log_lines) {
    if (line.time >= since && line.time <= until && line.text.find("for main DC2") != string::npos &&
        parse_after(line.text, "for temp auth key ") == key_id) {
      result.insert(parse_after(line.text, "Generate new session_id "));
    }
  }
  result.erase(0);
  return result;
}

// ---------------------------------------------------------------- TDLib driver
struct Received {
  double time;
  int client;
  int64 id;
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
      auto id = response.object->get_id();
      if (response.request_id != 0) {
        responses_[response.request_id] = std::move(response.object);
      } else if (id == td_api::updateAuthorizationState::ID) {
        auto &update = static_cast<td_api::updateAuthorizationState &>(*response.object);
        auth_state_[response.client_id] = update.authorization_state_->get_id();
      } else if (id == td_api::updateOption::ID) {
        auto &update = static_cast<td_api::updateOption &>(*response.object);
        if (update.value_->get_id() == td_api::optionValueBoolean::ID) {
          options_[response.client_id][update.name_].push_back(
              {now(), static_cast<td_api::optionValueBoolean &>(*update.value_).value_ ? 1 : 0});
        }
      } else if (id == td_api::updateNewCallbackQuery::ID) {
        callback_queries_.push_back(
            {now(), response.client_id, static_cast<td_api::updateNewCallbackQuery &>(*response.object).id_});
      } else if (id == td_api::updateNewMessage::ID) {
        auto &update = static_cast<td_api::updateNewMessage &>(*response.object);
        new_messages_.push_back({now(), response.client_id, update.message_->id_});
      }
    } while (now() < end);
  }

  bool wait_auth_state(int client, int32 state_id, double timeout) {
    auto end = now() + timeout;
    while (auth_state_[client] != state_id && now() < end) {
      pump(0.01);
    }
    return auth_state_[client] == state_id;
  }

  // waits for an update of the boolean option to true after the time; returns its time or 0
  double wait_option_true(int client, const string &name, double since, double timeout) {
    auto end = now() + timeout;
    while (true) {
      for (auto &update : options_[client][name]) {
        if (update.first >= since && update.second == 1) {
          return update.first;
        }
      }
      if (now() > end) {
        return 0;
      }
      pump(0.005);
    }
  }

  // updateNewCallbackQuery with the query identifier received by the client (0: by any client)
  size_t callback_query_count(int client, int64 query_id) const {
    return count(callback_queries_, client, query_id);
  }
  // updateNewMessage with the server message received by the client (0: by any client)
  size_t new_message_count(int client, int32 server_message_id) const {
    return count(new_messages_, client, static_cast<int64>(server_message_id) << 20);
  }

  // waits until the predicate holds
  bool wait(const std::function<bool()> &predicate, double timeout) {
    auto end = now() + timeout;
    while (!predicate() && now() < end) {
      pump(0.01);
    }
    return predicate();
  }

 private:
  td::ClientManager client_manager_;
  uint64 next_request_id_ = 1;
  std::map<uint64, td_api::object_ptr<td_api::Object>> responses_;
  std::map<int, int32> auth_state_;
  std::map<int, std::map<string, vector<std::pair<double, int>>>> options_;
  vector<Received> callback_queries_;
  vector<Received> new_messages_;

  static size_t count(const vector<Received> &received, int client, int64 id) {
    size_t result = 0;
    for (auto &r : received) {
      result += (client == 0 || r.client == client) && r.id == id;
    }
    return result;
  }
};

// ---------------------------------------------------------------- checks
int baseline_passed = 0;
int baseline_failed = 0;
int today_passed = 0;
int today_failed = 0;

// a check of the model of the fake DC or of an invariant of today's TDLib
void baseline(bool ok, const string &text) {
  ok ? baseline_passed++ : baseline_failed++;
  std::printf("  [baseline] %s  %s\n", ok ? "PASS" : "FAIL", text.c_str());
}
// a check of today's loss, which session continuation is to remove
void today(bool ok, const string &text) {
  ok ? today_passed++ : today_failed++;
  std::printf("  [today]    %s  %s\n", ok ? "PASS" : "FAIL", text.c_str());
}

string hex(uint64 x) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(x));
  return buf;
}
string ids(const std::set<uint64> &values) {
  string result;
  for (auto value : values) {
    result += (result.empty() ? "" : ",") + hex(value);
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
const int64 USER_ID = 5000001;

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

// an answered updates.getDifference
struct Difference {
  double time;
  uint64 key_id;
  uint64 session_id;
  int32 pts;               // the PTS of the query
  vector<int32> returned;  // the server message identifiers in the answer
  int32 state_pts;         // the PTS of the answer
};

struct Server {
  td::unique_ptr<FakeDc> dc;
  int port = 0;
  std::mutex mutex;
  int32 date = static_cast<int32>(td::Clocks::system());
  struct LoggedMessage {
    int32 message_id;
    int32 pts;
    bool omit;  // M2: getDifference covers its PTS, but doesn't return it
  };
  vector<LoggedMessage> pts_log;  // new messages of the user in the private chat with the bot, by PTS
  int32 state_pts = 100;
  vector<Difference> differences;
  std::map<string, vector<double>> answered;  // query name -> the times of its arrivals

  void handle(FakeDc &fake_dc, const WireMessage &m) {
    if (m.key != "temp" && m.key != "main") {
      return;
    }
    std::lock_guard<std::mutex> guard(mutex);
    answered[m.name].push_back(m.time);
    string answer;
    if (m.name == "auth.bindTempAuthKey" || m.name == "auth.dropTempAuthKeys") {
      answer = tl_bool_true();
    } else if (m.name == "help.getConfig") {
      answer = tl_config(N, date);
    } else if (m.name == "updates.getState") {
      answer = tl_updates_state(state_pts, 50, date);
    } else if (m.name == "updates.getDifference") {
      Difference difference{m.time, m.key_id, m.session_id, m.int_args.empty() ? 0 : m.int_args[0], {}, state_pts};
      vector<string> messages;
      for (auto &logged : pts_log) {
        if (logged.pts > difference.pts && !logged.omit) {
          messages.push_back(message(logged.message_id));
          difference.returned.push_back(logged.message_id);
        }
      }
      answer = state_pts > difference.pts
                   ? tl_difference(messages, {tl_user(USER_ID)}, tl_updates_state(state_pts, 50, date))
                   : tl_difference_empty(date, 1);
      differences.push_back(difference);
    } else if (m.name == "help.getNearestDc") {
      answer = tl_nearest_dc();
    } else if (m.name == "users.getUsers") {
      vector<string> users;
      for (auto user_id : m.long_args) {
        users.push_back(tl_user(user_id));
      }
      answer = Tl().vec(users).s;
    } else {
      answer = tl_rpc_error(400, "FAKE_DC_UNSUPPORTED");
    }
    fake_dc.send_result_to_session(m.session_id, m.msg_id, answer);
  }

  string message(int32 message_id) const {
    return tl_message(message_id, USER_ID, date, "message " + td::to_string(message_id));
  }
  // a new message with the next PTS, logged for getDifference; returns the push of it
  string new_message(int32 message_id, bool omit) {
    std::lock_guard<std::mutex> guard(mutex);
    pts_log.push_back({message_id, ++state_pts, omit});
    return tl_updates({tl_update_new_message(message(message_id), state_pts)}, date, {tl_user(USER_ID)});
  }
  string callback_query(int64 query_id) const {
    return tl_updates({tl_update_bot_callback_query(query_id, USER_ID, 5, "q" + td::to_string(query_id))}, date,
                      {tl_user(USER_ID)});
  }
  size_t answered_since(const string &name, double since) {
    std::lock_guard<std::mutex> guard(mutex);
    size_t result = 0;
    for (auto time : answered[name]) {
      result += time >= since;
    }
    return result;
  }
  vector<Difference> differences_since(double since) {
    std::lock_guard<std::mutex> guard(mutex);
    vector<Difference> result;
    for (auto &difference : differences) {
      if (difference.time >= since) {
        result.push_back(difference);
      }
    }
    return result;
  }

  vector<SessionEvent> events(const string &kind, uint64 session_id = 0, double since = 0) {
    vector<SessionEvent> result;
    for (auto &event : dc->session_events()) {
      if (event.kind == kind && (session_id == 0 || event.session_id == session_id) && event.time >= since) {
        result.push_back(event);
      }
    }
    return result;
  }
  SessionInfo session(uint64 key_id, uint64 session_id) {
    for (auto &info : dc->sessions()) {
      if (info.key_id == key_id && info.session_id == session_id) {
        return info;
      }
    }
    return {};
  }
  // the queued messages of the session since the time, among msg_ids
  size_t queued(uint64 session_id, double since, const std::set<uint64> &msg_ids) {
    size_t result = 0;
    for (auto &event : events("queue", session_id, since)) {
      result += msg_ids.count(event.msg_id);
    }
    return result;
  }
  bool any_live(const std::set<uint64> &session_ids) {
    for (auto &info : dc->sessions()) {
      if (info.is_live && session_ids.count(info.session_id) != 0) {
        return true;
      }
    }
    return false;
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
  server->dc->set_session_layer(true);
  auto *raw = server.get();
  server->dc->set_query_handler([raw](FakeDc &dc, const WireMessage &m) { raw->handle(dc, m); });
  server->port = server->dc->start();
  return server;
}

// ---------------------------------------------------------------- a raw MTProto client
// Just enough of a client for the self-test of the session layer (C0), without TDLib: SOCKS5, the obfuscated
// intermediate transport and MTProto 2.0 messages encrypted with a key known to the fake DC; it never reads answers.
class RawClient {
 public:
  RawClient(int port, uint64 key_id, string key) : key_id_(key_id), key_(std::move(key)) {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    char reply[10];
    ok_ = fd_ >= 0 && connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 &&
          write_all(string("\x05\x01\x00", 3)) && read_exact(reply, 2) &&
          write_all(string("\x05\x01\x00\x01\x7f\x00\x00\x01\x01\xbb", 10)) && read_exact(reply, 10);
    // the header carries the tag 0xeeeeeeee of the intermediate transport and the DC, encrypted with its own bytes
    string header(64, '\0');
    td::Random::secure_bytes(td::MutableSlice(header));
    std::memcpy(&header[56], "\xee\xee\xee\xee\x02\x00\x00\x00", 8);
    output_.init(td::Slice(header).substr(8, 32), td::Slice(header).substr(40, 16));
    string encrypted(64, '\0');
    output_.encrypt(header, encrypted);
    header.replace(56, 8, encrypted.substr(56, 8));
    ok_ = ok_ && write_all(header);
  }
  RawClient(const RawClient &) = delete;
  RawClient &operator=(const RawClient &) = delete;
  ~RawClient() {
    close();
  }
  bool ok() const {
    return ok_;
  }
  void close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }
  // MTProto 2.0, client to server: x = 0
  bool send(uint64 session_id, uint64 msg_id, int32 seq_no, const string &body) {
    string plain = Tl().i64(0x5a17)
                       .i64(session_id)
                       .i64(msg_id)
                       .i32(static_cast<uint32>(seq_no))
                       .i32(static_cast<uint32>(body.size()))
                       .raw(body)
                       .s;
    plain.append(12 + (16 - (plain.size() + 12) % 16) % 16, '\0');
    string hash(32, '\0');
    td::sha256(key_.substr(88, 32) + plain, hash);
    td::UInt128 msg_key;
    std::memcpy(msg_key.raw, hash.data() + 8, 16);
    td::UInt256 aes_key;
    td::UInt256 aes_iv;
    td::mtproto::KDF2(key_, msg_key, 0, &aes_key, &aes_iv);
    string encrypted(plain.size(), '\0');
    td::aes_ige_encrypt(as_slice(aes_key), as_mutable_slice(aes_iv), plain, encrypted);
    string packet = Tl().i64(key_id_).s + raw_bytes(msg_key.raw, 16) + encrypted;
    string frame = Tl().i32(static_cast<uint32>(packet.size())).s + packet;
    output_.encrypt(frame, frame);
    return write_all(frame);
  }

 private:
  int fd_ = -1;
  bool ok_ = false;
  uint64 key_id_;
  string key_;
  td::AesCtrState output_;

  bool write_all(const string &data) {
    return ::send(fd_, data.data(), data.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(data.size());
  }
  bool read_exact(char *buf, size_t size) {
    size_t done = 0;
    while (done < size) {
      auto r = ::read(fd_, buf + done, size - done);
      if (r <= 0) {
        return false;
      }
      done += static_cast<size_t>(r);
    }
    return true;
  }
};

// waits without TDLib until the predicate holds
bool wait_for(const std::function<bool()> &predicate, double timeout) {
  auto end = now() + timeout;
  while (!predicate() && now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

struct Opt {
  string name;
  char kind;  // 'b': boolean true, 'i': integer 1, 'e': empty
};

td_api::object_ptr<td_api::setOption> set_option(const Opt &opt) {
  td_api::object_ptr<td_api::OptionValue> value;
  if (opt.kind == 'b') {
    value = td_api::make_object<td_api::optionValueBoolean>(true);
  } else if (opt.kind == 'i') {
    value = td_api::make_object<td_api::optionValueInteger>(1);
  } else {
    value = td_api::make_object<td_api::optionValueEmpty>();
  }
  return td_api::make_object<td_api::setOption>(opt.name, std::move(value));
}

struct Instance {
  string dir;
  int client = 0;
  double start = 0;
  bool ready = false;
  bool closed = false;
};

// the x-options every instance sets before setTdlibParameters, as the server does at every start (0003 rule)
vector<Opt> start_options(bool is_successor) {
  return {{"xreserved_main_session_count", 'i'},
          {"xsingle_main_session", is_successor ? 'b' : 'e'},
          {"xkeep_temp_auth_keys", is_successor ? 'b' : 'e'},
          {"xinvoke_without_updates", 'e'},
          {"xprepare_successor_key", 'e'},
          {"xsuccessor_key_ready", 'e'}};
}

// with_db: a new fake database; otherwise the database in dir is used as it is
td::unique_ptr<Instance> open_instance(Driver &driver, Server &server, const string &dir, bool with_db,
                                       const vector<Opt> &options) {
  auto instance = td::make_unique<Instance>();
  instance->dir = dir;
  if (with_db) {
    create_fake_db(dir, N, tmp_keys(N), server.port);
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
  parameters->application_version_ = "continuation-test";
  instance->start = now();
  driver.send(instance->client, std::move(parameters));
  instance->ready = driver.wait_auth_state(instance->client, td_api::authorizationStateReady::ID, 15);
  return instance;
}

bool close_instance(Driver &driver, Instance &instance) {
  if (instance.closed) {
    return true;
  }
  instance.closed = true;
  driver.send(instance.client, td_api::make_object<td_api::close>());
  return driver.wait_auth_state(instance.client, td_api::authorizationStateClosed::ID, 15);
}

bool set_network(Driver &driver, Instance &instance, bool is_online) {
  td_api::object_ptr<td_api::NetworkType> type;
  if (is_online) {
    type = td_api::make_object<td_api::networkTypeOther>();
  } else {
    type = td_api::make_object<td_api::networkTypeNone>();
  }
  auto r = driver.call(instance.client, td_api::make_object<td_api::setNetworkType>(std::move(type)));
  return r != nullptr && r->get_id() == td_api::ok::ID;
}

// the cut of a hot handover (0003): xkeep, xinvoke, binlog barrier, copy of the binlog
void cut(Driver &driver, Instance &from, const string &to_dir) {
  driver.call(from.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(from.client, set_option({"xinvoke_without_updates", 'b'}));
  driver.call(from.client, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()));
  td::rmrf(to_dir).ignore();
  td::mkpath(to_dir + "/").ensure();
  td::write_file(to_dir + "/td.binlog", td::read_file_str(from.dir + "/td.binlog").move_as_ok()).ensure();
}

bool want(const string &only, const char *scenario) {
  return only.empty() || (string(",") + only + ",").find(string(",") + scenario + ",") != string::npos;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 4) {
    std::printf("Usage: %s <work dir> <telegram_api.tl> <mtproto_api.tl> [--only=C0,C1]\n", argv[0]);
    return 2;
  }
  string work_dir = argv[1];
  load_tl_names(argv[2], false);
  load_tl_names(argv[3], true);
  string only;
  for (int i = 4; i < argc; i++) {
    string arg = argv[i];
    if (arg.substr(0, 7) == "--only=") {
      only = arg.substr(7);
    }
  }
  td::mkpath(work_dir + "/").ensure();

  auto rsa = generate_rsa_key();
  setenv("XTEST_RSA_PUBLIC_KEY", rsa.public_pem.c_str(), 1);
  auto fingerprint = td::mtproto::RSA::from_pem_public_key(rsa.public_pem).move_as_ok().get_fingerprint();

  td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(
      td_api::make_object<td_api::logStreamFile>(work_dir + "/tdlib.log", 1 << 30, false)));
  td::ClientManager::execute(td_api::make_object<td_api::setLogVerbosityLevel>(2));
  td::ClientManager::set_log_message_callback(2, on_log_message);

  Driver driver;
  const uint64 K1 = TMP_KEY_BASE + 1;
  const uint64 K2 = TMP_KEY_BASE + 2;

  // ================================================================== the model: the session layer of the fake DC
  if (want(only, "C0")) {
    auto server = create_server(rsa, fingerprint);
    auto &dc = *server->dc;
    std::printf("C0 the session layer of the fake DC against a raw MTProto client\n");
    const uint64 RAW_KEY = 0x7100000001;
    const string raw_key(256, 'R');
    dc.add_key(RAW_KEY, "temp", raw_key);
    const uint64 S = 0x5e5510a0001;
    uint64 last_id = static_cast<uint64>(now()) << 32;
    auto next_id = [&] {
      return last_id += 4;
    };
    const string query = Tl().i32(0x1fb33026).s;  // help.getNearestDc, content-related
    // ping_delay_disconnect ping_id:long disconnect_delay:int, the ping of TDLib, not content-related
    auto ping = [](int64 ping_id) {
      return Tl().i32(0xf3427b8c).i64(static_cast<uint64>(ping_id)).i32(75).s;
    };
    auto ack = [](const vector<uint64> &msg_ids) {
      vector<string> items;
      for (auto msg_id : msg_ids) {
        items.push_back(Tl().i64(msg_id).s);
      }
      return Tl().i32(0x62d6b459).vec(items).s;
    };
    auto info = [&] {
      return server->session(RAW_KEY, S);
    };

    auto c1 = td::make_unique<RawClient>(server->port, RAW_KEY, raw_key);
    auto first = next_id();
    bool sent = c1->ok() && c1->send(S, first, 1, query);
    bool created = wait_for([&] { return info().content_count == 2; }, 5);
    auto news = server->events("new_session", S);
    baseline(sent && created && news.size() == 1 && news[0].msg_id == first && info().is_live &&
                 info().unacked.size() == 2 && info().unsent == 0,
             "the first message of a new session got new_session_created for its msg_id; it and the answer wait "
             "in the outbox for an acknowledgment");
    auto unacked = info().unacked;
    c1->send(S, next_id(), 2, ack(unacked));
    bool acked = wait_for([&] { return info().unacked.empty(); }, 5);
    auto acks = server->events("ack", S);
    baseline(acked && acks.size() == 1 && acks[0].value == 2, "msgs_ack removed both from the outbox");

    // the checks of the client's messages; the last accepted message has seq_no 2
    c1->send(S, first, 3, query);        // msg_id not above the last one
    c1->send(S, next_id(), 1, query);    // seq_no below the last one
    c1->send(S, next_id(), 4, query);    // a query with an even seq_no
    c1->send(S, next_id(), 3, ack({}));  // msgs_ack with an odd seq_no
    c1->send(S, next_id(), 2, ping(1));  // accepted: the same even seq_no
    c1->send(S, next_id(), 3, query);    // accepted
    c1->send(S, next_id(), 3, query);    // the same odd seq_no
    c1->send(S, next_id(), 4, ping(2));  // accepted
    bool checked = wait_for([&] { return server->events("bad_msg", S).size() >= 5 && info().last_seq_no == 4; }, 5);
    vector<int32> codes;
    for (auto &event : server->events("bad_msg", S)) {
      codes.push_back(event.value);
    }
    string codes_text;
    for (auto code : codes) {
      codes_text += (codes_text.empty() ? "" : ",") + td::to_string(code);
    }
    size_t accepted_queries = 0;
    for (auto &m : dc.messages()) {
      accepted_queries += m.session_id == S && m.name == "help.getNearestDc";
    }
    baseline(checked && codes == vector<int32>{16, 32, 35, 34, 32} && accepted_queries == 2,
             "bad_msg_notification 16 for a msg_id not above the last one, 32 for a lower seq_no, 35 for a query "
             "with an even seq_no, 34 for msgs_ack with an odd seq_no and 32 for an equal odd seq_no; the bad "
             "messages were ignored, the other ones accepted (codes " +
                 codes_text + ", " + td::to_string(accepted_queries) + " accepted queries)");

    auto live_push = dc.push_to_session(RAW_KEY, S, server->callback_query(1));
    bool sent_live = live_push != 0 && server->events("queue", S).empty() && info().unsent == 0;
    auto c1_connection = news.empty() ? 0 : news[0].connection;
    c1->close();
    bool closed = wait_for([&] { return !info().is_live; }, 5);
    auto queued_push = dc.push_to_session(RAW_KEY, S, server->callback_query(2));
    auto queue = server->events("queue", S);
    baseline(sent_live && closed && queued_push != 0 && queue.size() == 1 && queue[0].msg_id == queued_push &&
                 info().unsent == 1,
             "a push to the live connection was sent at once; after the client closed it, a push was queued");
    auto outbox = info().unacked;
    auto c2 = td::make_unique<RawClient>(server->port, RAW_KEY, raw_key);
    c2->send(S, next_id(), 4, ping(3));
    bool attached = wait_for([&] { return !server->events("attach", S).empty(); }, 5);
    auto attach = server->events("attach", S);
    baseline(attached && attach.size() == 1 && attach[0].other_connection == c1_connection &&
                 attach[0].value == static_cast<int32>(outbox.size()) && outbox.size() >= 2 && info().unsent == 0 &&
                 info().unacked == outbox && server->events("new_session", S).size() == 1,
             "the session on a new connection: the fake DC re-sent all " + td::to_string(outbox.size()) +
                 " unacknowledged messages there, without new_session_created");
    baseline(server->events("duplicate", S).empty(), "no duplicate: the client had closed the first connection");

    auto c3 = td::make_unique<RawClient>(server->port, RAW_KEY, raw_key);
    c3->send(S, next_id(), 4, ping(4));
    bool duplicate = wait_for([&] { return !server->events("duplicate", S).empty(); }, 5);
    auto duplicates = server->events("duplicate", S);
    baseline(duplicate && duplicates.size() == 1 && !attach.empty() &&
                 duplicates[0].other_connection == attach[0].connection,
             "positive control: the session on a third connection, while the second one is open, is recorded as "
             "two live connections of one session");

    auto forgotten = dc.forget_session(RAW_KEY, S);
    c3->send(S, next_id(), 4, ping(5));
    bool renewed = wait_for([&] { return server->events("new_session", S).size() == 2; }, 5);
    baseline(forgotten == outbox.size() && renewed && info().content_count == 1,
             "the server forgot the session with its outbox; the next message got new_session_created again");
    c2->close();
    c3->close();
    dc.stop();
  }

  // ================================================================== today: no continuation
  if (want(only, "C1")) {
    auto server = create_server(rsa, fingerprint);
    string dir_a = work_dir + "/c1-a";
    string dir_b = work_dir + "/c1-b";
    std::printf("C1 today: what Telegram queued for a main session of the retired instance is lost at a handover\n");
    auto a = open_instance(driver, *server, dir_a, true, start_options(false));
    auto three_sessions = [&] {
      return generated_sessions(TMP_KEY_BASE, a->start).size() == 1 && generated_sessions(K1, a->start).size() == 1 &&
             generated_sessions(K2, a->start).size() == 1;
    };
    bool a_up = a->ready && driver.wait(three_sessions, 10);
    driver.pump(1.0);  // the start-up queries finish
    auto s0 = generated_sessions(TMP_KEY_BASE, a->start);
    auto s1 = generated_sessions(K1, a->start);
    auto s2 = generated_sessions(K2, a->start);
    uint64 S0 = s0.empty() ? 0 : *s0.begin();
    uint64 S1 = s1.empty() ? 0 : *s1.begin();
    uint64 S2 = s2.empty() ? 0 : *s2.begin();
    std::set<uint64> a_sessions{S0, S1, S2};
    bool all_new = true;
    for (auto session_id : a_sessions) {
      all_new &= server->events("new_session", session_id).size() == 1;
    }
    baseline(a_up && S0 != 0 && S1 != 0 && S2 != 0,
             "A runs main sessions S_0-S_2 on its saved keys K_0-K_2: " + ids(a_sessions));
    baseline(all_new, "the fake DC answered the first message of each of them with new_session_created");
    baseline(server->answered_since("updates.getState", a->start) > 0,
             "A fetched the state of updates with updates.getState: its fresh database has no PTS");

    std::printf("C1a the model: A goes offline, Q1 and M1 are queued for S_1, A reconnects S_1 and gets both\n");
    auto t_off1 = now();
    bool off1 = set_network(driver, *a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
    auto q1 = server->dc->push_to_session(K1, S1, server->callback_query(1001));
    auto m1 = server->dc->push_to_session(K1, S1, server->new_message(11, false));
    auto info1 = server->session(K1, S1);
    bool queued1 = q1 != 0 && m1 != 0 && info1.unsent >= 2 && server->queued(S1, t_off1, {q1, m1}) == 2;
    baseline(off1 && queued1, "A's connections are closed, and the fake DC queued Q1 and M1 for S_1");
    auto t_on1 = now();
    bool on1 = set_network(driver, *a, true);
    bool got1 = driver.wait(
        [&] { return driver.callback_query_count(a->client, 1001) > 0 && driver.new_message_count(a->client, 11) > 0; },
        10);
    driver.pump(1.0);
    auto attach1 = server->events("attach", S1, t_on1);
    baseline(on1 && got1 && driver.callback_query_count(a->client, 1001) == 1 &&
                 driver.new_message_count(a->client, 11) == 1,
             "A reconnected S_1 and received Q1 and M1 once each");
    baseline(attach1.size() == 1 && attach1[0].value >= 2 && server->events("new_session", S1, t_on1).empty(),
             "S_1 came back on a new connection without new_session_created, and the fake DC re-sent its " +
                 td::to_string(attach1.empty() ? 0 : attach1[0].value) + " unacknowledged messages there");

    std::printf("C1b the hot handover: Q2, M2 (omitted by getDifference) and M3 are queued for S_2 of the retired A\n");
    auto t_prep = now();
    driver.call(a->client, set_option({"xprepare_successor_key", 'b'}));
    auto t_ready = driver.wait_option_true(a->client, "xsuccessor_key_ready", t_prep, 10);
    driver.pump(0.3);
    cut(driver, *a, dir_b);
    auto b_pts = read_pmc(dir_b, "updates.pts");
    auto t_b = now();
    auto b = open_instance(driver, *server, dir_b, false, start_options(true));
    driver.pump(1.5);  // B's first getDifference
    baseline(t_ready != 0 && b->ready, "A prepared the key of its successor, and B started from the copy");
    baseline(b_pts == "101", "B's copy of the database holds PTS 101 of M1 (" + b_pts + ")");
    baseline(!server->differences_since(t_b).empty(), "B ran getDifference at its start");

    auto t_off2 = now();
    bool off2 = set_network(driver, *a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
    auto q2 = server->dc->push_to_session(K2, S2, server->callback_query(2002));
    auto m2 = server->dc->push_to_session(K2, S2, server->new_message(12, true));
    auto m3 = server->dc->push_to_session(K2, S2, server->new_message(13, false));
    baseline(off2 && q2 != 0 && m2 != 0 && m3 != 0 && server->queued(S2, t_off2, {q2, m2, m3}) == 3,
             "A went offline, and the fake DC queued Q2, M2 and M3 for S_2");
    bool a_closed = close_instance(driver, *a);
    baseline(a_closed, "A closed with the network off");

    auto t_resize = now();
    driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
    auto b_grown = [&] {
      return generated_sessions(K1, t_resize).size() == 1 && generated_sessions(K2, t_resize).size() == 1;
    };
    bool grown = driver.wait(b_grown, 10);
    driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
    driver.pump(3.0);  // B's getDifference and anything a server would deliver
    auto b1 = generated_sessions(K1, t_resize);
    auto b2 = generated_sessions(K2, t_resize);
    uint64 B1 = b1.empty() ? 0 : *b1.begin();
    uint64 B2 = b2.empty() ? 0 : *b2.begin();
    baseline(grown && B1 != S1 && B2 != S2, "B grew to 3 main sessions: on K_1 and K_2 it opened new session_ids " +
                                                ids({B1, B2}) + " instead of S_1 and S_2");
    baseline(server->events("new_session", B1, t_resize).size() == 1 &&
                 server->events("new_session", B2, t_resize).size() == 1,
             "the fake DC answered both new sessions with new_session_created");
    bool covered = false;
    bool m3_returned = false;
    for (auto &difference : server->differences_since(t_resize)) {
      covered |= difference.pts <= 101 && difference.state_pts >= 103;
      m3_returned |= std::find(difference.returned.begin(), difference.returned.end(), 13) != difference.returned.end();
    }
    baseline(covered && m3_returned,
             "so B ran getDifference from PTS 101, whose answer moved its PTS to 103, returned M3 and omitted M2");
    baseline(driver.new_message_count(b->client, 13) == 1 && driver.new_message_count(0, 13) == 1,
             "control: B delivered M3, which was queued for S_2 and which getDifference returned, once");
    auto info2 = server->session(K2, S2);
    auto unacked2 = std::set<uint64>(info2.unacked.begin(), info2.unacked.end());
    baseline(!info2.is_live && server->events("attach", S2, t_off2).empty() && unacked2.count(q2) != 0 &&
                 unacked2.count(m2) != 0 && unacked2.count(m3) != 0 && info2.unsent >= 3,
             "nobody connected S_2 after A went offline: the fake DC still holds Q2, M2 and M3 for it, never sent (" +
                 td::to_string(info2.unacked.size()) + " unacknowledged messages, " + td::to_string(info2.unsent) +
                 " never sent)");

    today(driver.callback_query_count(0, 2002) == 0,
          "Q2 is lost: neither A nor B received the callback query queued for S_2 (" +
              td::to_string(driver.callback_query_count(0, 2002)) + " updateNewCallbackQuery)");
    today(driver.new_message_count(0, 12) == 0,
          "M2 is lost in the omit mode: neither A nor B received the message queued for S_2, whose PTS B's "
          "getDifference passed (" +
              td::to_string(driver.new_message_count(0, 12)) + " updateNewMessage)");

    baseline(server->events("bad_msg").empty(), "TDLib's msg_id and seq_no passed every check of the fake DC: " +
                                                    td::to_string(server->events("bad_msg").size()) +
                                                    " bad_msg_notification");
    baseline(server->events("duplicate").empty(), "no session had two live connections at once: " +
                                                      td::to_string(server->events("duplicate").size()) + " cases");
    size_t errors = count_log({"BUG! CALL FOR A DEVELOPER"}) + count_log({"Session failed"}) +
                    count_log({"Receive too old"}) + count_log({"MessageId is too"});
    baseline(errors == 0, "TDLib logged no session error: " + td::to_string(errors) +
                              " lines \"BUG! CALL FOR A DEVELOPER\", \"Session failed\", \"Receive too old\" or "
                              "\"MessageId is too\"");
    std::map<string, size_t> event_counts;
    for (auto &event : server->dc->session_events()) {
      event_counts[event.kind]++;
    }
    string summary;
    for (auto &it : event_counts) {
      summary += (summary.empty() ? "" : ", ") + it.first + " " + td::to_string(it.second);
    }
    std::printf("  session events of the fake DC: %s\n", summary.c_str());
    close_instance(driver, *b);
    server->dc->stop();
  }

  std::printf("baseline: %d passed, %d failed; today: %d passed, %d failed\n", baseline_passed, baseline_failed,
              today_passed, today_failed);
  bool ok = baseline_failed == 0 && today_failed == 0 && baseline_passed + today_passed > 0;
  std::printf("%s\n", ok ? "ALL OK" : "FAILED");
  std::fflush(stdout);
  std::_Exit(ok ? 0 : 1);
}

// Offline end-to-end test of td-patch 0003 (hot handover sessions) and td-patch 0005 (skipped new messages, inexact
// chains of PTS updates, repairs of a single PTS and the lines about updates lost at close, S11-S16; the decision of
// skipped messages and edits by their identity, S17; the matrix of the answers to a repair, S18; the matrix of the
// answers to a repeated send, S19) through the real TDLib code, without network.
//
// A fake DC listens as a local SOCKS5 proxy. The proxy is written into the database of a TDLib instance together
// with fake permanent keys (as test/restart/fake_auth.cpp does) and, optionally, the option session_count and saved
// temporary keys. The fake DC decodes the obfuscated transport, decrypts every MTProto message with the known keys
// and records the chain of wrappers of each query. It never answers, so nothing checked here depends on a server:
// only what TDLib sends and logs; S10-S19 answer and push exactly what the checks need. Run it twice: linked with the
// patched libtdcore all checks must pass; linked with the unpatched one (--expect-unpatched) all baseline checks must
// pass and all checks of the patches must fail. Without td-patch 0005 only the checks of the patch in S11-S19 fail
// (WIRE_TEST_ONLY=S11,S12,S13,S14,S15,S16,S17,S18,S19 with --expect-unpatched passes).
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
#include <tuple>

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
  size_t index;  // the position in the log: the order of the lines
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
  log_lines.push_back({now(), client, message, log_lines.size()});
}

// the position of the next line of the log
size_t log_size() {
  std::lock_guard<std::mutex> guard(log_mutex);
  return log_lines.size();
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

// the lines, which contain all the parts
vector<LogLine> find_log(const vector<LogLine> &lines, std::initializer_list<const char *> parts) {
  vector<LogLine> result;
  for (auto &line : lines) {
    bool ok = true;
    for (auto part : parts) {
      ok &= line.text.find(part) != string::npos;
    }
    if (ok) {
      result.push_back(line);
    }
  }
  return result;
}

// the number after the text in the line, or -1
int64 number_after(const string &line, const string &text) {
  auto pos = line.find(text);
  return pos == string::npos ? -1 : std::atoll(line.c_str() + pos + text.size());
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

  // sends the request; its response is returned by take_response
  uint64 start(int client, td_api::object_ptr<td_api::Function> f) {
    client_manager_.send(client, next_request_id_, std::move(f));
    return next_request_id_++;
  }

  // the response to the request, if it has been received
  td_api::object_ptr<td_api::Object> take_response(uint64 request_id) {
    auto it = responses_.find(request_id);
    if (it == responses_.end()) {
      return nullptr;
    }
    auto result = std::move(it->second);
    responses_.erase(it);
    return result;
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
      } else if (response.object->get_id() == td_api::updateNewMessage::ID) {
        auto &update = static_cast<td_api::updateNewMessage &>(*response.object);
        new_messages_.emplace_back(response.client_id, update.message_->id_);
        if (update.message_->content_ != nullptr && update.message_->content_->get_id() == td_api::messageVideo::ID) {
          last_video_file_id_ = static_cast<td_api::messageVideo &>(*update.message_->content_).video_->video_->id_;
        }
      } else if (response.object->get_id() == td_api::updateMessageSendSucceeded::ID) {
        auto &update = static_cast<td_api::updateMessageSendSucceeded &>(*response.object);
        sent_messages_.emplace_back(response.client_id, update.message_->id_);
      } else if (response.object->get_id() == td_api::updateMessageSendFailed::ID) {
        auto &update = static_cast<td_api::updateMessageSendFailed &>(*response.object);
        send_errors_[std::make_tuple(response.client_id, update.message_->chat_id_, update.old_message_id_)] =
            PSTRING() << update.error_->code_ << ' ' << update.error_->message_;
      } else if (response.object->get_id() == td_api::updateDeleteMessages::ID) {
        auto &update = static_cast<td_api::updateDeleteMessages &>(*response.object);
        if (update.is_permanent_) {
          for (auto message_id : update.message_ids_) {
            deleted_messages_.emplace_back(response.client_id, message_id);
          }
        }
      } else if (response.object->get_id() == td_api::updateMessageEdited::ID) {
        auto &update = static_cast<td_api::updateMessageEdited &>(*response.object);
        edited_messages_.emplace_back(response.client_id, update.message_id_);
      } else if (response.object->get_id() == td_api::updateNewCallbackQuery::ID) {
        auto &update = static_cast<td_api::updateNewCallbackQuery &>(*response.object);
        callback_queries_.emplace_back(response.client_id, update.id_);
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

  // the number of updateNewMessage with the message received by the client
  size_t new_message_count(int client, int64 message_id) const {
    size_t result = 0;
    for (auto &new_message : new_messages_) {
      result += new_message.first == client && new_message.second == message_id;
    }
    return result;
  }

  // the number of updateMessageSendSucceeded with the message received by the client
  size_t sent_message_count(int client, int64 message_id) const {
    size_t result = 0;
    for (auto &sent_message : sent_messages_) {
      result += sent_message.first == client && sent_message.second == message_id;
    }
    return result;
  }

  // the error of updateMessageSendFailed of the message with the temporary identifier, or an empty string
  string send_error(int client, int64 chat_id, int64 old_message_id) const {
    auto it = send_errors_.find(std::make_tuple(client, chat_id, old_message_id));
    return it == send_errors_.end() ? string() : it->second;
  }

  // the file of the last received message with a video
  int32 last_video_file_id() const {
    return last_video_file_id_;
  }

  // the number of permanent deletions of the message, of which the client was told by updateDeleteMessages
  size_t deleted_message_count(int client, int64 message_id) const {
    size_t result = 0;
    for (auto &deleted_message : deleted_messages_) {
      result += deleted_message.first == client && deleted_message.second == message_id;
    }
    return result;
  }

  // the number of updateMessageEdited of the message (in any chat) received by the client
  size_t edited_message_count(int client, int64 message_id) const {
    size_t result = 0;
    for (auto &edited_message : edited_messages_) {
      result += edited_message.first == client && edited_message.second == message_id;
    }
    return result;
  }

  // the number of updateNewCallbackQuery with the query identifier received by the client
  size_t callback_query_count(int client, int64 query_id) const {
    size_t result = 0;
    for (auto &query : callback_queries_) {
      result += query.first == client && query.second == query_id;
    }
    return result;
  }

 private:
  td::ClientManager client_manager_;
  uint64 next_request_id_ = 1;
  std::map<uint64, td_api::object_ptr<td_api::Object>> responses_;
  std::map<int, int32> auth_state_;
  vector<std::pair<int, int64>> new_messages_;
  vector<std::pair<int, int64>> sent_messages_;
  std::map<std::tuple<int, int64, int64>, string> send_errors_;
  int32 last_video_file_id_ = 0;
  vector<std::pair<int, int64>> deleted_messages_;
  vector<std::pair<int, int64>> edited_messages_;
  vector<std::pair<int, int64>> callback_queries_;
};

// ---------------------------------------------------------------- checks
bool expect_unpatched = false;
int baseline_failed = 0;
int patch_failed = 0;
int patch_passed = 0;
int baseline_passed = 0;

// kind 'B': baseline, true with and without the patch; kind 'P': true only with the patch (0005 in S11-S16)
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
td_api::object_ptr<td_api::setOption> set_integer(const string &name, int64 value) {
  return td_api::make_object<td_api::setOption>(name, td_api::make_object<td_api::optionValueInteger>(value));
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
  if (std::getenv("WIRE_TEST_DUMP") != nullptr) {  // for debugging: the log of the instance
    for (auto &line : get_log(instance.client, instance.start)) {
      std::printf("  | %s", line.text.c_str());
    }
  }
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

// waits until the fake DC receives a query with the name (and the tag, if it isn't null) after the time
const WireMessage *wait_query(Driver &driver, FakeDc &dc, vector<WireMessage> &storage, const string &name,
                              double since, double timeout = 10, const char *tag = nullptr) {
  auto end = now() + timeout;
  while (now() < end) {
    storage = dc.messages();
    for (auto &m : storage) {
      if (m.is_query && m.name == name && m.time >= since && (tag == nullptr || m.tag == tag)) {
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

// ---------------------------------------------------------------- S18: the matrix of the answers to a repair
// Message 50 of PTS 100 was delivered, the push of message 52 with PTS 102 is held, and TDLib repairs PTS 101: it
// requests updates.getDifference from PTS 100 with pts_limit = 1. The fake DC answers as the Telegram server did in all
// 18836 repairs of a production log: with one update X and with the PTS of X in the state. X is the missing update
// itself (its identifier is greater than the one of the held message: the server gave the PTS in another order), a later
// one, while the missing update is message 51, or the held one. With held_count 2 the held update isn't message 52, but
// a deletion of 2 messages with PTS 103 and pts_count 2, as the result of an own messages.deleteMessages in most of the
// repairs, whose answer v10.3.6 and vanilla TDLib ignored, though the gap was open. A script is an order of events:
// R  the answer to the repair with X; R- without updateMessageID of an own message; R2 with message 51 and X;
//    RT with X and an update, which has no PTS of the common box; R0 without an update, which the server never sent
// D  TDLib requests the full getDifference; F its answer with the messages and the PTS of RepairCase::fill
// P  the push of X; M the push of message 51 with PTS 101
// S, U  the result of messages.sendMessage for the own message X as updateShortSentMessage or as updates
struct RepairCase {
  enum class Kind { Incoming, Service, Own, Edit, Delete } kind;
  int32 pts;     // of X: 101, 102 or 103
  string known;  // reply: the chat has X, but the bot didn't receive it; old: X was sent long ago
  string fill;   // <message identifiers>/<PTS>: a full getDifference, which can pass X or M51 without returning it
  string script;
  int32 held_count = 1;  // pts_count of the first held update

  int32 message_id() const {
    return kind == Kind::Edit || kind == Kind::Delete ? 50 : pts == 102 ? 52 : 53;
  }
  string name() const {
    const char *kinds[] = {"message", "service message", "own message", "edit", "deletion"};
    return PSTRING() << kinds[static_cast<int>(kind)] << " with PTS " << pts << (known.empty() ? "" : ", ") << known
                     << (held_count == 1 ? "" : ", a held deletion of 2 messages") << ", getDifference " << fill << ": "
                     << script;
  }
};

vector<RepairCase> get_repair_cases() {
  using Kind = RepairCase::Kind;
  vector<RepairCase> cases;
  int32 held_count = 1;
  auto add = [&](Kind kind, int32 pts, const string &known, const vector<string> &fills,
                 const vector<string> &scripts) {
    for (auto &fill : fills) {
      for (auto &script : scripts) {
        cases.push_back({kind, pts, known, fill, script, held_count});
      }
    }
  };
  for (auto kind : {Kind::Incoming, Kind::Service}) {
    bool is_full = kind == Kind::Incoming;
    add(kind, 101, "", is_full ? vector<string>{"52/102", "53,52/102"} : vector<string>{"52/102"},
        {"R", "R P", "P R", "F R", "F R P", "D R F", "D R F P", "D P R F"});
    add(kind, 103, "",
        is_full ? vector<string>{"51,52/102", "51,52/103", "51,52,53/103", "51,52,54/104"}
                : vector<string>{"51,52/103"},
        {"R F", "R F P", "R P F", "F R", "F R P", "F P R", "D R F", "D R F P"});
    add(kind, 103, "", {"52/102"}, {"R M", "R M P", "M R", "M R P", "M P R"});
  }
  add(Kind::Incoming, 102, "", {"51/102", "51,52/102", "51,54/104"}, {"R F", "R M", "F R", "R P F"});
  add(Kind::Incoming, 101, "reply", {"52/102"}, {"R", "R P", "P R", "F R", "D R F"});
  add(Kind::Incoming, 103, "reply", {"51,52/103"}, {"R F", "R M", "M R"});
  add(Kind::Incoming, 101, "old", {"52/102"}, {"R", "R P"});
  add(Kind::Incoming, 103, "reply old", {"51,52/102"}, {"R F", "M R P"});
  add(Kind::Incoming, 103, "", {"51,52/103", "52/103", "51,52,53/103"}, {"R2 F", "R2 M", "M R2", "F R2", "D R2 F"});
  add(Kind::Incoming, 101, "", {"52/102"}, {"RT", "F RT", "P R0", "F P R0"});
  // the result of messages.sendMessage in every place of the order, or never
  auto add_own = [&](int32 pts, const string &fill, const vector<string> &events) {
    for (string answer : {"R", "R-"}) {
      vector<string> scripts;
      for (string result : {"S", "U", ""}) {
        // the result with the missing PTS closes the gap, so TDLib requests no getDifference after it
        size_t first_place = !result.empty() && pts == 101 && events[0] != "R" ? 1 : 0;
        for (size_t place = first_place; place <= (result.empty() ? 0 : events.size()); place++) {
          string script;
          for (size_t i = 0; i <= events.size(); i++) {
            for (auto &event : {i == place ? result : string(), i < events.size() ? events[i] : string()}) {
              if (!event.empty()) {
                script += (script.empty() ? "" : " ") + (event == "R" ? answer : event);
              }
            }
          }
          // without updateMessageID only the result confirms the message
          if (!result.empty() || answer == "R") {
            scripts.push_back(script);
          }
        }
      }
      add(Kind::Own, pts, "", {fill}, scripts);
    }
  };
  add_own(101, "52/102", {"R"});
  add_own(101, "52/102", {"F", "R"});
  add_own(101, "52/102", {"D", "R", "F"});
  add_own(103, "51,52/103", {"R", "F"});
  add_own(103, "51,52/102", {"R", "M"});
  add_own(103, "51,52/102", {"M", "R"});
  add_own(103, "51,52,54/104", {"D", "R", "F"});
  add(Kind::Edit, 101, "", {"52/102"}, {"R", "R P", "P R", "F R", "F R P", "D R F"});
  add(Kind::Edit, 103, "", {"51,52/102", "51,52/103"}, {"R F", "R F P", "R M", "M R", "M R P", "F R"});
  // a deletion, which getDifference passed, isn't applied, as any skipped one: a bot receives no deletions
  add(Kind::Delete, 101, "", {"52/102"}, {"R", "R P", "P R"});
  add(Kind::Delete, 103, "", {"51,52/102"}, {"R F", "R F P", "R M", "M R", "M P R"});
  held_count = 2;
  for (auto kind : {Kind::Incoming, Kind::Service, Kind::Edit}) {
    add(kind, 101, "", kind == Kind::Incoming ? vector<string>{"/103", "53/103"} : vector<string>{"/103"},
        {"R", "R P", "P R", "F R", "F R P", "D R F", "D R F P", "D P R F"});
  }
  add_own(101, "/103", {"R"});
  add_own(101, "/103", {"F", "R"});
  add_own(101, "/103", {"D", "R", "F"});
  add(Kind::Incoming, 104, "", {"51/103", "51,53/104"}, {"R F", "R M", "F R", "M R"});
  return cases;
}

// returns what is wrong or an empty string
string run_repair_case(Driver &driver, const string &work_dir, const string &name, const RepairCase &c) {
  using Kind = RepairCase::Kind;
  auto date = static_cast<int32>(td::Clocks::system());
  const int64 user_id = 5000001;
  const string user = tl_user(user_id);
  const string bot = Tl().i32(0xb1b8cc83).i32(1 | 2 | 1024 | 16384).i32(0).i64(123456).i64(0x1234)
                         .raw(tl_string("Bot")).i32(1).s;  // self, bot, access_hash, first_name, bot_info_version
  const auto x = c.message_id();
  string dir = work_dir + "/" + name;
  create_fake_db(dir, 0, {}, 1);  // the real port of the fake DC is set by open_instance
  with_pmc(dir, [&](auto &pmc, auto &config) {
    pmc.set("updates.pts", "99");
    pmc.set("updates.qts", "50");
    pmc.set("updates.date", td::to_string(date - 10));
  });
  auto inst = open_instance(driver, work_dir, name, 0, {}, {}, false, dir);
  auto &dc = *inst.dc;
  dc.set_auto_service(true);
  vector<WireMessage> wire;
  auto *first = wait_query(driver, dc, wire, "updates.getDifference", 0, 10, "");
  if (!inst.ready || first == nullptr) {
    return "the instance isn't ready";
  }
  auto connection = first->connection;
  bool ok = dc.send_result(connection, first->msg_id, tl_difference_empty(date, 1));

  auto count = [&](int32 id) {
    return driver.new_message_count(inst.client, static_cast<int64>(id) << 20);
  };
  auto message = [&](int32 id) {
    auto peer = Tl().i32(0x59511722).i64(static_cast<uint64>(user_id)).s;
    bool is_x = id == x;
    auto message_date = static_cast<uint32>(is_x && c.known.find("old") != string::npos ? date - 1000 : date);
    if (is_x && c.kind == Kind::Service) {  // messageService with messageActionCustomAction
      return Tl().i32(0x7a800e0a).i32(0).i32(static_cast<uint32>(id)).raw(peer).i32(message_date).i32(0xfae69f56)
          .raw(tl_string("secret text")).s;
    }
    bool is_own = is_x && c.kind == Kind::Own;
    bool is_edit = is_x && c.kind == Kind::Edit;
    Tl tl;
    tl.i32(0x7600b9d3).i32((is_own ? 2 | 256 : 0) | (is_edit ? 1 << 15 : 0)).i32(0).i32(static_cast<uint32>(id));
    if (is_own) {
      tl.i32(0x59511722).i64(123456);  // from_id: the bot of the fake database
    }
    tl.raw(peer).i32(message_date).raw(tl_string("secret text " + td::to_string(id) + (is_edit ? " edited" : "")));
    if (is_edit) {
      tl.i32(static_cast<uint32>(date + 4));
    }
    return tl.s;
  };
  auto push_message = [&](int32 id, int32 pts, const string &body) {
    ok &= dc.send_push(connection, tl_updates({tl_update_new_message(body, pts)}, date, {user, bot}));
    driver.pump(0.03);
  };
  auto wait = [&](const std::function<bool()> &condition) {
    auto end = now() + 10;
    while (!condition() && now() < end) {
      driver.pump(0.02);
    }
    return condition();
  };
  push_message(50, 100, tl_message(50, user_id, date, "secret text 50"));
  ok &= wait([&] { return count(50) == 1; });  // the user is known from now on

  if (c.known.find("reply") != string::npos) {
    driver.send(inst.client, td_api::make_object<td_api::getMessage>(user_id, static_cast<int64>(x) << 20));
    auto *query = wait_query(driver, dc, wire, "messages.getMessages", 0, 10, "");
    ok &= query != nullptr && dc.send_result(query->connection, query->msg_id,
                                             Tl().i32(0x1d73e7ea).vec({message(x)}).vec({}).vec({}).vec({user, bot}).s);
    auto loaded = driver.call(
        inst.client, td_api::make_object<td_api::getMessageLocally>(user_id, static_cast<int64>(x) << 20));
    for (auto end = now() + 10; now() < end && (loaded == nullptr || loaded->get_id() != td_api::message::ID);) {
      loaded = driver.call(inst.client,
                           td_api::make_object<td_api::getMessageLocally>(user_id, static_cast<int64>(x) << 20));
    }
    ok &= loaded != nullptr && loaded->get_id() == td_api::message::ID && count(x) == 0;
  }
  WireMessage send_query;
  if (c.kind == Kind::Own) {
    driver.send(inst.client,
                td_api::make_object<td_api::sendMessage>(
                    user_id, nullptr, nullptr, nullptr, nullptr,
                    td_api::make_object<td_api::inputMessageText>(
                        td_api::make_object<td_api::formattedText>("secret text " + td::to_string(x),
                                                                   vector<td_api::object_ptr<td_api::textEntity>>()),
                        nullptr, false)));
    auto *query = wait_query(driver, dc, wire, "messages.sendMessage", 0, 10);
    if (query == nullptr || query->long_args.size() != 2) {
      return "no messages.sendMessage";
    }
    send_query = *query;
  }
  auto update_message_id = [&] {  // updateMessageID
    return Tl().i32(0x4e90bfd6).i32(static_cast<uint32>(x)).i64(static_cast<uint64>(send_query.long_args[1])).s;
  };
  // the update X with a PTS; a deletion in an answer of getDifference has pts_count 0
  auto update_x = [&](bool is_answer) {
    return c.kind == Kind::Delete ? is_answer ? Tl().i32(0xa20db0e5).vec({Tl().i32(static_cast<uint32>(x)).s})
                                                    .i32(static_cast<uint32>(c.pts)).i32(0).s
                                              : tl_update_delete_messages(x, c.pts)
           : c.kind == Kind::Edit
               ? Tl().i32(0xe40370a3).raw(message(x)).i32(static_cast<uint32>(c.pts)).i32(1).s  // updateEditMessage
               : tl_update_new_message(message(x), c.pts);
  };
  bool is_message = c.kind != Kind::Edit && c.kind != Kind::Delete;
  auto difference = [&](bool is_slice, const vector<int32> &ids, bool has_x, bool has_message_id, bool has_other,
                        int32 state_pts) {
    vector<string> messages;
    vector<string> updates;
    for (auto id : ids) {
      messages.push_back(message(id));
    }
    if (has_x && is_message) {
      messages.push_back(message(x));
    } else if (has_x) {
      updates.push_back(update_x(true));
    }
    if (has_x && c.kind == Kind::Own && has_message_id) {
      updates.push_back(update_message_id());
    }
    if (has_other) {
      updates.push_back(Tl().i32(0x108d941f).i32(0).i64(1000000001).s);  // updateChannelTooLong
    }
    return Tl().i32(is_slice ? 0xa8fb1981 : 0x00f49ca0).vec(messages).vec({}).vec(updates).vec({}).vec({user, bot})
        .raw(tl_updates_state(state_pts, 50, date)).s;
  };

  if (c.held_count == 1) {
    push_message(52, 102, tl_message(52, user_id, date, "secret text 52"));
  } else {
    auto deletion = Tl().i32(0xa20db0e5).vec({Tl().i32(1).s, Tl().i32(2).s}).i32(103).i32(2).s;  // updateDeleteMessages
    ok &= dc.send_push(connection, tl_updates({deletion}, date, {user, bot}));
    driver.pump(0.03);
  }
  vector<WireMessage> repair_wire;
  auto *repair = wait_query(driver, dc, repair_wire, "updates.getDifference", 0, 10, "pts_limit");
  if (repair == nullptr || repair->int_args.empty() || repair->int_args[0] != 100) {
    return "no repair of PTS 101";
  }
  // the messages, which the server gave to the bot in any way, and the last PTS
  std::set<int32> given_ids{50};
  if (c.held_count == 1) {
    given_ids.insert(52);
  }
  if (c.pts != 101) {
    given_ids.insert(51);
  }
  if (is_message && c.kind != Kind::Own) {
    given_ids.insert(x);
  }
  int32 last_pts = td::max(101 + c.held_count, c.pts);
  std::set<uint64> answered{first->msg_id};
  // answers the full getDifference, if it was requested: the first one with the fill of the case, the next ones empty
  bool is_filled = false;
  auto answer_fill = [&] {
    for (auto &m : dc.messages()) {
      if (m.is_query && m.name == "updates.getDifference" && m.tag.empty() && answered.insert(m.msg_id).second) {
        if (is_filled) {
          ok &= dc.send_result(m.connection, m.msg_id, tl_difference_empty(date, 1));
          continue;
        }
        is_filled = true;
        auto parts = td::full_split(c.fill, '/');
        vector<int32> ids;
        bool has_x = false;
        for (auto &part : td::full_split(parts[0], ',')) {
          if (part.empty()) {
            continue;
          }
          auto id = td::to_integer<int32>(part);
          if ((id == x ? c.pts : id + 50) <= m.int_args.at(0)) {
            continue;  // messages 51, 52 and 54 have PTS 101, 102 and 104
          }
          has_x |= id == x;
          if (id != x) {
            ids.push_back(id);
          }
          if (id != x || c.kind != Kind::Own) {
            given_ids.insert(id);
          }
        }
        auto state_pts = td::to_integer<int32>(parts[1]);
        last_pts = td::max(last_pts, state_pts);
        ok &= dc.send_result(m.connection, m.msg_id, difference(false, ids, has_x, true, false, state_pts));
        return true;
      }
    }
    return false;
  };

  for (auto &token : td::full_split(c.script, ' ')) {
    if (token[0] == 'R') {
      ok &= dc.send_result(repair->connection, repair->msg_id,
                           token == "R0" ? tl_difference_empty(date, 1)
                                         : difference(true, token == "R2" ? vector<int32>{51} : vector<int32>(), true,
                                                      token != "R-", token == "RT", c.pts));
    } else if (token == "P") {
      ok &= dc.send_push(connection, tl_updates({update_x(false)}, date, {user, bot}));
    } else if (token == "M") {
      push_message(51, 101, tl_message(51, user_id, date, "secret text 51"));
    } else if (token == "S") {
      ok &= dc.send_result(send_query.connection, send_query.msg_id, tl_short_sent_message(x, c.pts, date));
    } else if (token == "U") {
      ok &= dc.send_result(send_query.connection, send_query.msg_id,
                           tl_updates({update_message_id(), update_x(false)}, date, {user, bot}));
    } else if (token == "D") {
      ok &= wait([&] {
        for (auto &m : dc.messages()) {
          if (m.is_query && m.name == "updates.getDifference" && m.tag.empty() && answered.count(m.msg_id) == 0) {
            return true;
          }
        }
        return false;
      });
    } else {
      ok &= wait(answer_fill) || is_filled;
    }
    driver.pump(0.03);
  }

  // every update once; a fill, which the script doesn't have, is answered too: a changed TDLib can request it
  auto sent = [&] { return driver.sent_message_count(inst.client, static_cast<int64>(x) << 20); };
  auto edited = [&] { return driver.edited_message_count(inst.client, static_cast<int64>(x) << 20); };
  auto deleted = [&] { return driver.deleted_message_count(inst.client, static_cast<int64>(x) << 20); };
  bool is_complete = wait([&] {
    answer_fill();
    return std::all_of(given_ids.begin(), given_ids.end(), [&](int32 id) { return count(id) > 0; }) &&
           (c.kind != Kind::Own || sent() > 0) && (c.kind != Kind::Edit || edited() > 0) &&
           (c.kind != Kind::Delete || deleted() > 0);
  });
  for (int i = 0; i < 5; i++) {  // a repeat needs an event, which is already on its way
    driver.pump(0.05);
    answer_fill();
  }
  close_instance(driver, inst);
  auto saved_pts = copied_state(dir, work_dir + "/" + name + "-copy").first;
  auto log = get_log(inst.client, inst.start);

  string bad = ok ? "" : " a wrong exchange with the fake DC;";
  for (auto id : given_ids) {
    if (count(id) != 1) {
      bad += PSTRING() << (count(id) == 0 ? " LOST " : " REPEATED ") << id << " (x" << count(id) << ");";
    }
  }
  if (c.kind == Kind::Own) {
    if (sent() != 1) {
      bad += PSTRING() << " the send is confirmed x" << sent() << ";";
    }
    // without updateMessageID TDLib can't know that the message is its own, until the result of messages.sendMessage
    if (count(x) != 0 && c.script.find("R-") == string::npos) {
      bad += PSTRING() << " the own message is new x" << count(x) << ";";
    }
  }
  if (c.kind == Kind::Edit && edited() != 1) {
    bad += PSTRING() << " the edit x" << edited() << ";";
  }
  if (c.kind == Kind::Delete && deleted() != 1) {
    bad += PSTRING() << " the deletion x" << deleted() << ";";
  }
  if (is_complete && saved_pts != td::to_string(last_pts)) {
    bad += " the saved PTS is " + saved_pts + ";";
  }
  bool is_unexpected = c.script.find("R2") != string::npos || c.script.find("RT") != string::npos;
  for (auto &line : find_log(log, {"[ 1]"})) {
    // after the updateMessageID the held result of messages.sendMessage isn't needed anymore
    if (!(is_unexpected && line.text.find("Receive unexpected updates with PTS 101") != string::npos) &&
        !(c.kind == Kind::Own &&
          line.text.find("after updateNewMessageId, but was not discarded by PTS") != string::npos)) {
      bad += " an error in the log: " + line.text.substr(0, 200);
    }
  }
  td::rmrf(dir).ignore();
  return bad;
}

void run_repair_matrix(const string &work_dir) {
  auto cases = get_repair_cases();
  constexpr size_t THREAD_COUNT = 6;  // the cases mostly wait for the timeouts of the gaps
  auto only = std::getenv("WIRE_TEST_REPAIR_CASE");  // the number of a case
  vector<string> results(cases.size());
  vector<std::thread> threads;
  std::atomic<size_t> next_case{0};
  for (size_t i = 0; i < THREAD_COUNT; i++) {
    threads.emplace_back([&] {
      Driver driver;
      while (true) {
        auto n = next_case++;
        if (n >= cases.size()) {
          break;
        }
        if (only == nullptr || td::to_integer<size_t>(string(only)) == n + 1) {
          results[n] = run_repair_case(driver, work_dir, "s18-" + str(n + 1), cases[n]);
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  size_t bad_count = 0;
  for (size_t i = 0; i < cases.size(); i++) {
    if (!results[i].empty()) {
      bad_count++;
      std::printf("  BAD %d %s:%s\n", static_cast<int>(i + 1), cases[i].name().c_str(), results[i].c_str());
    }
  }
  check('P', bad_count == 0,
        "in " + str(cases.size() - bad_count) + " of " + str(cases.size()) +
            " cases the bot receives every update of the server once, the send of an own message is confirmed once, an "
            "own message isn't new, and the PTS is the last one");
}

// ---------------------------------------------------------------- S19: the matrix of the answers to a repeated send
// The bot sends a video (messages.sendMedia) or a text (messages.sendMessage) from the PTS B. The fake DC creates the
// message X with the PTS B+1, but answers 500 POSTPONED_TIMEOUT; NetQueryDelayer repeats the query with the same
// random_id in 1 second, and the server answers with the message, which it already has. Messages of the user have the
// PTS B+2, B+3, B+4 and B+5. An answer is one of
// N<p>/<c>  updates with updateMessageID and updateNewMessage with the PTS B+p and pts_count c: c is 0 in the answer to
//           a repeat ("new outgoing messages are received again if random_id coincide", is_allowed_useless_update), and
//           p is the state of the server at that moment, which can be ahead of the PTS of the client
// S<p>/<c>  the same as updateShortSentMessage, for a text
// E<code>   the error RANDOM_ID_DUPLICATE
// and a script is an order of events:
// 2 .. 5    the push of the message of the user with the PTS B+2 .. B+5; m the push of X without updateMessageID
// d         the push of a deletion of 2 messages with the PTS B+4 and pts_count 2 instead of 3 and 4
// |         the wait for the repeated query; A the answer to it
// D         updatesTooLong and the wait for the request of the full getDifference
// F<p><v>   the answer to the full getDifference with everything up to the PTS B+p; X is in it (=), is in it with
//           updateMessageID (+), or isn't in it (-); F<p><v>s is the same as updates.differenceSlice
// r, R<v>   the wait for the request of the repair of the PTS B+1 and the answer to it with X
// C         at the start of the script: the instance has just started cold, and its first getDifference, during which a
//           bot keeps no updates (can_postpone_updates), isn't answered yet
// F<p>~ is an answer with updateMessageID, but without X. After the script the push of a message with the PTS B+6 proves,
// that the client handled everything before it.
// The same in a supergroup with its own PTS, a new one for every case: the messages are updateNewChannelMessage, D is
// updateChannelTooLong, F the answer to updates.getChannelDifference, and the client doesn't know the PTS of the
// supergroup before the script or, if the script begins with K, knows the PTS B.
//
// Two messages with one query: an album of two videos (messages.sendMultiMedia) and a forward of two messages of the
// user (messages.forwardMessages). X has the PTS B+1 and Y the PTS B+2, so the messages of the user have the PTS B+3 ..
// B+6 and the barrier B+7; n is the push of Y without updateMessageID, and d has the PTS B+5. The answer is one of
// N<p>/0    X and Y with the PTS B+p and pts_count 0
// L2/<c>    each of them with its own PTS; L2/1 is the answer to a first query
// P2/1      the first query created only X: X with pts_count 0, and Y as a new message
// T<p>/<c>  the server doesn't create Y (a forwarded message was deleted), and the answer has X alone, so Y fails with
//           the error 400; the message with the PTS B+2 is one of the user
//
// The instances of a hot handover:
// W         the instance becomes the old one (xinvoke_without_updates): the server pushes nothing to it anymore, so the
//           script ends without the late pushes and the barrier, and only the answer, the timers of TDLib and its own
//           requests can end the send; the instance is closed after the case
// B         the next instance starts from a copy of the database of the old one; x is the push of X and u the push of a
//           message of the user (PTS B+2) to it, G<p><v> the answer to its getDifference
// H         as C, but the instance is the next one of a hot handover, which keeps the updates received during its first
//           getDifference
// S=, S+    X is in the differences and repairs, which TDLib requests outside of the script (otherwise, or with S-, the
//           server omits it, as in production)
//
// An edit (messages.editMessage) of the message B of the bot, which gets the PTS B+1: e is its push, D a getDifference,
// whose answer has it, and the answer to the repeat is U<p>/<c>, updateEditMessage with the PTS B+p and pts_count c, or
// E400, the error MESSAGE_NOT_MODIFIED, because the first query changed the message already.
struct SendCase {
  string family;
  string answer;
  string script;
  char chat = 'u';  // u: private chat, s: supergroup, c: broadcast channel
  char kind = 'm';  // m: one message, a: album, f: forward of two messages, e: edit
  // the order can hang or fail with the present TDLib code (VERIFICATION.md): it is reported, but isn't a failure
  bool is_known_defect = false;

  bool is_channel() const {
    return chat != 'u';
  }
};

vector<SendCase> get_send_cases() {
  vector<SendCase> cases;
  // all orders of the events
  auto get_orders = [](vector<string> events) {
    std::sort(events.begin(), events.end());
    vector<string> result;
    do {
      string script;
      for (auto &event : events) {
        script += ' ' + event;
      }
      result.push_back(script);
    } while (std::next_permutation(events.begin(), events.end()));
    return result;
  };
  auto add = [&](const string &family, const vector<string> &answers, const vector<string> &prefixes,
                 const vector<string> &scripts, char chat = 'u', char kind = 'm', bool is_known_defect = false) {
    for (auto &answer : answers) {
      for (auto &prefix : prefixes) {
        for (auto &script : scripts) {
          cases.push_back({family, answer, prefix + script, chat, kind, is_known_defect});
        }
      }
    }
  };
  const vector<string> all_answers{"N1/1", "N1/0", "N2/0", "N3/0", "N4/0"};
  const vector<string> passed{"D F1- |", "m |", "D F1= |"};
  // the client passed the PTS of X before the answer, because getDifference filled the gap, as in production
  for (auto &prefix : passed) {
    string name = prefix[0] == 'm'   ? "passed by the push of X"
                  : prefix[4] == '-' ? "passed by getDifference without X"
                                     : "passed by getDifference with X";
    add("1 " + name, all_answers, {prefix}, get_orders({"A", "2", "3", "4"}));
  }
  add("1 passed by getDifference without X, 4 pushes", {"N2/0", "N3/0", "N4/0"}, {"D F1- |"},
      get_orders({"A", "2", "3", "4", "5"}));
  add("2 sent before the answer", {"N1/1", "N3/0"}, {"| D F1+"}, get_orders({"A", "2", "3", "4"}));
  // the gap at the PTS of X is still open
  add("3 gap at X, its push comes", all_answers, {"|"}, get_orders({"A", "m", "2", "3"}));
  add("4 gap at X, the answer fills it", {"N1/1"}, {"|"}, get_orders({"A", "2", "3"}));
  add("4 gap at X, getDifference fills it", {"N1/0", "N2/0", "N3/0"}, {"|"}, [&] {
    vector<string> scripts;
    for (auto &order : get_orders({"A", "2", "3"})) {
      for (auto fill : {"F3-", "F3=", "F3+"}) {
        scripts.push_back(order + ' ' + fill);
      }
    }
    return scripts;
  }());
  auto get_repair_scripts = [](const vector<string> &orders) {
    vector<string> scripts;
    for (auto &order : orders) {
      for (auto fill : {"R=", "R+"}) {
        scripts.push_back(order.substr(0, order.find('R')) + fill + order.substr(order.find('R') + 1));
      }
    }
    return scripts;
  };
  add("5 gap at X, the repair fills it", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"|"},
      get_repair_scripts({" 2 R A 3", " 2 R 3 A", " 2 3 R A", " 2 r A R 3", " 2 3 r A R"}));
  add("5 gap at X, the repair fills it", {"N1/0", "N2/0", "N3/0"}, {"|"},
      get_repair_scripts({" 2 A R 3", " A 2 R 3", " 2 3 A R", " A 2 3 R"}));
  // getDifference runs
  for (string state : {"1", "2", "3"}) {
    add("6 getDifference runs", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"| D", "D F1- | D"},
        get_orders({"A", "2", "3", "F" + state + "-"}));
  }
  for (string state : {"2", "3"}) {
    add("7 getDifference runs, differenceSlice", {"N2/0", "N3/0", "N4/0"}, {"D F1- | D"},
        get_orders({"A", "2", "3", "F" + state + "-s"}));
  }
  // the PTS of the answer is inside of the range of another update
  add("7 a deletion of 2 messages", {"N2/0", "N3/0", "N4/0"}, {"D F1- |", "m |"}, get_orders({"A", "2", "d", "5"}));
  for (string fill : {"F2-", "F2-s"}) {
    add("7 a deletion of 2 messages, getDifference runs", {"N2/0", "N3/0", "N4/0"}, {"D F1- | D"},
        get_orders({"A", "2", "d", fill}));
  }
  // updateShortSentMessage
  add("8 text, passed", {"S1/1", "S1/0", "S2/0", "S3/0", "S4/0"}, {"D F1- |", "m |"}, get_orders({"A", "2", "3", "4"}));
  add("8 text, gap at X, the answer fills it", {"S1/1"}, {"|"}, get_orders({"A", "2", "3"}));
  add("8 text, gap at X", {"S1/0", "S3/0"}, {"|"}, [&] {
    auto scripts = get_orders({"A", "2", "3"});
    for (auto &script : scripts) {
      script += " F3-";
    }
    return scripts;
  }());
  add("8 text, getDifference runs", {"S1/1", "S2/0", "S3/0"}, {"D F1- | D"}, get_orders({"A", "2", "3", "F2-"}));
  add("9 other answers", {"E400", "E500"}, {"D F1- |"}, {" A 2 3 4", " 2 3 4 A"});
  // the server still creates the message and answers RANDOM_ID_DUPLICATE; the repair or getDifference brings X
  add("9 RANDOM_ID_DUPLICATE, then X", {"E500"}, {"|"},
      {" 2 A R+ 3", " 2 R+ A 3", " A 2 3 R+", " A 2 3 F3+", " 2 F2+ A 3"});
  // the end of the first getDifference of a cold start
  for (bool is_text : {false, true}) {
    add(is_text ? "10 cold start, text" : "10 cold start",
        is_text ? vector<string>{"S1/1", "S1/0", "S2/0"} : vector<string>{"N1/1", "N1/0", "N2/0"}, {"C |"},
        {" A F0- 2 3", " A F1- 2 3", " A F1+ 2 3", " A F2- 3", " 2 A F0- 3", " 2 A F2- 3"});
  }
  // getDifference tells, which message the send created, but doesn't return it; TDLib asks for the message 1 second later
  add("11 updateMessageID alone, X known", {"N1/1"}, {"m |", "D F1= |"}, {" D F2~ 3", " D F1~ 2 3", " D F2~ A 3"});
  add("11 updateMessageID alone, X unknown", {"N1/1"}, {"D F1- |"}, {" D F2~ 3", " D F2~ A 3"});
  // a supergroup
  const vector<string> channel_answers{"N1/1", "N1/0", "N2/0", "N3/0"};
  add("12 supergroup, the first update", channel_answers, {"|"}, get_orders({"A", "2", "3"}), 's');
  add("13 supergroup, passed", channel_answers, {"K D F1- |", "K m |", "K D F1= |"}, get_orders({"A", "2", "3", "4"}),
      's');
  add("14 supergroup, gap at X, its push comes", channel_answers, {"K |"}, get_orders({"A", "m", "2", "3"}), 's');
  for (string state : {"2", "3"}) {
    add("15 supergroup, getChannelDifference runs", {"N1/1", "N1/0", "N2/0"}, {"K | D", "K D F1- | D"},
        get_orders({"A", "2", "3", "F" + state + "-"}), 's');
  }
  add("15 supergroup, getChannelDifference with X runs", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"K | D"},
      get_orders({"A", "2", "3", "F3+"}), 's');
  // the difference ends below the PTS of the held answer: MessagesManager::after_get_channel_difference drops it, as
  // vanilla TDLib does, if another getChannelDifference starts
  add("15 supergroup, the difference ends below", {"N2/0", "N3/0"}, {"K | D", "K D F1- | D"},
      get_orders({"A", "2", "3", "F1-"}), 's', 'm', true);
  add("15 supergroup, the difference ends below", {"N3/0"}, {"K | D", "K D F1- | D"},
      get_orders({"A", "2", "3", "F2-"}), 's', 'm', true);
  add("16 supergroup, updateMessageID alone", {"N1/1", "N1/0", "N2/0"}, {"K m |", "K D F1= |", "K D F1- |"},
      {" D F2~ A 3", " D F1~ A 2 3", " D A F2~ 3"}, 's');
  add("17 channel, the first update", channel_answers, {"|"}, get_orders({"A", "2", "3"}), 'c');
  add("17 channel, passed", channel_answers, {"K D F1- |", "K m |", "K D F1= |"}, get_orders({"A", "2", "3"}), 'c');

  // two messages
  const vector<string> pair_answers{"L2/1", "L2/0", "N2/0", "N3/0", "N4/0"};
  const vector<string> repeated_pair_answers{"L2/0", "N2/0", "N3/0"};
  const vector<string> passed_pair{"D F2- |", "m n |", "D F2= |"};
  const vector<string> passed_x{"D F1- |", "m |", "D F1= |"};
  auto with = [](const string &prefix, vector<string> scripts) {
    for (auto &script : scripts) {
      script = prefix + script;
    }
    return scripts;
  };
  for (char kind : {'a', 'f'}) {
    string name = kind == 'a' ? "album" : "forward";
    add("20 " + name + ", both passed", pair_answers, passed_pair,
        kind == 'a' ? get_orders({"A", "3", "4", "5"}) : get_orders({"A", "3", "4"}), 'u', kind);
    add("21 " + name + ", X passed, the answer has Y", {"L2/1", "P2/1"}, passed_x, get_orders({"A", "3", "4"}), 'u',
        kind);
    add("21 " + name + ", X passed, the push of Y comes", {"L2/0", "N2/0", "N3/0", "N4/0"}, passed_x,
        kind == 'a' ? get_orders({"A", "n", "3", "4"}) : get_orders({"A", "n", "3"}), 'u', kind);
    vector<string> fills;
    for (auto &order : get_orders({"A", "3"})) {
      for (auto fill : {" F3-", " F3=", " F3+"}) {
        fills.push_back(order + fill);
      }
    }
    add("21 " + name + ", X passed, getDifference fills the gap", repeated_pair_answers, passed_x, fills, 'u', kind);
    add("22 " + name + ", gap at X, the answer fills it", {"L2/1"}, {"|"}, get_orders({"A", "3", "4"}), 'u', kind);
    add("22 " + name + ", gap at X, the pushes come", repeated_pair_answers, {"|"}, get_orders({"A", "m", "n", "3"}),
        'u', kind);
    add("22 " + name + ", gap at X, its push comes", {"P2/1"}, {"|"}, get_orders({"A", "m", "3"}), 'u', kind);
    add("22 " + name + ", gap at X, getDifference fills it", repeated_pair_answers, {"|"}, fills, 'u', kind);
    // the server didn't create Y
    add("23 " + name + ", X alone", {"T1/1"}, {"|"}, get_orders({"A", "2", "3"}), 'u', kind);
    add("23 " + name + ", X alone", {"T1/0", "T2/0", "T3/0"}, {"D F1- |"}, get_orders({"A", "2", "3", "4"}), 'u', kind);
    add("23 " + name + ", X alone", {"T1/0", "T2/0", "T3/0"}, {"m |", "D F1= |"}, get_orders({"A", "2", "3"}), 'u',
        kind);
    add("24 " + name + ", RANDOM_ID_DUPLICATE", {"E500"}, {"D F2- |"}, {" A 3 4"}, 'u', kind);
    // a supergroup
    add("30 supergroup, " + name + ", the first update", {"L2/1", "L2/0", "N2/0", "N3/0", "P2/1"}, {"|"},
        get_orders({"A", "3", "4"}), 's', kind);
    add("31 supergroup, " + name + ", both passed", pair_answers, {"K D F2- |", "K m n |", "K D F2= |"},
        get_orders({"A", "3", "4"}), 's', kind);
    add("32 supergroup, " + name + ", X passed", {"L2/1", "P2/1"}, {"K D F1- |", "K m |", "K D F1= |"},
        get_orders({"A", "3", "4"}), 's', kind);
    add("32 supergroup, " + name + ", X passed", repeated_pair_answers, {"K D F1- |", "K m |", "K D F1= |"},
        get_orders({"A", "n", "3"}), 's', kind);
  }
  add("19 album, getDifference runs", pair_answers, {"| D", "D F1- | D", "D F2- | D"},
      get_orders({"A", "3", "4", "F2-"}), 'u', 'a');
  add("19 album, getDifference runs", pair_answers, {"| D", "D F1- | D", "D F2- | D"}, get_orders({"A", "3", "F3-"}),
      'u', 'a');
  add("25 album, updateMessageID alone", {"N2/0"}, {"m n |", "D F2= |", "m |", "D F2- |", "D F1= |"},
      {" D F3~ 4", " D F3~ A 4", " D F2~ 3 4", " D A F3~ 4"}, 'u', 'a');
  add("26 album, a deletion of 2 messages", {"N3/0", "N4/0", "N5/0"}, {"D F2- |", "m n |"},
      get_orders({"A", "3", "d", "6"}), 'u', 'a');
  add("26 album, a deletion of 2 messages, getDifference runs", {"N3/0", "N4/0", "N5/0"}, {"D F2- | D"},
      get_orders({"A", "3", "d", "F3-s"}), 'u', 'a');
  add("33 supergroup, album, getChannelDifference runs", {"L2/1", "L2/0", "N2/0"},
      {"K | D", "K D F1- | D", "K D F2- | D"}, get_orders({"A", "3", "4", "F2-"}), 's', 'a');
  add("33 supergroup, album, getChannelDifference runs", {"L2/1", "L2/0", "N2/0", "N3/0"},
      {"K | D", "K D F1- | D", "K D F2- | D"}, get_orders({"A", "3", "F3-"}), 's', 'a');
  add("33 supergroup, album, getChannelDifference with X or Y runs", {"L2/1", "L2/0", "N2/0", "N3/0"}, {"K | D"},
      get_orders({"A", "3", "F3+"}), 's', 'a');
  add("34 supergroup, album, the difference ends below", {"L2/0", "N2/0"}, {"K | D"},
      get_orders({"A", "3", "4", "F1-"}), 's', 'a', true);
  add("34 supergroup, album, the difference ends below", {"N3/0"}, {"K | D", "K D F1- | D", "K D F2- | D"},
      get_orders({"A", "3", "4", "F2-"}), 's', 'a', true);
  add("35 channel, album", {"L2/1", "L2/0", "N2/0", "N3/0", "P2/1"}, {"|", "K D F1- |"}, get_orders({"A", "3", "4"}),
      'c', 'a');

  // the first getDifference of a new instance: a cold start, and the next instance of a hot handover
  add("40 cold start, album", {"L2/1", "L2/0", "N2/0", "N3/0"}, {"C |"},
      {" A F0- 3 4", " A F1- 3 4", " A F1= 3", " A F1+ 3", " A F2- 3 4", " A F2= 3", " A F2+ 3", " 3 A F0- 4",
       " 3 A F3- 4"},
      'u', 'a');
  add("41 cold start, supergroup", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"C |"}, get_orders({"A", "2", "3"}), 's');
  add("41 cold start, supergroup", {"N1/0", "N3/0"}, {"C K m |"}, get_orders({"A", "2", "3"}), 's');
  for (string fill : {"F0-", "F1-", "F1=", "F1+", "F2-", "F2+"}) {
    add("42 next instance", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"H |"}, get_orders({"A", "2", fill}));
    add("42 next instance, text", {"S1/1", "S1/0", "S2/0", "S3/0"}, {"H |"}, get_orders({"A", "2", fill}));
  }
  add("42 next instance", {"N2/0", "N3/0"}, {"H |"}, get_orders({"A", "2", "3", "F1-"}));
  add("42 next instance, text", {"S2/0", "S3/0"}, {"H |"}, get_orders({"A", "2", "3", "F1-"}));
  for (string fill : {"F0-", "F1-", "F2-", "F2=", "F2+"}) {
    add("43 next instance, album", {"L2/1", "L2/0", "N2/0", "N3/0"}, {"H |"}, get_orders({"A", "3", fill}), 'u', 'a');
  }
  add("44 next instance, supergroup", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"H |"}, get_orders({"A", "2", "3"}), 's');
  add("44 next instance, supergroup", {"N1/0", "N3/0"}, {"H K m |"}, get_orders({"A", "2", "3"}), 's');

  // the old instance of a hot handover: the pushes, which would come after W, don't come
  auto get_retired_orders = [&](const vector<string> &events) {
    std::set<string> result;
    for (auto &order : get_orders(events)) {
      auto pos = order.find('W');
      auto script = order.substr(0, pos + 1);
      for (auto &event : td::full_split(order.substr(pos + 1), ' ')) {
        if (event == "A") {
          script += " A";
        }
      }
      result.insert(script);
    }
    return vector<string>(result.begin(), result.end());
  };
  // retired after the repeat was sent, or before it, so that it is sent in invokeWithoutUpdates
  auto add_retired = [&](const string &family, const vector<string> &answers, const vector<string> &prefixes,
                         const vector<string> &pushes, char chat, char kind) {
    auto events = pushes;
    events.push_back("W");
    auto early = get_retired_orders(events);
    for (auto &script : early) {
      script += " | A";
    }
    events.push_back("A");
    auto late = with(" |", get_retired_orders(events));
    for (auto *scripts : {&early, &late}) {
      add(family, answers, prefixes, *scripts, chat, kind);
    }
  };
  add_retired("50 old instance", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"S-", "S+", "S="}, {"2", "3"}, 'u', 'm');
  add_retired("50 old instance, passed", {"N1/0", "N2/0", "N3/0", "N4/0"}, {"D F1-", "m"}, {"2", "3"}, 'u', 'm');
  add_retired("51 old instance, text", {"S1/1", "S1/0", "S2/0", "S3/0"}, {"S-", "D F1-", "m"}, {"2", "3"}, 'u', 'm');
  add_retired("52 old instance, album", {"L2/1", "L2/0", "N2/0", "N3/0"}, {"S-", "S+", "D F1-", "m", "D F2-"}, {"3"},
              'u', 'a');
  add_retired("53 old instance, supergroup", {"N1/1", "N1/0", "N2/0", "N3/0"}, {"K", "K S+", "K D F1-", "K m"}, {"2"},
              's', 'm');
  add("53 old instance, supergroup, the first update", {"N1/1", "N1/0"}, {""}, {"W | A", "| W A"}, 's');
  for (string fill : {"G1+", "G2+", "G2-"}) {
    add("54 old instance, X comes to the next one", {"N1/0", "N3/0"}, {"| W B", "S+ W B |"},
        get_orders({"A", "x", "u", fill}));
  }

  // an edit; the edit of the message B has the PTS B+1, e is its push, and D the answer to a getDifference with it
  const vector<string> edit_scripts{"| A 2",   "| e A 2", "| A e 2", "| 2 A e",
                                    "e | A 2", "e 2 | A", "D | A 2", "2 | D A"};
  for (char chat : {'u', 's', 'c'}) {
    add("60 edit", {"U1/1", "U1/0", "U2/0"}, {""}, edit_scripts, chat, 'e');
    // the server answers the repeat with MESSAGE_NOT_MODIFIED, because the first query changed the message
    add("61 edit, MESSAGE_NOT_MODIFIED", {"E400"}, {""}, edit_scripts, chat, 'e', true);
  }
  return cases;
}

class SendRunner {
 public:
  struct Result {
    string outcome;
    string bad;    // what is wrong besides the time of the outcome
    string place;  // where the answer to the repeat confirmed the send, from the line of the log
  };

  SendRunner(const string &work_dir, const string &name) : work_dir_(work_dir), name_(name) {
  }
  ~SendRunner() {
    close();
  }

  Result run(const SendCase &c) {
    bool is_starting = c.script[0] == 'C' || c.script[0] == 'H';
    // TDLib closes a connection with a query, which has no answer for a minute, and the fake DC doesn't answer all
    // queries, for example help.getConfig; so an instance is closed earlier
    if (!is_open_ || ++case_count_ > 25 || now() - inst_.start > 40 || is_starting) {
      close();
      open(is_starting, c.script[0] == 'H');
      if (!is_open_) {
        return {"NO INSTANCE", " the instance isn't ready", string()};
      }
    }
    Result result;
    result.outcome = c.kind == 'e' ? do_run_edit(c, result) : do_run(c, result);
    if (!result.bad.empty() || is_retired_ || result.outcome.find("never") != string::npos) {
      close();
    }
    return result;
  }

 private:
  static constexpr int64 USER_ID = 5000001;

  // the answer about one of the sent messages
  struct OwnAnswer {
    int32 number = 0;  // 1 - X, 2 - Y
    int32 pts = 0;
    int32 pts_count = 0;
  };

  string work_dir_;
  string name_;
  Driver driver_;
  Instance inst_;
  Instance next_;            // the next instance of a hot handover, if the script has B
  int next_connection_ = 0;  // of the pushes to it
  bool has_next_ = false;
  bool is_open_ = false;
  int instance_count_ = 0;
  int case_count_ = 0;
  int connection_ = 0;       // of the pushes
  int last_connection_ = 0;  // of the last push or answer
  int32 base_ = 0;           // the PTS of the client before the case; it is the identifier of the last message too
  int32 server_pts_ = 0;     // the state of the server
  int32 date_ = 0;
  int32 open_date_ = 0;
  int32 source_date_ = 0;  // of the messages, which the case forwards
  int64 channel_id_ = 0;   // of the supergroup or the channel of the case, or 0
  bool is_broadcast_ = false;
  int32 common_pts_ = 0;  // the PTS of the common box, which a case with a supergroup doesn't change
  char kind_ = 'm';
  bool is_text_ = false;
  bool has_deletion_ = false;
  bool ok_ = true;
  int32 sent_count_ = 1;    // the messages of the query
  int32 server_count_ = 1;  // those of them, which the server creates
  vector<int64> random_ids_;
  vector<bool> is_given_;  // whether the bot can receive the sent message as a new one, before the send is confirmed
  bool is_answered_ = false;
  bool is_starting_ = false;  // a cold start
  bool is_retired_ = false;   // the old instance of a hot handover
  char served_own_ = '-';     // the sent messages in the differences, which the script doesn't have
  double start_time_ = 0;     // of the case; a former case can have left a query without an answer
  string answer_;
  std::set<uint64> answered_;     // the queries, which the fake DC answered
  int empty_repair_count_ = 0;    // the repairs, for which the server had nothing
  int own_difference_count_ = 0;  // the full getDifference, which the script doesn't have, and the served repairs

  static string user() {
    return tl_user(USER_ID);
  }
  static string bot() {
    return Tl().i32(0xb1b8cc83).i32(1 | 2 | 1024 | 16384).i32(0).i64(123456).i64(0x1234).raw(tl_string("Bot")).i32(1).s;
  }
  static string video() {  // messageMediaDocument, document, documentAttributeVideo, documentAttributeFilename
    double duration = 5;
    return Tl()
        .i32(0x52d8ccd9)
        .i32(1 | 64)
        .i32(0x8fd4c4d8)
        .i32(0)
        .i64(0x7001)
        .i64(0x55)
        .raw(tl_string("ref"))
        .i32(1700000000)
        .raw(tl_string("video/mp4"))
        .i64(1000000)
        .i32(2)
        .vec({Tl().i32(0x43c57c48).i32(2).raw(raw_bytes(&duration, 8)).i32(320).i32(240).s,
              Tl().i32(0x15590068).raw(tl_string("video.mp4")).s})
        .s;
  }
  // channel#d49f34c6 of the supergroup with access_hash, title, chatPhotoEmpty, date and default_banned_rights without
  // a ban (chatBannedRights#9f120418 flags until_date), without which TDLib allows no sends; the bot is a member; in the
  // broadcast channel it is an administrator, who can post, edit and do something else (chatAdminRights#5fb224d5)
  vector<string> chats() const {
    if (channel_id_ == 0) {
      return {};
    }
    if (is_broadcast_) {
      return {Tl().i32(0xd49f34c6)
                  .i32((1u << 5) | (1u << 13) | (1u << 14))
                  .i32(0)
                  .i64(static_cast<uint64>(channel_id_))
                  .i64(0x4321)
                  .raw(tl_string("Channel"))
                  .i32(0x37c1011c)
                  .i32(static_cast<uint32>(date_))
                  .i32(0x5fb224d5)
                  .i32((1u << 1) | (1u << 2) | (1u << 12))
                  .s};
    }
    return {Tl().i32(0xd49f34c6)
                .i32((1u << 8) | (1u << 13) | (1u << 18))
                .i32(0)
                .i64(static_cast<uint64>(channel_id_))
                .i64(0x4321)
                .raw(tl_string("Supergroup"))
                .i32(0x37c1011c)
                .i32(static_cast<uint32>(date_))
                .i32(0x9f120418)
                .i32(0)
                .i32(0x7fffffff)
                .s};
  }
  string updates(const vector<string> &list) const {
    return Tl().i32(0x74ae4240).vec(list).vec({user(), bot()}).vec(chats()).i32(static_cast<uint32>(date_)).i32(0).s;
  }
  // updateNewMessage or updateNewChannelMessage
  string new_message(const string &message, int32 pts, int32 pts_count = 1) const {
    return Tl()
        .i32(channel_id_ == 0 ? 0x1f2b0afd : 0x62ba04d9)
        .raw(message)
        .i32(static_cast<uint32>(pts))
        .i32(static_cast<uint32>(pts_count))
        .s;
  }
  string own_message(int32 id) const {
    auto peer = channel_id_ == 0 ? Tl().i32(0x59511722).i64(static_cast<uint64>(USER_ID)).s
                                 : Tl().i32(0xa2a5371e).i64(static_cast<uint64>(channel_id_)).s;
    Tl tl;
    tl.i32(0x7600b9d3)
        .i32(2 | (is_broadcast_ ? 1u << 14 : 256u) | (kind_ == 'f' ? 4u : 0u) | (is_text_ ? 0u : 512u) |
             (kind_ == 'a' ? 1u << 17 : 0u))
        .i32(0)
        .i32(static_cast<uint32>(id));
    if (!is_broadcast_) {
      tl.i32(0x59511722).i64(123456);
    }
    tl.raw(peer);
    if (kind_ == 'f') {  // messageFwdHeader#4e4df4bb flags from_id date
      tl.i32(0x4e4df4bb).i32(1).i32(0x59511722).i64(static_cast<uint64>(USER_ID));
      tl.i32(static_cast<uint32>(source_date_));
    }
    tl.i32(static_cast<uint32>(date_)).raw(tl_string(is_text_ ? "secret text" : "")).raw(is_text_ ? string() : video());
    if (kind_ == 'a') {
      tl.i64(static_cast<uint64>(1000000 + base_));  // grouped_id
    }
    return tl.s;
  }
  // the message B with the edited text and edit_date
  string edited_message() const {
    Tl tl;
    tl.i32(0x7600b9d3).i32(2 | (is_broadcast_ ? 1u << 14 : 256u) | (1u << 15)).i32(0).i32(static_cast<uint32>(base_));
    if (!is_broadcast_) {
      tl.i32(0x59511722).i64(123456);
    }
    if (channel_id_ == 0) {
      tl.i32(0x59511722).i64(static_cast<uint64>(USER_ID));
    } else {
      tl.i32(0xa2a5371e).i64(static_cast<uint64>(channel_id_));
    }
    return tl.i32(static_cast<uint32>(date_)).raw(tl_string("secret edit")).i32(static_cast<uint32>(date_ + 1)).s;
  }
  string update_edited_message(int32 pts, int32 pts_count) const {  // updateEditMessage or updateEditChannelMessage
    return Tl()
        .i32(channel_id_ == 0 ? 0xe40370a3 : 0x1b3f4df7)
        .raw(edited_message())
        .i32(static_cast<uint32>(pts))
        .i32(static_cast<uint32>(pts_count))
        .s;
  }
  string user_message(int32 id) const {
    if (channel_id_ == 0) {
      return tl_message(id, USER_ID, date_, "secret text");
    }
    if (is_broadcast_) {  // a post of another administrator
      return Tl()
          .i32(0x7600b9d3)
          .i32(1u << 14)
          .i32(0)
          .i32(static_cast<uint32>(id))
          .i32(0xa2a5371e)
          .i64(static_cast<uint64>(channel_id_))
          .i32(static_cast<uint32>(date_))
          .raw(tl_string("secret text"))
          .s;
    }
    return Tl()  // with from_id
        .i32(0x7600b9d3)
        .i32(256)
        .i32(0)
        .i32(static_cast<uint32>(id))
        .i32(0x59511722)
        .i64(static_cast<uint64>(USER_ID))
        .i32(0xa2a5371e)
        .i64(static_cast<uint64>(channel_id_))
        .i32(static_cast<uint32>(date_))
        .raw(tl_string("secret text"))
        .s;
  }
  string update_message_id(int32 number) const {
    return tl_update_message_id(base_ + number, random_ids_[number - 1]);
  }
  bool is_own(int32 id) const {
    return id > base_ && id <= base_ + server_count_;
  }
  bool is_deletion(int32 pts) const {  // whether the PTS belongs to the deletion of 2 messages
    return has_deletion_ && (pts == base_ + server_count_ + 2 || pts == base_ + server_count_ + 3);
  }
  int64 chat_id() const {
    return channel_id_ == 0 ? USER_ID : -1000000000000ll - channel_id_;
  }
  size_t count(int32 id) const {
    return driver_.new_message_count(inst_.client, static_cast<int64>(id) << 20);
  }
  size_t sent(int32 number) const {
    return driver_.sent_message_count(inst_.client, static_cast<int64>(base_ + number) << 20);
  }

  void open(bool is_starting, bool is_next) {
    is_retired_ = false;
    date_ = static_cast<int32>(td::Clocks::system());
    auto name = name_ + "-" + td::to_string(++instance_count_);
    auto dir = work_dir_ + "/" + name;
    // as in production: TDLib keeps no update with pts_count above 1 during getDifference, if session_count is below 2;
    // the next instance of a hot handover uses the only main session with the permanent key, because it would create a
    // new temporary one
    auto keys =
        is_next ? vector<TmpKey>() : tmp_keys_for({"SessionProxy:2:main#0", "SessionProxy:2:main#1"}, 0x7300000001);
    auto session_count = is_next ? 0 : 2;
    create_fake_db(dir, session_count, keys, 1);  // the real port of the fake DC is set by open_instance
    with_pmc(dir, [&](auto &pmc, auto &config) {
      pmc.set("updates.pts", "99");
      pmc.set("updates.qts", "50");
      pmc.set("updates.date", td::to_string(date_ - 10));
    });
    Options options;
    if (is_next) {
      options.emplace_back("xsingle_main_session", 1);  // as the server sets it for the next instance of a handover
    }
    inst_ = open_instance(driver_, work_dir_, name, session_count, keys, options, false, dir);
    auto &dc = *inst_.dc;
    dc.set_auto_service(true);
    vector<WireMessage> wire;
    auto *first = wait_query(driver_, dc, wire, "updates.getDifference", 0, 10, "");
    is_open_ = true;
    if (!inst_.ready || first == nullptr) {
      close();
      return;
    }
    open_date_ = static_cast<int32>(td::Clocks::system());  // TDLib has started
    connection_ = first->connection;
    answered_ = {first->msg_id};
    auto message = Tl().i32(0x7600b9d3)
                       .i32(512)
                       .i32(0)
                       .i32(100)
                       .i32(0x59511722)
                       .i64(static_cast<uint64>(USER_ID))
                       .i32(static_cast<uint32>(date_))
                       .raw(tl_string(""))
                       .raw(video())
                       .s;
    if (is_starting) {  // the next part of getDifference isn't answered
      dc.send_result(connection_, first->msg_id,
                     tl_difference_slice({message}, {user(), bot()}, tl_updates_state(100, 50, date_)));
    } else {
      dc.send_result(connection_, first->msg_id, tl_difference_empty(date_, 1));
      dc.send_push(connection_, tl_updates({tl_update_new_message(message, 100)}, date_, {user(), bot()}));
    }
    base_ = 100;
    common_pts_ = 100;
    channel_id_ = 0;
    case_count_ = 0;
    if (!wait([&] { return count(100) == 1; })) {
      close();
    }
  }

  void close() {
    if (!is_open_) {
      return;
    }
    is_open_ = false;
    close(inst_);
    if (has_next_) {
      has_next_ = false;
      close(next_);
    }
  }

  void close(Instance &inst) {
    driver_.send(inst.client, td_api::make_object<td_api::close>());
    driver_.wait_auth_state(inst.client, td_api::authorizationStateClosed::ID, 120);
    inst.dc->stop();
    if (std::getenv("WIRE_TEST_DUMP") != nullptr) {
      for (auto &line : get_log(inst.client, inst.start)) {
        std::printf("  | %s", line.text.c_str());
      }
    }
    td::rmrf(inst.dir).ignore();
  }

  // the timeouts are safety nets: on a loaded machine an event, which must come, can take many seconds
  bool wait(const std::function<bool()> &condition, double timeout = 60) {
    auto end = now() + timeout;
    while (!condition() && now() < end) {
      driver_.pump(0.01);
    }
    return condition();
  }

  // the events of the script must be handled in its order: an event on the other connection waits for the previous one
  void keep_order(int connection) {
    if (connection != last_connection_) {
      driver_.pump(0.03);
      last_connection_ = connection;
    }
  }

  void push(const string &update) {
    keep_order(connection_);
    ok_ &= inst_.dc->send_push(connection_, updates({update}));
  }

  // updates.channelDifferenceEmpty: flags final timeout, pts, timeout
  static string tl_channel_difference_empty(int32 pts) {
    return Tl().i32(0x3e11affb).i32(3).i32(static_cast<uint32>(pts)).i32(30).s;
  }

  // the bot can receive a sent message, which it doesn't know as sent, as a new one: the answer of a text has no
  // updateMessageID and is held during getDifference
  void give_own(int32 from_pts, int32 to_pts, char own) {
    for (int32 i = 0; i < server_count_; i++) {
      if (from_pts < base_ + i + 1 && base_ + i + 1 <= to_pts &&
          (answer_[0] == 'S' ? own == '=' || is_starting_ : own == '=' && !is_answered_)) {
        is_given_[i] = true;
      }
    }
  }

  // everything of the server between the PTS
  string difference(bool is_slice, int32 from_pts, int32 to_pts, char own) const {
    if (from_pts >= to_pts && own != '~') {
      return channel_id_ == 0 ? tl_difference_empty(date_, 1) : tl_channel_difference_empty(td::max(from_pts, to_pts));
    }
    vector<string> messages;
    vector<string> updates;
    for (int32 pts = td::max(from_pts, base_) + 1; pts <= to_pts; pts++) {
      if (is_deletion(pts)) {
        continue;  // the deletion is only pushed
      }
      if (kind_ == 'e' && pts == base_ + 1) {
        updates.push_back(update_edited_message(pts, 1));
      } else if (!is_own(pts)) {
        messages.push_back(user_message(pts));
      } else if (own == '=' || own == '+') {
        messages.push_back(own_message(pts));
        if (own == '+') {
          updates.push_back(update_message_id(pts - base_));
        }
      }
    }
    if (own == '~') {
      for (int32 i = 1; i <= server_count_ && base_ + i <= to_pts; i++) {
        updates.push_back(update_message_id(i));
      }
    }
    if (channel_id_ != 0) {  // updates.channelDifference: flags final timeout, pts, timeout
      return Tl()
          .i32(0x2064674e)
          .i32(3)
          .i32(static_cast<uint32>(to_pts))
          .i32(30)
          .vec(messages)
          .vec(updates)
          .vec(chats())
          .vec({user(), bot()})
          .s;
    }
    return Tl()
        .i32(is_slice ? 0xa8fb1981 : 0x00f49ca0)
        .vec(messages)
        .vec({})
        .vec(updates)
        .vec({})
        .vec({user(), bot()})
        .raw(tl_updates_state(to_pts, 50, date_))
        .s;
  }

  // the first unanswered query; the difference of a supergroup of a former case has no news
  const WireMessage *find_query(vector<WireMessage> &wire, const string &name, const char *tag, double since = 0) {
    wire = inst_.dc->messages();
    for (auto &m : wire) {
      if (!m.is_query || m.name != name || m.tag != tag || m.time < since || answered_.count(m.msg_id) != 0) {
        continue;
      }
      if (name == "updates.getChannelDifference" && m.long_args.at(0) != channel_id_) {
        answer(m, tl_channel_difference_empty(m.int_args.at(0)));
        continue;
      }
      return &m;
    }
    return nullptr;
  }

  void answer(const WireMessage &query, const string &result) {
    answered_.insert(query.msg_id);
    keep_order(query.connection);
    ok_ &= inst_.dc->send_result(query.connection, query.msg_id, result);
  }

  // the sent messages in the answer
  vector<OwnAnswer> get_own_answers() const {
    vector<OwnAnswer> result;
    if (answer_[0] == 'E') {
      return result;
    }
    auto pts = base_ + (answer_[1] - '0');
    auto pts_count = answer_[3] - '0';
    for (int32 i = 1; i <= server_count_; i++) {
      if (answer_[0] == 'L') {
        result.push_back({i, base_ + i, pts_count});
      } else if (answer_[0] == 'P') {
        result.push_back({i, base_ + i, i < server_count_ ? 0 : 1});
      } else {
        result.push_back({i, pts, pts_count});
      }
    }
    return result;
  }

  void answer_send(const WireMessage &query) {
    if (answer_[0] == 'E') {
      return answer(query, tl_rpc_error(td::to_integer<int32>(answer_.substr(1)), "RANDOM_ID_DUPLICATE"));
    }
    vector<string> list;
    for (auto &own : get_own_answers()) {
      server_pts_ = td::max(server_pts_, own.pts);
      if (answer_[0] == 'S') {
        return answer(query, tl_short_sent_message(base_ + 1, own.pts, date_, own.pts_count));
      }
      list.push_back(update_message_id(own.number));
    }
    for (auto &own : get_own_answers()) {
      list.push_back(new_message(own_message(base_ + own.number), own.pts, own.pts_count));
    }
    answer(query, updates(list));
  }

  // the request of the difference of the box of the case
  const WireMessage *find_difference(vector<WireMessage> &wire) {
    return find_query(wire, channel_id_ == 0 ? "updates.getDifference" : "updates.getChannelDifference", "");
  }

  // the server without a script
  void serve() {
    vector<WireMessage> wire;
    if (auto *query = find_difference(wire)) {
      own_difference_count_++;
      give_own(query->int_args.at(0), server_pts_, served_own_);
      answer(*query, difference(false, query->int_args.at(0), server_pts_, served_own_));
    }
    if (is_retired_) {
      // the repair of a single PTS: the first update after it, which the server doesn't omit
      if (auto *query = find_query(wire, "updates.getDifference", "pts_limit", start_time_)) {
        auto pts = query->int_args.at(0) + 1;
        while (pts < server_pts_ && is_own(pts) && served_own_ == '-') {
          pts++;
        }
        own_difference_count_++;
        give_own(pts - 1, pts, served_own_);
        if (is_own(pts) && served_own_ == '-') {
          empty_repair_count_++;
          answer(*query, tl_difference_empty(date_, 1));
        } else {
          answer(*query, difference(true, pts - 1, pts, served_own_));
        }
      }
    }
    if (channel_id_ != 0) {
      if (auto *query = find_query(wire, "updates.getDifference", "")) {
        answer(*query, tl_difference_empty(date_, 1));
      }
    }
    if (auto *query = find_query(wire, channel_id_ == 0 ? "messages.getMessages" : "channels.getMessages", "")) {
      vector<string> messages;
      for (auto id : query->int_args) {
        messages.push_back(kind_ == 'e' && id == base_ ? edited_message()
                           : is_own(id)                ? own_message(id)
                                                       : user_message(id));
      }
      Tl tl;
      if (channel_id_ == 0) {
        tl.i32(0x1d73e7ea);  // messages.messages: messages topics chats users
      } else {
        tl.i32(0xc776ba4e).i32(0).i32(static_cast<uint32>(server_pts_)).i32(1);  // messages.channelMessages: pts, count
      }
      answer(*query, tl.vec(messages).vec({}).vec(chats()).vec({user(), bot()}).s);
    }
    if (answer_ == "E500") {
      if (auto *query = find_query(wire, get_send_method(), "")) {
        answer_send(*query);
      }
    }
  }

  // the first update of the supergroup or the channel of the case: the bot knows it, but not its PTS
  bool open_channel(bool is_pts_known) {
    // a supergroup and identifiers of messages, which no other case has
    static std::atomic<int32> channel_count{0};
    auto number = ++channel_count;
    channel_id_ = 1000000000 + number;
    base_ = 1000 + 10 * number;
    ok_ = true;
    last_connection_ = 0;
    if (is_pts_known) {
      push(new_message(user_message(base_), base_));
      return ok_ && wait([&] { return count(base_) == 1; });
    }
    // a message made in the first seconds after a cold start is an old one, if the channel PTS has passed it
    // (UpdatesManager::is_after_start)
    ok_ &= wait([&] { return static_cast<int32>(td::Clocks::system()) > open_date_ + 3; });
    date_ = static_cast<int32>(td::Clocks::system());
    ok_ &= inst_.dc->send_push(connection_, updates({}));
    return ok_ && wait([&] {
             auto chat = driver_.call(inst_.client, td_api::make_object<td_api::getChat>(chat_id()));
             return chat != nullptr && chat->get_id() == td_api::chat::ID;
           });
  }

  const char *get_send_method() const {
    return kind_ == 'f'   ? "messages.forwardMessages"
           : kind_ == 'a' ? "messages.sendMultiMedia"
           : is_text_     ? "messages.sendMessage"
                          : "messages.sendMedia";
  }

  // two messages of the user in the private chat, which the case forwards
  vector<int64> push_sources() {
    vector<int64> result;
    channel_id_ = 0;
    last_connection_ = 0;
    ok_ = true;
    for (int32 i = 0; i < 2; i++) {
      ++common_pts_;
      push(new_message(user_message(common_pts_), common_pts_));
      result.push_back(static_cast<int64>(common_pts_) << 20);
    }
    base_ = common_pts_;
    source_date_ = date_;
    ok_ &= wait([&] { return count(base_) == 1; });
    return result;
  }

  // sends the messages of the case; returns their temporary identifiers
  vector<int64> send_messages(const vector<int64> &source_ids, string &bad) {
    auto get_text = [&] {
      return td_api::make_object<td_api::formattedText>(is_text_ ? "secret text" : "",
                                                        vector<td_api::object_ptr<td_api::textEntity>>());
    };
    auto get_video = [&] {
      auto input_video = td_api::make_object<td_api::inputVideo>();
      input_video->video_ = td_api::make_object<td_api::inputFileId>(driver_.last_video_file_id());
      return td_api::make_object<td_api::inputMessageVideo>(std::move(input_video), get_text(), false, nullptr, false);
    };
    td_api::object_ptr<td_api::Function> request;
    if (kind_ == 'f') {
      request = td_api::make_object<td_api::forwardMessages>(chat_id(), nullptr, USER_ID, vector<int64>(source_ids),
                                                             nullptr, false, false);
    } else if (kind_ == 'a') {
      vector<td_api::object_ptr<td_api::InputMessageContent>> contents;
      contents.push_back(get_video());
      contents.push_back(get_video());
      request =
          td_api::make_object<td_api::sendMessageAlbum>(chat_id(), nullptr, nullptr, nullptr, std::move(contents));
    } else {
      td_api::object_ptr<td_api::InputMessageContent> content;
      if (is_text_) {
        content = td_api::make_object<td_api::inputMessageText>(get_text(), nullptr, false);
      } else {
        content = get_video();
      }
      request =
          td_api::make_object<td_api::sendMessage>(chat_id(), nullptr, nullptr, nullptr, nullptr, std::move(content));
    }
    auto object = driver_.call(inst_.client, std::move(request), 60);
    vector<int64> result;
    if (object != nullptr && object->get_id() == td_api::message::ID) {
      result.push_back(static_cast<td_api::message &>(*object).id_);
    } else if (object != nullptr && object->get_id() == td_api::messages::ID) {
      for (auto &message : static_cast<td_api::messages &>(*object).messages_) {
        if (message != nullptr) {
          result.push_back(message->id_);
        }
      }
    }
    if (static_cast<int32>(result.size()) != sent_count_) {
      bad = " the send failed: " + (object == nullptr ? string("no answer") : td::oneline(to_string(object)));
      result.clear();
    }
    return result;
  }

  // the next instance of a hot handover, which starts from a copy of the database of the old one
  bool open_next() {
    auto name = name_ + "-" + td::to_string(instance_count_) + "-next";
    auto dir = work_dir_ + "/" + name;
    auto cut_pts = copied_state(inst_.dir, dir).first;
    with_pmc(dir, [&](auto &pmc, auto &config) { config.erase("session_count"); });
    next_ = open_instance(driver_, work_dir_, name, 0, {},
                          {{"xsingle_main_session", 1}, {"xinvoke_without_updates", -1}}, false, dir);
    has_next_ = true;
    next_.dc->set_auto_service(true);
    vector<WireMessage> wire;
    auto *first = wait_query(driver_, *next_.dc, wire, "updates.getDifference", 0, 10, "");
    if (!next_.ready || first == nullptr || cut_pts != td::to_string(first->int_args.at(0))) {
      return false;
    }
    next_connection_ = first->connection;
    return true;
  }

  // answers the first unanswered getDifference of the next instance or a repair
  bool answer_next(const char *tag, int32 to_pts, char own) {
    vector<WireMessage> wire;
    auto &dc = *next_.dc;
    wire = dc.messages();
    for (auto &m : wire) {
      if (m.is_query && m.name == "updates.getDifference" && m.tag == tag && answered_.count(m.msg_id) == 0) {
        answered_.insert(m.msg_id);
        auto from_pts = m.int_args.at(0);
        bool is_repair = m.tag == "pts_limit";
        ok_ &= dc.send_result(m.connection, m.msg_id,
                              difference(is_repair, from_pts, is_repair ? from_pts + 1 : to_pts, own));
        return true;
      }
    }
    return false;
  }

  void push_next(const string &update) {
    ok_ &= next_.dc->send_push(next_connection_, updates({update}));
    driver_.pump(0.03);
  }

  // the next instance receives every message once, also the one sent by the old instance, and has nothing to send
  void check_next(string &bad) {
    auto get_count = [&](int32 id) {
      return driver_.new_message_count(next_.client, static_cast<int64>(id) << 20);
    };
    push_next(new_message(user_message(server_pts_ + 1), server_pts_ + 1));  // the barrier
    server_pts_++;
    wait([&] {
      answer_next("", server_pts_, '+');
      answer_next("pts_limit", 0, '+');
      return get_count(server_pts_) > 0;
    });
    for (int32 id = base_ + 1; id <= server_pts_; id++) {
      if (get_count(id) != 1) {
        bad += PSTRING() << " the next instance receives " << id - base_ << " x" << get_count(id) << ";";
      }
    }
    add_errors(next_, next_.start, bad);
  }

  void add_errors(const Instance &inst, double since, string &bad) const {
    for (auto &line : find_log(get_log(inst.client, since), {"[ 1]"})) {
      if (empty_repair_count_ > 0 && line.text.find("Receive updates.differenceEmpty ") != string::npos) {
        continue;  // TDLib reports, that the server had nothing for the repair
      }
      auto text = line.text.substr(0, 250);
      std::replace(text.begin(), text.end(), '\n', ' ');
      bad += " an error in the log: " + text;
    }
  }

  string do_run(const SendCase &c, Result &result) {
    auto &bad = result.bad;
    auto &dc = *inst_.dc;
    kind_ = c.kind;
    is_text_ = c.answer[0] == 'S' || kind_ == 'f' || (kind_ == 'm' && c.is_channel());
    is_broadcast_ = c.chat == 'c';
    sent_count_ = kind_ == 'm' ? 1 : 2;
    server_count_ = c.answer[0] == 'T' ? 1 : sent_count_;
    auto last_number = sent_count_ + 5;  // the PTS of the barrier
    vector<int64> source_ids;
    if (kind_ == 'f') {
      source_ids = push_sources();
    }
    if (c.is_channel() && !open_channel(c.script.find('K') != string::npos)) {
      bad = " the supergroup isn't known";
      return "NO SEND";
    }
    has_deletion_ = c.script.find('d') != string::npos;
    is_starting_ = c.script[0] == 'C';
    served_own_ = '-';
    answer_ = c.answer;
    ok_ = true;
    server_pts_ = base_ + server_count_;
    auto start_time = now();
    start_time_ = start_time;
    auto x = base_ + 1;
    auto old_message_ids = send_messages(source_ids, bad);
    if (!bad.empty()) {
      return "NO SEND";
    }
    const char *tag = kind_ == 'm' && is_text_ ? "secret text" : "";
    vector<WireMessage> wire;
    const WireMessage *query = nullptr;
    auto wait_send = [&] {
      return wait([&] { return (query = find_query(wire, get_send_method(), tag, start_time)) != nullptr; }) &&
             static_cast<int32>(query->long_args.size()) == sent_count_ + 1;
    };
    if (!wait_send()) {
      bad = " no query of the send";
      return "NO SEND";
    }
    random_ids_.assign(query->long_args.begin() + 1, query->long_args.end());
    answer(*query, tl_rpc_error(500, "POSTPONED_TIMEOUT"));
    WireMessage repeat;
    bool is_repeat_sent = false;
    is_given_.assign(sent_count_, false);
    is_answered_ = false;
    own_difference_count_ = 0;
    empty_repair_count_ = 0;

    for (auto &token : td::full_split(c.script, ' ')) {
      if (token == "K") {
        continue;
      } else if (token[0] == 'S') {
        served_own_ = token[1];
      } else if (token == "C" || token == "H") {
        ok_ &= wait([&] { return find_query(wire, "updates.getDifference", "") != nullptr; });
      } else if (token == "|") {
        if (!wait_send() || vector<int64>(query->long_args.begin() + 1, query->long_args.end()) != random_ids_) {
          bad += " no repeat with the same random_id;";
          return "NO SEND";
        }
        if (!is_repeat_sent && query->wrap_count != (is_retired_ ? 1 : 0)) {
          bad += " the repeat is wrapped in invokeWithoutUpdates x" + td::to_string(query->wrap_count) + ";";
        }
        repeat = *query;
        connection_ = repeat.connection;
      } else if (token == "A") {
        answer_send(repeat);
        is_answered_ = true;
      } else if (token == "D") {
        if (channel_id_ != 0) {  // updateChannelTooLong#108d941f flags channel_id
          push(Tl().i32(0x108d941f).i32(0).i64(static_cast<uint64>(channel_id_)).s);
        } else {
          keep_order(connection_);
          ok_ &= dc.send_push(connection_, tl_updates_too_long());
        }
        ok_ &= wait([&] { return find_difference(wire) != nullptr; });
      } else if (token[0] == 'F') {
        ok_ &= wait([&] { return (query = find_difference(wire)) != nullptr; });
        if (!ok_) {
          break;
        }
        auto pts = base_ + (token[1] - '0');
        server_pts_ = td::max(server_pts_, pts);
        // a bot receives any message of getDifference as a new one, also if it has the message; a cold start of a bot
        // drops the updates, which getDifference repeats
        give_own(query->int_args.at(0), pts, token[2]);
        answer(*query, difference(token.size() > 3, query->int_args.at(0), pts, token[2]));
      } else if (token == "r" || token[0] == 'R') {
        ok_ &= wait(
            [&] { return (query = find_query(wire, "updates.getDifference", "pts_limit", start_time)) != nullptr; });
        if (!ok_) {
          break;
        }
        if (token == "r") {
          continue;
        }
        give_own(base_, x, token[1]);
        answer(*query, difference(true, base_, x, token[1]));
      } else if (token == "m" || token == "n") {
        auto number = token == "m" ? 1 : 2;
        give_own(base_ + number - 1, base_ + number, '=');
        push(new_message(own_message(base_ + number), base_ + number));
      } else if (token == "d") {  // updateDeleteMessages
        auto pts = base_ + server_count_ + 3;
        server_pts_ = td::max(server_pts_, pts);
        push(Tl().i32(0xa20db0e5).vec({Tl().i32(1).s, Tl().i32(2).s}).i32(static_cast<uint32>(pts)).i32(2).s);
      } else if (token == "W") {
        auto r = driver_.call(inst_.client, set_bool("xinvoke_without_updates", true));
        is_retired_ = true;
        // the repeat can have been sent before the option was set, if this took long
        is_repeat_sent = find_query(wire, get_send_method(), tag, start_time) != nullptr;
        ok_ &= r != nullptr && r->get_id() == td_api::ok::ID;
      } else if (token == "B") {
        ok_ &= open_next();
      } else if (token == "x") {
        push_next(new_message(own_message(x), x));
      } else if (token == "u") {
        server_pts_ = td::max(server_pts_, base_ + 2);
        push_next(new_message(user_message(base_ + 2), base_ + 2));
      } else if (token[0] == 'G') {
        auto pts = base_ + (token[1] - '0');
        server_pts_ = td::max(server_pts_, pts);
        ok_ &= answer_next("", pts, token[2]);
        driver_.pump(0.03);
      } else {
        auto pts = base_ + (token[0] - '0');
        server_pts_ = td::max(server_pts_, pts);
        push(new_message(user_message(pts), pts));
      }
      if (!ok_) {
        break;
      }
    }
    if (!ok_) {
      bad += " a wrong exchange with the fake DC;";
      return "WRONG SCRIPT";
    }

    // what the script didn't push is pushed late, then the barrier; the old instance of a hot handover gets nothing and
    // knows nothing about messages after the PTS of the answer and of the last push to it
    auto known_pts = base_ + server_count_;
    for (auto &own : get_own_answers()) {
      known_pts = td::max(known_pts, own.pts);
    }
    for (auto &token : td::full_split(c.script, ' ')) {
      if ('2' <= token[0] && token[0] <= '6') {
        known_pts = td::max(known_pts, base_ + (token[0] - '0'));
      }
    }
    auto pushed_events = ' ' + c.script + ' ';
    vector<int32> user_ids;
    for (int32 pts = base_ + server_count_ + 1; pts <= (is_retired_ ? known_pts : base_ + last_number); pts++) {
      if (is_deletion(pts)) {
        continue;
      }
      user_ids.push_back(pts);
      if (!is_retired_ && pushed_events.find(PSTRING() << ' ' << pts - base_ << ' ') == string::npos) {
        server_pts_ = td::max(server_pts_, pts);
        push(new_message(user_message(pts), pts));
      }
    }
    auto is_delivered = [&] {
      serve();
      return std::all_of(user_ids.begin(), user_ids.end(), [&](int32 id) { return count(id) > 0; });
    };
    if (!wait(is_delivered)) {
      bad += " LOST a message of the user;";
    }
    for (int i = 0; i < 3; i++) {  // a repeat or the end of the send needs an event, which is already on its way
      serve();
      driver_.pump(0.01);
    }
    auto log = get_log(inst_.client, start_time);
    auto error = [&](int32 number) {
      return driver_.send_error(inst_.client, chat_id(), old_message_ids[number - 1]);
    };
    // the number of the messages, which the server created, and whose sends ended with success or with an error
    auto count_sent = [&] {
      int32 result = 0;
      for (int32 i = 1; i <= server_count_; i++) {
        result += sent(i) > 0;
      }
      return result;
    };
    auto count_failed = [&] {
      int32 result = 0;
      for (int32 i = 1; i <= server_count_; i++) {
        result += !error(i).empty();
      }
      return result;
    };
    auto is_sent = [&] {
      return count_sent() == server_count_;
    };
    auto is_finished = [&] {
      serve();
      return count_sent() + count_failed() >= server_count_;
    };
    // the state of the messages after the next getDifference: one for all of them or one for each
    auto get_outcome = [&](const string &sent_outcome) {
      string outcome;
      for (int32 i = 1; i <= server_count_; i++) {
        auto outcome_i = sent(i) > 0         ? sent_outcome
                         : !error(i).empty() ? "failed: " + error(i)
                         : driver_.deleted_message_count(inst_.client, old_message_ids[i - 1]) > 0
                             ? "never: DELETED at the next getDifference"
                             : "never";
        if (outcome.find(outcome_i) == string::npos) {
          outcome += (outcome.empty() ? "" : " + ") + outcome_i;
        }
      }
      return outcome;
    };
    string outcome;
    if (is_sent()) {
      outcome = own_difference_count_ == 0 ? "at once" : "after own getDifference";
    } else if (is_retired_ && wait(is_finished, 10) && is_sent()) {
      outcome = own_difference_count_ == 0 ? "at once" : "after own getDifference";
    } else if (count_failed() == 0 && (answer_[0] == 'E' || count_log(log, {"Schedule getDifference in"}) > 0) &&
               wait(is_finished, answer_ == "E500" ? 60 : 10) && is_sent()) {
      outcome = "after own scheduled getDifference";
    } else if (count_failed() == 0 &&
               (c.script.find(" A F") != string::npos || c.script.find('~') != string::npos ||
                own_difference_count_ > 0) &&
               wait(is_finished, 10) && is_sent()) {
      outcome = "restored in 1 second";
    } else if (count_sent() + count_failed() == server_count_) {
      outcome = get_outcome("sent");
    } else {
      auto sent_before = count_sent();
      dc.send_push(connection_, tl_updates_too_long());
      wait(is_finished, 10);
      outcome = get_outcome(sent_before > 0 ? "a part ONLY AFTER THE NEXT getDifference"
                                            : "ONLY AFTER THE NEXT getDifference");
    }

    if (!is_answered_ && answer_[0] != 'E') {  // the server answers at last, which must change nothing anymore
      is_answered_ = true;
      answer_send(repeat);
      driver_.pump(0.03);
    }
    if (server_count_ < sent_count_ &&
        error(2) != (kind_ == 'f' ? "400 Message was not forwarded" : "400 Message was not sent")) {
      bad += " the message, which the server didn't create: " + (error(2).empty() ? "no error" : error(2)) + ";";
    }
    for (int32 i = 1; i <= server_count_; i++) {
      string name = server_count_ == 1 ? "" : i == 1 ? " X:" : " Y:";
      if (sent(i) > 1) {
        bad += PSTRING() << name << " the send is confirmed x" << sent(i) << ";";
      }
      if (count(base_ + i) > (is_given_[i - 1] ? 1u : 0u)) {
        bad += PSTRING() << name << " the own message is new x" << count(base_ + i) << ";";
      }
    }
    for (auto id : user_ids) {
      if (count(id) > 1) {
        bad += PSTRING() << " REPEATED " << id - base_ << " (x" << count(id) << ");";
      }
    }
    add_errors(inst_, start_time, bad);
    if (has_next_) {
      check_next(bad);
    }
    // only the answer can confirm the messages, which the PTS of the client passed before it, and which no difference
    // returns after it
    size_t repeated_count = 0;
    for (auto &own : get_own_answers()) {
      repeated_count += own.pts_count == 0;
    }
    auto body = c.script.substr(c.is_channel() && c.script[0] == 'K' ? 2 : 0);
    bool is_passed = server_count_ == 1 ? body[0] == 'D' || body[0] == 'm'
                                        : td::begins_with(body, "D F2") || td::begins_with(body, "m n");
    bool is_only_by_answer = is_passed && repeated_count > 0 && body.find('+') == string::npos &&
                             body.find('~') == string::npos && is_sent() &&
                             outcome.find("getDifference") == string::npos && outcome != "restored in 1 second";
    // the line, which shows that the answer to the repeat confirmed the send; TDLib logs it after the update
    vector<LogLine> lines;
    auto has_lines = [&] {
      lines = find_log(get_log(inst_.client, start_time), {"Confirm the send of "});
      return !is_only_by_answer || lines.size() >= repeated_count;
    };
    wait(has_lines, 10);
    std::set<int32> logged;
    for (auto &line : lines) {
      bool is_expected = false;
      for (auto &own : get_own_answers()) {
        string expected = PSTRING() << "Confirm the send of server message " << base_ + own.number << " in a "
                                    << (channel_id_ == 0 ? "private chat"
                                        : is_broadcast_  ? "channel"
                                                         : "supergroup")
                                    << " by a repeated answer with pts_count 0, PTS " << own.pts << ", current PTS ";
        if (own.pts_count == 0 && line.text.find(expected) != string::npos) {
          is_expected = logged.insert(own.number).second;
        }
      }
      if (!is_expected || line.text.find("secret") != string::npos) {
        bad += " a wrong line: " + line.text;
      }
      result.place = line.text.substr(line.text.rfind(", from ") + 7);
      result.place = result.place.substr(0, result.place.find('\n'));
    }
    if (lines.size() > repeated_count || (is_only_by_answer && lines.size() < repeated_count)) {
      bad += PSTRING() << ' ' << lines.size() << " lines about the confirmed send;";
    }
    if (channel_id_ != 0) {
      channel_id_ = 0;
      base_ = common_pts_;
    } else {
      base_ += last_number;
      common_pts_ = base_;
    }
    return outcome;
  }

  // an edit of a message of the bot, whose first query gets an error, although the server made it
  string do_run_edit(const SendCase &c, Result &result) {
    auto &bad = result.bad;
    kind_ = c.kind;
    is_text_ = true;
    is_broadcast_ = c.chat == 'c';
    sent_count_ = 0;
    server_count_ = 0;
    if (c.is_channel() && !open_channel(true)) {
      bad = " the supergroup isn't known";
      return "NO EDIT";
    }
    last_connection_ = 0;
    ok_ = true;
    is_starting_ = false;
    answer_ = c.answer;
    auto id = ++base_;
    push(new_message(own_message(id), id));
    ok_ &= wait([&] { return count(id) == 1; });
    auto start_time = now();
    auto message_id = static_cast<int64>(id) << 20;
    auto x = base_ + 1;  // the PTS of the edit
    server_pts_ = x;
    own_difference_count_ = 0;
    td_api::object_ptr<td_api::Object> object;
    auto edit =
        driver_.start(inst_.client, td_api::make_object<td_api::editMessageText>(
                                        chat_id(), message_id, nullptr,
                                        td_api::make_object<td_api::inputMessageText>(
                                            td_api::make_object<td_api::formattedText>(
                                                "secret edit", vector<td_api::object_ptr<td_api::textEntity>>()),
                                            nullptr, false)));
    vector<WireMessage> wire;
    const WireMessage *query = nullptr;
    auto wait_edit = [&] {
      return wait([&] { return (query = find_query(wire, "messages.editMessage", "secret edit")) != nullptr; });
    };
    ok_ &= wait_edit();
    if (!ok_) {
      bad = " no query of the edit";
      return "NO EDIT";
    }
    answer(*query, tl_rpc_error(500, "POSTPONED_TIMEOUT"));
    WireMessage repeat;
    for (auto &token : td::full_split(c.script, ' ')) {
      if (token == "|") {
        ok_ &= wait_edit();
        if (ok_) {
          repeat = *query;
          connection_ = repeat.connection;
        }
      } else if (token == "A") {
        if (answer_[0] == 'E') {
          answer(repeat, tl_rpc_error(400, "MESSAGE_NOT_MODIFIED"));
        } else {
          auto pts = base_ + (answer_[1] - '0');
          server_pts_ = td::max(server_pts_, pts);
          answer(repeat, updates({update_edited_message(pts, answer_[3] - '0')}));
        }
      } else if (token == "e") {
        push(update_edited_message(x, 1));
      } else if (token == "D") {  // the answer to a getDifference, which returns the edit
        if (channel_id_ != 0) {
          push(Tl().i32(0x108d941f).i32(0).i64(static_cast<uint64>(channel_id_)).s);
        } else {
          keep_order(connection_);
          ok_ &= inst_.dc->send_push(connection_, tl_updates_too_long());
        }
        ok_ &= wait([&] { return (query = find_difference(wire)) != nullptr; });
        if (ok_) {
          answer(*query, difference(false, query->int_args.at(0), x, '-'));
        }
      } else {
        auto pts = base_ + (token[0] - '0');
        server_pts_ = td::max(server_pts_, pts);
        push(new_message(user_message(pts), pts));
      }
      if (!ok_) {
        bad = " a wrong exchange with the fake DC;";
        return "WRONG SCRIPT";
      }
    }
    // the barrier
    server_pts_ = base_ + 6;
    vector<int32> user_ids;
    for (int32 pts = base_ + 2; pts <= server_pts_; pts++) {
      user_ids.push_back(pts);
      if (c.script.find(static_cast<char>('0' + pts - base_)) == string::npos) {
        push(new_message(user_message(pts), pts));
      }
    }
    if (!wait([&] {
          serve();
          return std::all_of(user_ids.begin(), user_ids.end(), [&](int32 user_id) { return count(user_id) > 0; });
        })) {
      bad += " LOST a message of the user;";
    }
    string outcome;
    auto has_response = [&] {
      serve();
      return object != nullptr || (object = driver_.take_response(edit)) != nullptr;
    };
    if (!wait(has_response, 10)) {
      outcome = "never";
    } else if (object->get_id() == td_api::error::ID) {
      auto &error = static_cast<td_api::error &>(*object);
      outcome = PSTRING() << "failed: " << error.code_ << ' ' << error.message_;
    } else {
      outcome = to_string(object).find("secret edit") != string::npos ? "edited" : "the former text";
    }
    add_errors(inst_, start_time, bad);
    if (channel_id_ != 0) {
      channel_id_ = 0;
      base_ = common_pts_;
    } else {
      base_ += 6;
      common_pts_ = base_;
    }
    return outcome;
  }
};

void run_send_matrix(const string &work_dir) {
  auto cases = get_send_cases();
  auto only = std::getenv("WIRE_TEST_SEND_CASE");      // the number of a case
  auto family = std::getenv("WIRE_TEST_SEND_FAMILY");  // a part of the names of the families
  auto thread_env = std::getenv("WIRE_TEST_SEND_THREADS");
  size_t thread_count =
      thread_env == nullptr ? 50 : td::to_integer<size_t>(string(thread_env));  // the cases mostly wait
  vector<SendRunner::Result> results(cases.size());
  vector<std::thread> threads;
  std::atomic<size_t> next_case{0};
  for (size_t i = 0; i < (only == nullptr ? thread_count : 1); i++) {
    threads.emplace_back([&, i] {
      SendRunner runner(work_dir, "s19-" + str(i + 1));
      while (true) {
        auto n = next_case++;
        if (n >= cases.size()) {
          break;
        }
        if ((only == nullptr || td::to_integer<size_t>(string(only)) == n + 1) &&
            (family == nullptr || cases[n].family.find(family) != string::npos)) {
          results[n] = runner.run(cases[n]);
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  std::map<std::pair<string, string>, std::map<string, int>> table;
  std::map<string, int> places;  // where the answers confirmed the sends
  size_t late_count = 0;
  size_t bad_count = 0;
  std::map<string, std::pair<int, int>> known_defects;  // of a family: the orders, which hang or fail, and all of them
  size_t strict_count = 0;
  size_t known_count = 0;
  size_t known_bad_count = 0;
  bool is_verbose = std::getenv("WIRE_TEST_SEND_VERBOSE") != nullptr || only != nullptr;
  for (size_t i = 0; i < cases.size(); i++) {
    auto &c = cases[i];
    auto &result = results[i];
    if (result.outcome.empty()) {
      continue;
    }
    table[{c.family, c.answer}][result.outcome]++;
    if (!result.place.empty()) {
      places[result.place]++;
    }
    bool is_late = c.kind == 'e' ? result.outcome != "edited"
                   : c.answer[0] == 'E' && c.script.find('+') == string::npos
                       ? result.outcome.find("failed") != 0
                       : result.outcome != "at once" && result.outcome != "after own getDifference" &&
                             result.outcome != "restored in 1 second";
    if (c.is_known_defect) {
      auto &counts = known_defects[c.family];
      counts.first += is_late;
      counts.second++;
      known_count++;
      known_bad_count +=
          !result.bad.empty() || (is_late && result.outcome.find("ONLY AFTER THE NEXT getDifference") == string::npos &&
                                  result.outcome != "failed: 400 MESSAGE_NOT_MODIFIED");
    } else {
      strict_count++;
      late_count += is_late;
      bad_count += !result.bad.empty();
    }
    if ((is_late && !c.is_known_defect) || !result.bad.empty() || is_verbose) {
      std::printf("  %s %d %s, %s:%s%s: %s;%s\n",
                  is_late || !result.bad.empty() ? (c.is_known_defect ? "KNOWN" : "BAD") : "ok ",
                  static_cast<int>(i + 1), c.family.c_str(), c.answer.c_str(), c.script[0] == ' ' ? "" : " ",
                  c.script.c_str(), result.outcome.c_str(), result.bad.c_str());
    }
  }
  for (auto &row : table) {
    std::printf("  %-42s %-5s", row.first.first.c_str(), row.first.second.c_str());
    for (auto &outcome : row.second) {
      std::printf("  %s: %d;", outcome.first.c_str(), outcome.second);
    }
    std::printf("\n");
  }
  string place_counts;
  bool has_every_place = true;
  for (auto place : {"process_pending_pts_updates", "process_postponed_pts_updates", "process_all_pending_pts_updates",
                     "postpone_pts_update", "channel difference"}) {
    has_every_place &= places.count(place) != 0;
  }
  for (auto &place : places) {
    place_counts += (place_counts.empty() ? "" : ", ") + place.first + " x" + str(place.second);
  }
  if (only == nullptr && family == nullptr) {
    check('P', has_every_place,
          "every place of TDLib, where an answer with pts_count 0 confirms a send, was reached and logged: " +
              place_counts);
  }
  check('P', late_count == 0,
        "in " + str(strict_count - late_count) + " of " + str(strict_count) +
            " cases the answer to the repeat ends the send without another getDifference");
  check(
      'P', bad_count == 0,
      "in " + str(strict_count - bad_count) + " of " + str(strict_count) +
          " cases the send is confirmed at most once, the own message isn't new, every message of the user is received "
          "once, and TDLib logs no error");
  for (auto &defect : known_defects) {
    std::printf("  known defect, not a failure of the test: %s: %d of %d cases hang or fail\n", defect.first.c_str(),
                defect.second.first, defect.second.second);
  }
  if (known_count != 0) {
    check(
        'P', known_bad_count == 0,
        "in " + str(known_count - known_bad_count) + " of " + str(known_count) +
            " cases of the known defects a send ends at the latest with the next getDifference, an edit gets the error "
            "MESSAGE_NOT_MODIFIED at the worst, and nothing else is wrong");
  }
}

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
    auto has_drop = [&] {
      for (auto &m : inst.dc->messages()) {
        if (m.name == "auth.dropTempAuthKeys") {
          return true;
        }
      }
      return false;
    };
    for (int i = 0; i < 300 && !has_drop(); i++) {  // the safety net of a failure: 30 s
      driver.pump(0.1);
    }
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
    check('B', count_log(log, {"Start auth_dropTempAuthKeys"}) >= 1, "the watchdog starts auth.dropTempAuthKeys");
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
    auto wire_at_clear = inst.dc->messages().size();
    driver.call(inst.client, set_empty("xkeep_temp_auth_keys"));
    size_t drops_before = 0;
    size_t drops_after = 0;
    auto count_drops = [&] {
      auto wire = inst.dc->messages();
      drops_before = 0;
      drops_after = 0;
      for (size_t i = 0; i < wire.size(); i++) {
        if (wire[i].name == "auth.dropTempAuthKeys") {
          (i < wire_at_clear ? drops_before : drops_after)++;
        }
      }
      return drops_after > 0;
    };
    for (int i = 0; i < 300 && !count_drops(); i++) {  // the safety net of a failure: 30 s
      driver.pump(0.1);
    }
    close_instance(driver, inst);
    count_drops();
    auto log = get_log(inst.client, inst.start);
    auto wire = inst.dc->messages();
    auto s = stats(wire, 0, t_clear);
    check('B', inst.ready && count_log(log, {"Loaded tmp_auth_key"}) == 4 && s.temp_key_queries > 0,
          "the saved keys are loaded and used: " + str(s.temp_key_queries) + " queries with temporary keys");
    check('P', count_log(log, {"Start auth_dropTempAuthKeys"}, 0, t_clear) == 0 && drops_before == 0,
          "no auth.dropTempAuthKeys during 12 s while the option is set");
    check('P', count_log(log, {"Start auth_dropTempAuthKeys"}, t_clear) >= 1 && drops_after >= 1,
          "after the option is cleared it is sent: " + str(drops_after) + " times");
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

  // ------------------------------------------------------------------ S11: td-patch 0005, skipped new messages
  if (want("S11")) {
    std::printf("S11 td-patch 0005: a held updateNewMessage, which getDifference passes without the message, is "
                "delivered once (the fake DC answers)\n");
    string dir = work_dir + "/s11";
    auto date = static_cast<int32>(td::Clocks::system());
    create_fake_db(dir, 0, {}, 1);  // the real port of the fake DC is set by open_instance
    with_pmc(dir, [&](auto &pmc, auto &config) {
      pmc.set("updates.pts", "100");
      pmc.set("updates.qts", "50");
      pmc.set("updates.date", td::to_string(date - 10));
    });
    auto inst = open_instance(driver, work_dir, "s11", 0, {}, {}, false, dir);
    auto &dc = *inst.dc;
    vector<WireMessage> wire;
    auto *first = wait_query(driver, dc, wire, "updates.getDifference", 0, 10, "");
    int connection = first != nullptr ? first->connection : 0;
    bool answered = first != nullptr && dc.send_result(connection, first->msg_id, tl_difference_empty(date, 1));
    // the date guard of td-patch 0005 uses half of it: 500 seconds
    auto r_unload = driver.call(inst.client, set_integer("message_unload_delay", 1000));
    answered &= r_unload != nullptr && r_unload->get_id() == td_api::ok::ID;
    driver.pump(0.3);

    const int64 user_id = 5000001;
    auto count = [&](int32 server_message_id) {  // td_api message identifier: the server one << 20
      return driver.new_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };
    auto message = [&](int32 server_message_id) {
      return tl_message(server_message_id, user_id, date, "message " + td::to_string(server_message_id));
    };
    int pushed = 0;
    auto push_message = [&](int32 server_message_id, int32 pts) {
      pushed += dc.send_push(connection, tl_updates({tl_update_new_message(message(server_message_id), pts)}, date,
                                                    {tl_user(user_id)}));
    };
    // answers the getDifference, which fills the gap, and returns its PTS; TDLib first requests a single missing
    // update with pts_limit = 1 (UpdatesManager::repair_pts_gap), which the fake DC leaves unanswered, and runs
    // getDifference MAX_UNFILLED_GAP_TIME = 0.7 s after the update was received
    auto answer_get_difference = [&](double since, const vector<string> &new_messages, int32 state_pts) {
      auto *query = wait_query(driver, dc, wire, "updates.getDifference", since, 5, "");
      if (query == nullptr || query->int_args.size() != 3 ||
          !dc.send_result(query->connection, query->msg_id,
                          tl_difference(new_messages, {tl_user(user_id)}, tl_updates_state(state_pts, 50, date)))) {
        return -1;
      }
      auto pts = query->int_args[0];
      driver.pump(0.5);
      return pts;
    };

    // the answer moves the PTS past the held update without the message
    auto t1 = now();
    push_message(11, 102);  // PTS 101 is never pushed
    auto from1 = answer_get_difference(t1, {}, 102);
    auto saved1 = copied_state(dir, work_dir + "/s11-copy1");
    check('B', inst.ready && answered && from1 == 100 && saved1.first == "102",
          "the held update with PTS 102 makes TDLib fill the gap with updates.getDifference from PTS " + str(from1) +
              ", whose answer moves the saved PTS to " + saved1.first);
    check('P', count(11) == 1,
          "the message, which the answer didn't contain, is delivered once: " + str(count(11)) + " updateNewMessage");
    auto log1 = get_log(inst.client, inst.start);
    const char *warning1 =
        "Deliver skipped updateNewMessage with server message 11 in a private chat, PTS 102, "
        "current PTS 102, getDifference from PTS 100, from after get difference: added";
    check('P', count_log(log1, {"[ 2]", warning1}) == 1,
          "TDLib logs the warning \"Deliver skipped updateNewMessage\" with the identifiers after the message is "
          "added: \": added\"");

    // the answer contains the message: it is delivered once and isn't delivered again when the held update is skipped
    auto t2 = now();
    push_message(13, 104);  // PTS 103 is never pushed
    auto from2 = answer_get_difference(t2, {message(13)}, 104);
    check('B', from2 == 102 && count(13) == 1,
          "the message, which the answer of getDifference from PTS " + str(from2) +
              " contains, is delivered once: " + str(count(13)) + " updateNewMessage");

    // updates received after the PTS passed them are skipped at once and decided by the identity of the message (I5
    // of the report RC2), not by their PTS: the instance started with the PTS 100, a cold start
    auto count11 = count(11);
    push_message(11, 102);  // repeated; the last getDifference started from PTS 102
    push_message(13, 104);  // repeated, after the start of the last getDifference; the chat has the message
    push_message(10, 101);  // never received, up to the start of the last getDifference, after the PTS of the start
    push_message(12, 103);  // never received, after the start of the last getDifference, whose answer didn't contain it
    driver.pump(0.5);
    check('B', pushed == 6 && count(11) == count11 && count(13) == 1,
          "repeated updates of delivered messages aren't delivered again: 11 x" + str(count(11)) + ", 13 x" +
              str(count(13)));
    check('P', count(10) == 1 && count_log(get_log(inst.client, inst.start),
                                           {"[ 2]", "Deliver skipped updateNewMessage with server message 10 in a "
                                                    "private chat, PTS 101, current PTS 104, getDifference from PTS "
                                                    "102, from updateNewMessage: added"}) == 1,
          "an update with a PTS up to the start of the last getDifference, but after the PTS 100 of the start, whose "
          "message the instance never sent as an update, is delivered once (the rule \"PTS up to the start of "
          "getDifference\" of the former patch dropped it): 10 x" + str(count(10)));
    check('P', count(12) == 1,
          "a late update with a PTS after the start of the last getDifference, whose answer didn't contain the "
          "message, is delivered once: 12 x" + str(count(12)));

    // the answer comes in slices: the start of the last getDifference stays the PTS of its first request
    auto t3 = now();
    push_message(15, 106);  // PTS 105 is pushed only after the first slice
    int32 from3 = -1;
    bool slice_sent = false;
    auto *slice_query = wait_query(driver, dc, wire, "updates.getDifference", t3, 5, "");
    if (slice_query != nullptr && slice_query->int_args.size() == 3) {
      from3 = slice_query->int_args[0];
      slice_sent = dc.send_result(slice_query->connection, slice_query->msg_id,
                                  tl_difference_slice({}, {tl_user(user_id)}, tl_updates_state(106, 50, date)));
    }
    auto t4 = now();
    int32 from4 = -1;
    bool next_answered = false;
    auto *next_query = wait_query(driver, dc, wire, "updates.getDifference", t4, 5, "");
    if (next_query != nullptr && next_query->int_args.size() == 3) {
      from4 = next_query->int_args[0];
      auto next_connection = next_query->connection;
      auto next_msg_id = next_query->msg_id;
      push_message(14, 105);  // late, received while the next slice is requested
      driver.pump(0.5);
      next_answered = dc.send_result(next_connection, next_msg_id,
                                     tl_difference({}, {tl_user(user_id)}, tl_updates_state(106, 50, date)));
    }
    driver.pump(0.5);
    auto saved3 = copied_state(dir, work_dir + "/s11-copy3");
    check('B', pushed == 8 && from3 == 104 && slice_sent && from4 == 106 && next_answered && saved3.first == "106",
          "the answer of updates.getDifference from PTS " + str(from3) +
              " comes in slices: TDLib requests the next slice from PTS " + str(from4) + ", the saved PTS is " +
              saved3.first);
    check('P', count(15) == 1,
          "the message, which the first slice passed without returning it, is delivered once: 15 x" + str(count(15)));
    auto log3 = get_log(inst.client, inst.start);
    check('P', count(14) == 1 && count_log(log3, {"[ 2]", "server message 14 ", "getDifference from PTS 104"}) == 1,
          "a late update, which is received during the request for the next slice and has a PTS after the first "
          "request, is delivered once: 14 x" + str(count(14)));

    // the bounds of the delivery: the last getDifference started from PTS 104, the current PTS is 106
    push_message(9, 104);   // never received, with the PTS of the start of the last getDifference
    push_message(16, 107);  // in order
    driver.pump(0.5);
    auto count16 = count(16);
    pushed += dc.send_push(connection, tl_updates({tl_update_delete_messages(16, 108)}, date));
    driver.pump(0.5);
    auto deleted16 = driver.deleted_message_count(inst.client, static_cast<int64>(16) << 20);
    push_message(16, 107);  // repeated after the deletion, with a PTS after the start of the last getDifference
    driver.pump(0.5);
    auto log4 = get_log(inst.client, inst.start);
    check('P',
          pushed == 12 && count(9) == 1 &&
              count_log(log4, {"Deliver skipped updateNewMessage with server message 9 in a private chat, PTS 104, "
                               "current PTS 106, getDifference from PTS 104"}) == 1,
          "an update with the PTS of the start of the last getDifference, which is after the PTS of the start of the "
          "instance, is delivered once: 9 x" + str(count(9)));
    // TDLib doesn't add a deleted message again (MessagesManager::add_message_to_dialog), so without the check of the
    // patch for a deleted message only the warning would show the delivery
    check('B',
          count16 == 1 && deleted16 == 1 && count(16) == 1 &&
              count_log(log4, {"Deliver skipped updateNewMessage", "server message 16 "}) == 0,
          "the update of a message, which was delivered and deleted, repeated after the deletion isn't delivered "
          "again and no delivery is logged: deleted x" +
              str(deleted16) + ", 16 x" + str(count(16)));
    check('P',
          count_log(log4, {"[ 2]",
                           "Don't deliver skipped updateNewMessage with server message 16 in a private "
                           "chat, PTS 107, current PTS 108, getDifference from PTS 104, from updateNewMessage: "
                           "it is deleted"}) == 1,
          "TDLib logs the warning \"Don't deliver skipped updateNewMessage ...: it is deleted\" for it");

    // a late update from a user, whom TDLib doesn't know, received during getDifference without the user
    const int64 unknown_user_id = 5000002;
    auto t5 = now();
    push_message(17, 110);  // PTS 109 is pushed only during getDifference
    int32 from5 = -1;
    bool answered5 = false;
    auto *query5 = wait_query(driver, dc, wire, "updates.getDifference", t5, 5, "");
    if (query5 != nullptr && query5->int_args.size() == 3) {
      from5 = query5->int_args[0];
      auto connection5 = query5->connection;
      auto msg_id5 = query5->msg_id;
      pushed += dc.send_push(connection, tl_updates({tl_update_new_message(
                                                        tl_message(18, unknown_user_id, date, "message 18"), 109)},
                                                    date));  // without the user
      driver.pump(0.5);
      answered5 = dc.send_result(connection5, msg_id5,
                                 tl_difference({message(17)}, {tl_user(user_id)}, tl_updates_state(110, 50, date)));
    }
    driver.pump(0.5);
    auto saved5 = copied_state(dir, work_dir + "/s11-copy5");
    check('B', pushed == 14 && from5 == 108 && answered5 && saved5.first == "110" && count(17) == 1,
          "the answer of updates.getDifference from PTS " + str(from5) + " contains message 17 (x" + str(count(17)) +
              ") and moves the saved PTS to " + saved5.first);
    check('B', count(18) == 0,
          "a late update, whose sender TDLib doesn't know, isn't delivered without the sender: 18 x" + str(count(18)));
    auto log5 = get_log(inst.client, inst.start);
    check('P', count_log(log5, {"[ 2]", "Can't deliver skipped updateNewMessage with server message 18 in a private "
                                "chat, PTS 109, current PTS 110, getDifference from PTS 108",
                                ": it has unknown users or chats"}) == 1,
          "TDLib logs the warning \"Can't deliver skipped updateNewMessage\" for it");

    // the date guard: a skipped message, which was sent at least half of message_unload_delay ago (500 seconds), may
    // have been delivered and unloaded since, so it isn't delivered; messages 20-28 are sent 504-496 seconds ago and
    // are skipped in the order of their dates, so the newest one, which is too old, is exactly 500 seconds old
    auto t6 = now();
    auto date6 = static_cast<int32>(td::Clocks::system());
    for (int32 id = 20; id <= 28; id++) {  // with PTS 112-120; PTS 111 is never pushed
      auto old_message = tl_message(id, user_id, date6 - 504 + (id - 20), "message " + td::to_string(id));
      pushed +=
          dc.send_push(connection, tl_updates({tl_update_new_message(old_message, id + 92)}, date, {tl_user(user_id)}));
    }
    auto from6 = answer_get_difference(t6, {}, 120);
    auto saved6 = copied_state(dir, work_dir + "/s11-copy6");
    auto log6 = get_log(inst.client, t6);
    string outcomes;          // 'O': too old, 'D': delivered, '?': other
    int64 guard_boundary = -1;  // the age of the newest message, which is too old
    for (int32 id = 20; id <= 28; id++) {
      string fields = PSTRING() << " skipped updateNewMessage with server message " << id << " in a private chat, PTS "
                                << id + 92
                                << ", current PTS 120, getDifference from PTS 110, from after get difference: ";
      auto too_old = find_log(log6, {"[ 2]", ("Don't deliver" + fields + "it is too old, sent ").c_str(),
                                     " seconds ago, message_unload_delay 1000"});
      auto delivered = count_log(log6, {"[ 2]", ("Deliver" + fields + "added").c_str()});
      if (too_old.size() == 1 && delivered == 0 && count(id) == 0) {
        outcomes += 'O';
        guard_boundary = number_after(too_old[0].text, "it is too old, sent ");
      } else if (too_old.empty() && delivered == 1 && count(id) == 1) {
        outcomes += 'D';
      } else {
        outcomes += '?';
      }
    }
    auto old_count = outcomes.find_first_not_of('O');
    check('B', pushed == 23 && from6 == 110 && saved6.first == "120" && count(20) == 0,
          "the answer of updates.getDifference from PTS " + str(from6) + " moves the saved PTS to " + saved6.first +
              " past messages 20-28; message 20, sent 504 seconds ago, isn't delivered: 20 x" + str(count(20)));
    check('P', outcomes[0] == 'O',
          "TDLib logs it as \"Don't deliver skipped updateNewMessage ...: it is too old, sent "
          "<age> seconds ago, message_unload_delay 1000\"");
    check('P', outcomes[8] == 'D', "message 28, sent 496 seconds ago, is still delivered: 28 x" + str(count(28)));
    check('P',
          old_count != string::npos && old_count > 0 && outcomes.find_first_not_of('D', old_count) == string::npos &&
              guard_boundary == 500,
          "the boundary: messages 20-28 are " + outcomes + " (O: too old, D: delivered), the newest too old one " +
              "was sent " + td::to_string(guard_boundary) +
              " seconds ago (exactly 500), and the next one is delivered once");

    // known updates aren't delivered; they are counted in a summary, which is logged at most every 10 seconds, at the
    // next such update
    const char *summary = "Don't deliver skipped updates since the previous summary: ";
    auto summaries = find_log(get_log(inst.client, inst.start), {"[ 2]", summary});
    dc.set_auto_service(true);  // pongs keep the connection, which TDLib would close without them during the wait
    driver.pump(std::max((summaries.empty() ? now() : summaries.back().time) + 10.2 - now(), 0.0));
    for (auto &m : dc.messages()) {  // the latest connection, if TDLib has reconnected nevertheless
      connection = std::max(connection, m.key == "main" ? m.connection : 0);
    }
    auto line7 = log_size();
    push_message(13, 104);  // repeated; the last getDifference started from PTS 110
    driver.pump(0.5);
    summaries = find_log(get_log(inst.client, inst.start), {"[ 2]", summary});
    int64 known = 0;
    int64 unlogged = 0;
    bool spaced = true;
    for (size_t i = 0; i < summaries.size(); i++) {
      known += number_after(summaries[i].text, summary);
      unlogged += number_after(summaries[i].text, " of them in channels; ");
      spaced &= i == 0 || summaries[i].time - summaries[i - 1].time >= 9.95;
    }
    check('B', pushed == 24 && count(13) == 1,
          "a repeated update of message 13 isn't delivered: 13 x" + str(count(13)));
    check('P',
          summaries.size() >= 2 && spaced && summaries.back().index >= line7 && known == 5 && unlogged == 0,
          "the summary lines (" + str(summaries.size()) + ", at least 10 s apart: " + (spaced ? "yes" : "no") +
              ", the last one at the next such update after 10 s) count 5 known messages, which the instance sent as "
              "updates (13 after getDifference, 11 and 13 repeated, 17, 13 repeated later): " +
              td::to_string(known) + " known, " + td::to_string(unlogged) + " lines not logged");
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    check('P', count_log(log, {"Deliver skipped updateNewMessage", "message 10 "}) == 1,
          "and the delivery of message 10 is logged once");
    // TDLib of a bot doesn't track the last new message of a chat (set_dialog_last_new_message_id), so it doesn't
    // complain that message 12 is older than message 13, which the chat already has
    check('B', count_log(log, {"[ 1]"}) == 0, "TDLib logs no error");
    auto rejected =
        count_log(log, {"Receive packet from different session"}) + count_log(log, {"message_key mismatch"});
    check('B', rejected == 0, "TDLib accepts every message of the fake DC");
  }

  // ------------------------------------------------------------------ S12: td-patch 0005, differenceTooLong
  if (want("S12")) {
    std::printf("S12 td-patch 0005: updates.differenceTooLong with session_count = 2 is logged as a warning\n");
    string dir = work_dir + "/s12";
    auto date = static_cast<int32>(td::Clocks::system());
    auto keys = tmp_keys_for({"SessionProxy:2:main#0", "SessionProxy:2:main#1"}, 0x7300000001);
    create_fake_db(dir, 2, keys, 1);  // the real port of the fake DC is set by open_instance
    with_pmc(dir, [&](auto &pmc, auto &config) {
      pmc.set("updates.pts", "100");
      pmc.set("updates.qts", "50");
      pmc.set("updates.date", td::to_string(date - 10));
    });
    auto inst = open_instance(driver, work_dir, "s12", 2, keys, {}, false, dir);
    auto &dc = *inst.dc;
    vector<WireMessage> wire;
    auto *first = wait_query(driver, dc, wire, "updates.getDifference", 0, 10, "");
    bool answered = first != nullptr && first->int_args.size() == 3 && first->int_args[0] == 100 &&
                    dc.send_result(first->connection, first->msg_id, tl_difference_too_long(300));
    auto t_answer = now();
    auto *second = wait_query(driver, dc, wire, "updates.getDifference", t_answer, 5, "");
    string from = second == nullptr || second->int_args.size() != 3 ? string("none") : str(second->int_args[0]);
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    check('B', inst.ready && answered && from == "300",
          "after updates.differenceTooLong(pts = 300) to getDifference from PTS 100 TDLib gets the difference from "
          "PTS " + from);
    check('B', count_log(log, {"[ 1]", "Receive differenceTooLong"}) == 0,
          "TDLib logs no error with session_count = 2");
    check('P', count_log(log, {"[ 2]", "Receive differenceTooLong from PTS 100 to 300 with session_count = 2"}) == 1,
          "but the warning \"Receive differenceTooLong from PTS 100 to 300 with session_count = 2\"");
  }

  // ------------------------------------------------------------------ S13: td-patch 0005, inexact chains of PTS
  if (want("S13")) {
    std::printf(
        "S13 td-patch 0005: a repeated update hides a missing PTS, because the sum of pts_count matches the span; "
        "such a chain isn't applied, and getDifference fills the gap (the fake DC answers)\n");
    string dir = work_dir + "/s13";
    auto date = static_cast<int32>(td::Clocks::system());
    create_fake_db(dir, 0, {}, 1);  // without an update state: the instance gets it with updates.getState
    auto inst = open_instance(driver, work_dir, "s13", 0, {}, {}, false, dir);
    auto &dc = *inst.dc;
    vector<WireMessage> wire;
    auto *first = wait_query(driver, dc, wire, "updates.getState", 0);
    int connection = first != nullptr ? first->connection : 0;
    bool answered = first != nullptr && dc.send_result(connection, first->msg_id, tl_updates_state(100, 50, date));
    driver.pump(0.3);

    const int64 user_id = 5000001;
    auto count = [&](int32 server_message_id) {  // td_api message identifier: the server one << 20
      return driver.new_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };
    auto message = [&](int32 server_message_id) {  // the text must never be logged
      return tl_message(server_message_id, user_id, date, "secret text " + td::to_string(server_message_id));
    };
    int pushed = 0;
    auto push_message = [&](int32 server_message_id, int32 pts, int32 pts_count = 1) {
      pushed += dc.send_push(connection, tl_updates({tl_update_new_message(message(server_message_id), pts, pts_count)},
                                                    date, {tl_user(user_id)}));
    };
    // answers the next updates.getDifference, which isn't a repair of a single PTS, and returns its PTS; TDLib without
    // the patch applies the chain and sends none, so the wait ends after 2 seconds
    auto answer_get_difference = [&](double since, const vector<string> &new_messages, int32 state_pts) {
      auto *query = wait_query(driver, dc, wire, "updates.getDifference", since, 2, "");
      if (query == nullptr || query->int_args.size() != 3 ||
          !dc.send_result(query->connection, query->msg_id,
                          tl_difference(new_messages, {tl_user(user_id)}, tl_updates_state(state_pts, 50, date)))) {
        return -1;
      }
      auto pts = query->int_args[0];
      driver.pump(0.5);
      return pts;
    };
    const char *refuse = "Refuse to apply ";
    const char *summary = "Don't deliver skipped updates since the previous summary: ";

    // at a cold start an update with a PTS up to the PTS, with which the instance started, is an old one, which the
    // previous run delivered (the rule S, P9 of the report); it is logged by its identifier
    push_message(29, 100);
    driver.pump(0.3);
    auto log0 = get_log(inst.client, inst.start);
    check('B', pushed == 1 && count(29) == 0,
          "an update with the current PTS 100 isn't delivered: 29 x" + str(count(29)));
    check('P',
          count_log(log0, {"[ 2]", "Don't deliver skipped updateNewMessage with server message 29 in a private chat, "
                                   "PTS 100, current PTS 100, getDifference from PTS -1, from updateNewMessage: its "
                                   "PTS isn't after the PTS 100 of the cold start"}) == 1,
          "TDLib logs it as \"Don't deliver skipped updateNewMessage with server message 29 ...: its PTS isn't after "
          "the PTS 100 of the cold start\"");

    // pending updates: the update with PTS 102 is received twice, the one with PTS 101 isn't received; the sum of
    // pts_count is 2, the span from the local PTS 100, so UpdatesManager::process_all_pending_pts_updates would apply
    // both copies; the patch holds them until getDifference, whose answer contains messages 30 and 31
    auto t1 = now();
    push_message(31, 102);
    push_message(31, 102);  // repeated, for example, through another main session
    auto from1 = answer_get_difference(t1, {message(30), message(31)}, 102);
    auto saved1 = copied_state(dir, work_dir + "/s13-copy1");
    check('B', inst.ready && answered && pushed == 3 && saved1.first == "102",
          "updates.getState sets the PTS 100; two copies of the update with PTS 102 move the saved PTS to " +
              saved1.first + " without PTS 101");
    check('P', from1 == 100 && count(31) == 1,
          "the chain isn't applied: getDifference from PTS " + td::to_string(from1) +
              " fills the gap, and the bot receives updateNewMessage of message 31 once (x" + str(count(31)) +
              "; twice without the patch)");
    auto log1 = get_log(inst.client, inst.start);
    check('P',
          count_log(log1, {"[ 2]",
                           "Refuse to apply 2 updates with PTS from 100 to 102 in process_all_pending_pts_updates, "
                           "which repeat 1 PTS: 102 (server message 31) and miss 1 PTS: 101; fill the gap with "
                           "getDifference"}) == 1,
          "TDLib logs the warning \"Refuse to apply 2 updates with PTS from 100 to 102 ..., which repeat 1 PTS: 102 "
          "(server message 31) and miss 1 PTS: 101; fill the gap with getDifference\"");
    push_message(30, 101);  // the update of the missing PTS, late
    driver.pump(0.5);
    check('P', pushed == 4 && count(30) == 1,
          "the message of the hidden PTS 101 is delivered once, from the answer of getDifference; its late update is "
          "skipped as known: 30 x" + str(count(30)) + " (lost without the patch)");

    // postponed updates: an answer of getDifference in slices applies the postponed updates with
    // UpdatesManager::process_postponed_pts_updates, which would also apply a chain, if the sum of pts_count matches;
    // the patch continues getDifference instead
    auto t3 = now();
    push_message(33, 104);  // PTS 103 is never pushed
    int32 from3 = -1;
    bool answered3 = false;
    double t4 = now();
    auto *query3 = wait_query(driver, dc, wire, "updates.getDifference", t3, 5, "");
    if (query3 != nullptr && query3->int_args.size() == 3) {
      from3 = query3->int_args[0];
      auto connection3 = query3->connection;
      auto msg_id3 = query3->msg_id;
      push_message(35, 106);  // PTS 105 is pushed only after getDifference
      push_message(35, 106);
      driver.pump(0.5);
      t4 = now();
      answered3 = dc.send_result(connection3, msg_id3,
                                 tl_difference_slice({}, {tl_user(user_id)}, tl_updates_state(104, 50, date)));
    }
    auto from4 = answer_get_difference(t4, {message(34), message(35)}, 106);
    auto saved3 = copied_state(dir, work_dir + "/s13-copy3");
    check('B', pushed == 7 && from3 == 102 && answered3 && saved3.first == "106",
          "updates.getDifference from PTS " + td::to_string(from3) +
              " is answered with a slice to PTS 104; the saved PTS is " + saved3.first);
    check('P', count(33) == 1, "the held message 33, which the slice passed, is delivered: 33 x" + str(count(33)));
    check('P', from4 == 104 && count(35) == 1,
          "the chain of the postponed updates with PTS 106 isn't applied: getDifference continues from PTS " +
              td::to_string(from4) + ", and message 35 is delivered once (x" + str(count(35)) +
              "; twice without the patch)");
    auto log3 = get_log(inst.client, inst.start);
    check('P',
          count_log(log3, {"[ 2]",
                           "Refuse to apply 2 updates with PTS from 104 to 106 in process_postponed_pts_updates, "
                           "which repeat 1 PTS: 106 (server message 35) and miss 1 PTS: 105; fill the gap with "
                           "getDifference"}) == 1,
          "TDLib logs the warning \"Refuse to apply 2 updates with PTS from 104 to 106 in "
          "process_postponed_pts_updates, ...\"");
    push_message(34, 105);  // the update of the missing PTS, late
    driver.pump(0.5);
    auto log4 = get_log(inst.client, inst.start);
    check('P',
          pushed == 8 && count(34) == 1 &&
              count_log(log4, {"Deliver skipped updateNewMessage", "server message 34 "}) == 0,
          "message 34 of the hidden PTS 105 is delivered once, from the answer of getDifference, and its late update "
          "is skipped as known: 34 x" + str(count(34)));

    // an update with several PTS contains another one: from the PTS 106 the update with PTS 109 and the one with PTS
    // 110 and pts_count 3 (108-110) have the sum 4 of the span; in the order of their last PTS 108 would look missing
    // and repeated, but only 109 is repeated and only 107 is missing
    auto t5 = now();
    push_message(41, 109);
    push_message(42, 110, 3);
    auto from5 = answer_get_difference(t5, {message(40), message(41), message(42)}, 110);
    check('B', pushed == 10 && count(41) == 1 && count(42) == 1,
          "the messages of the update with PTS 109 and of the one with PTS 108-110 are delivered once: 41 x" +
              str(count(41)) + ", 42 x" + str(count(42)));
    check('P', from5 == 106 && count(40) == 1,
          "getDifference from PTS " + td::to_string(from5) + " returns message 40 of the missing PTS 107: 40 x" +
              str(count(40)));
    auto log5 = get_log(inst.client, inst.start);
    check('P',
          count_log(log5, {"[ 2]",
                           "Refuse to apply 2 updates with PTS from 106 to 110 in process_all_pending_pts_updates, "
                           "which repeat 1 PTS: 109 (server message 41) and miss 1 PTS: 107; fill the gap with "
                           "getDifference"}) == 1,
          "TDLib logs the warning \"Refuse to apply 2 updates with PTS from 106 to 110 ..., which repeat 1 PTS: 109 "
          "(server message 41) and miss 1 PTS: 107; ...\"");

    // seven copies of one update: at most 5 PTS of each kind are listed
    auto t6 = now();
    for (int i = 0; i < 7; i++) {
      push_message(43, 117);
    }
    auto from6 = answer_get_difference(t6, {message(43)}, 117);
    auto saved6 = copied_state(dir, work_dir + "/s13-copy6");
    check('B', pushed == 17 && saved6.first == "117",
          "seven copies of the update with PTS 117 from the PTS 110 move the saved PTS to " + saved6.first);
    check('P', from6 == 110 && count(43) == 1,
          "they aren't applied: getDifference from PTS " + td::to_string(from6) + " returns message 43 once: 43 x" +
              str(count(43)) + " (7 without the patch)");
    auto log6 = get_log(inst.client, inst.start);
    check('P',
          count_log(log6, {"[ 2]",
                           "Refuse to apply 7 updates with PTS from 110 to 117 in process_all_pending_pts_updates, "
                           "which repeat 6 PTS: 117 (server message 43), 117 (server message 43), 117 (server "
                           "message 43), 117 (server message 43), 117 (server message 43), ... and miss 6 PTS: 111, "
                           "112, 113, 114, 115, ...; fill the gap with getDifference"}) == 1,
          "TDLib logs the warning \"Refuse to apply 7 updates with PTS from 110 to 117 ..., which repeat 6 PTS: 117 "
          "(server message 43), ... and miss 6 PTS: 111, ...\" with 5 PTS of each kind");

    // an update with pts_count 0 moves the PTS past PTS, which it doesn't cover: from the PTS 117 updateDeleteMessages
    // without messages with PTS 120 and three copies of the update with PTS 119 have the sum 3 of the span, which
    // repeats 119 twice and misses 118 and 120
    auto t7 = now();
    pushed += dc.send_push(connection, tl_updates({tl_update_delete_no_messages(120)}, date));
    for (int i = 0; i < 3; i++) {
      push_message(44, 119);
    }
    auto from7 = answer_get_difference(t7, {message(44)}, 120);
    auto saved7 = copied_state(dir, work_dir + "/s13-copy7");
    check('B', pushed == 21 && saved7.first == "120",
          "an update without messages with PTS 120 and three copies of the update with PTS 119 move the saved PTS "
          "to " + saved7.first);
    check('P', from7 == 117 && count(44) == 1,
          "they aren't applied: getDifference from PTS " + td::to_string(from7) + " returns message 44 once: 44 x" +
              str(count(44)) + " (3 without the patch)");
    auto log7 = get_log(inst.client, inst.start);
    check('P',
          count_log(log7, {"[ 2]",
                           "Refuse to apply 4 updates with PTS from 117 to 120 in process_all_pending_pts_updates, "
                           "which repeat 2 PTS: 119 (server message 44), 119 (server message 44) and miss 2 PTS: 118, "
                           "120; fill the gap with getDifference"}) == 1,
          "TDLib logs the warning \"Refuse to apply 4 updates with PTS from 117 to 120 ..., which repeat 2 PTS: 119 "
          "(server message 44), 119 (server message 44) and miss 2 PTS: 118, 120; ...\"");
    check('P', count_log(log7, {"[ 2]", refuse, " updates with PTS from ", ", which repeat "}) == 5,
          "TDLib logs each of the 5 inexact chains once");
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    // the held copies of the chains are skipped after getDifference as known; the remaining counts are logged at close
    auto summaries = find_log(log, {"[ 2]", summary});
    int64 known = 0;
    int64 unlogged = 0;
    for (auto &line : summaries) {
      known += number_after(line.text, summary);
      unlogged += number_after(line.text, " of them in channels; ");
    }
    check('P', !summaries.empty() && known == 18 && unlogged == 0,
          "the summaries, the last one at close, count 18 known skipped updates (31 x2, 30, 35 x2, 34, 41, 42, 43 x7, "
          "44 x3): " + td::to_string(known) + " known, " + td::to_string(unlogged) + " lines not logged");
    // 'Filling gap' named the first held update with its content before the patch
    auto fills = find_log(log, {"[ 2]", "Filling gap in PTS from "});
    size_t named_fills = 0;
    for (auto &line : fills) {
      named_fills += line.text.find(" updateNewMessage with server message ") != string::npos;
    }
    check('P', fills.size() == 5 && named_fills == 5 && count_log(log, {"secret text"}) == 0,
          "each of the " + str(fills.size()) +
              " warnings \"Filling gap\" names its first held update by kind and server message identifier, and no "
              "line contains the text of a message");
    check('B', count_log(log, {"[ 1]"}) == 0, "TDLib logs no error");
    check('B',
          count_log(log, {"Receive packet from different session"}) + count_log(log, {"message_key mismatch"}) == 0,
          "TDLib accepts every message of the fake DC");
  }

  // ------------------------------------------------------------------ S14: td-patch 0005, repair of a single PTS
  if (want("S14")) {
    std::printf(
        "S14 td-patch 0005: the repair of a single missing PTS (updates.getDifference with pts_limit = 1, "
        "UpdatesManager::repair_pts_gap) is applied under the PTS of the state, which the server returned with it: the "
        "update of the answer is never lost, sent twice or applied under a PTS of another one (the fake DC answers)\n");
    string dir = work_dir + "/s14";
    auto date = static_cast<int32>(td::Clocks::system());
    create_fake_db(dir, 0, {}, 1);  // the real port of the fake DC is set by open_instance
    with_pmc(dir, [&](auto &pmc, auto &config) {
      pmc.set("updates.pts", "100");
      pmc.set("updates.qts", "50");
      pmc.set("updates.date", td::to_string(date - 10));
    });
    auto inst = open_instance(driver, work_dir, "s14", 0, {}, {}, false, dir);
    auto &dc = *inst.dc;
    vector<WireMessage> wire;
    auto *first = wait_query(driver, dc, wire, "updates.getDifference", 0, 10, "");
    int connection = first != nullptr ? first->connection : 0;
    bool answered = first != nullptr && dc.send_result(connection, first->msg_id, tl_difference_empty(date, 1));
    driver.pump(0.3);
    // the lines of the repairs and of getDifference, as with /?tag=get_difference&v=2 on the statistics port
    td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("get_difference", 2));

    const int64 user_id = 5000001;
    const string bot_user = Tl().i32(0xb1b8cc83).i32(1 | 2 | 1024 | 16384).i32(0).i64(123456).i64(0x1234)
                                .raw(tl_string("Bot")).i32(1).s;  // self, bot, access_hash, first_name, bot_info_version
    auto count = [&](int32 server_message_id) {
      return driver.new_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };
    auto message = [&](int32 server_message_id) {  // the text must never be logged
      return tl_message(server_message_id, user_id, date, "secret text " + td::to_string(server_message_id));
    };
    int pushed = 0;
    auto push_message = [&](int32 server_message_id, int32 pts) {
      pushed += dc.send_push(connection, tl_updates({tl_update_new_message(message(server_message_id), pts)}, date,
                                                    {tl_user(user_id), bot_user}));
    };
    // answers the repair of a single missing PTS (UpdatesManager::repair_pts_gap) and returns its PTS
    auto answer_repair = [&](double since, const vector<string> &new_messages, int32 state_pts) {
      auto *query = wait_query(driver, dc, wire, "updates.getDifference", since, 5, "pts_limit");
      if (query == nullptr || query->int_args.size() != 3 ||
          !dc.send_result(query->connection, query->msg_id,
                          tl_difference_slice(new_messages, {tl_user(user_id)},
                                              tl_updates_state(state_pts, 50, date)))) {
        return -1;
      }
      auto pts = query->int_args[0];
      driver.pump(0.2);
      return pts;
    };
    // answers the getDifference, which fills a gap after the timeout of the held updates (0.7 s), and returns its PTS;
    // TDLib without the patch applies the answer of the repair and sends none, so the wait ends after 2 seconds
    auto answer_fill = [&](double since, const vector<string> &new_messages, int32 state_pts) {
      auto *query = wait_query(driver, dc, wire, "updates.getDifference", since, 2, "");
      if (query == nullptr || query->int_args.size() != 3 ||
          !dc.send_result(query->connection, query->msg_id,
                          tl_difference(new_messages, {tl_user(user_id)}, tl_updates_state(state_pts, 50, date)))) {
        return -1;
      }
      auto pts = query->int_args[0];
      driver.pump(0.5);
      return pts;
    };

    // messages 51, 52 and 53 have PTS 101, 102 and 103; the push of 51 is late, and the answer to the repair of PTS
    // 101 contains message 53, like an answer, which omits the update of PTS 101 that was pushed already
    auto t1 = now();
    push_message(52, 102);
    auto from1 = answer_repair(t1, {message(53)}, 103);
    auto count53_after_repair = count(53);
    auto from2 = answer_fill(t1, {message(51), message(52)}, 102);
    push_message(53, 103);  // the push of message 53 with its own PTS
    driver.pump(0.3);
    push_message(51, 101);  // the late push of PTS 101
    driver.pump(0.5);
    auto saved1 = copied_state(dir, work_dir + "/s14-copy1");
    check('B', inst.ready && answered && from1 == 100 && pushed == 3 && count(52) == 1 && saved1.first == "103",
          "the held update with PTS 102 makes TDLib request the single missing PTS 101 with "
          "updates.getDifference(pts = " + td::to_string(from1) +
              ", pts_limit = 1); message 52 is delivered once, the saved PTS is " + saved1.first);
    check('P', count53_after_repair == 0 && count(53) == 1,
          "the answer with message 53 of PTS 103 isn't applied as the update with PTS 101, and its own push is known: "
          "the bot receives message 53 once (x" + str(count(53)) +
              "; without the patch twice, at once x" + str(count53_after_repair) + ")");
    auto log1 = get_log(inst.client, inst.start);
    check('P',
          count_log(log1, {"[ 2]",
                           "Receive in the answer to the repair of PTS 101 the update with PTS 103: updateNewMessage "
                           "with server message 53; the current PTS is 100"}) == 1,
          "TDLib logs the warning \"Receive in the answer to the repair of PTS 101 the update with PTS 103: "
          "updateNewMessage with server message 53; ...\"");
    check('P', from2 == 100 && count(51) == 1,
          "getDifference from PTS " + td::to_string(from2) +
              " fills the gap after the timeout of the held update, and message 51 of PTS 101 is delivered once: "
              "51 x" + str(count(51)));
    check('P',
          count_log(log1, {"In get difference receive 2 messages (server messages 51-52), 0 encrypted messages and 0 "
                           "other updates"}) == 1,
          "the line \"In get difference receive 2 messages (server messages 51-52), ...\" of the tag get_difference "
          "names the messages");

    // the answer contains the missing message: it is applied, and the line of the repair names it
    auto t3 = now();
    push_message(55, 105);  // PTS 104 is late; the current PTS is 103
    auto from3 = answer_repair(t3, {message(54)}, 104);
    push_message(54, 104);  // the late push, skipped as known
    driver.pump(0.3);
    check('B', from3 == 103 && count(54) == 1 && count(55) == 1,
          "the answer to the repair from PTS " + td::to_string(from3) +
              " with message 54 of the missing PTS is applied: 54 x" + str(count(54)) + ", 55 x" + str(count(55)));
    auto log3 = get_log(inst.client, inst.start);
    check('P', count_log(log3, {"Repair update with PTS 104: updateNewMessage with server message 54"}) == 1,
          "the line \"Repair update with PTS 104: updateNewMessage with server message 54\" of the tag get_difference "
          "names the applied update");

    // the chat has the message of the answer, for example, as the reply target of another one, but the bot didn't
    // receive it: known is not delivered; no other copy of it comes
    driver.send(inst.client, td_api::make_object<td_api::getMessage>(user_id, static_cast<int64>(56) << 20));
    auto *get_messages = wait_query(driver, dc, wire, "messages.getMessages", 0, 10, "");
    bool loaded = get_messages != nullptr &&
                  dc.send_result(get_messages->connection, get_messages->msg_id,
                                 Tl().i32(0x1d73e7ea).vec({message(56)}).vec({}).vec({}).vec({tl_user(user_id)}).s);
    driver.pump(0.3);
    auto count56 = count(56);
    auto t4 = now();
    push_message(57, 107);  // PTS 106 is late; the current PTS is 105
    auto from4 = answer_repair(t4, {message(56)}, 106);
    driver.pump(0.3);
    auto saved4 = copied_state(dir, work_dir + "/s14-copy4");
    check('B', loaded && count56 == 0 && from4 == 105 && count(57) == 1,
          "the repair is requested from PTS " + td::to_string(from4) + "; message 56 was loaded without an update (x" +
              str(count56) + "), 57 x" + str(count(57)));
    check('B', count(56) == 1 && saved4.first == "107",
          "an answer with the loaded message 56 of the missing PTS is applied: 56 x" + str(count(56)) +
              ", the saved PTS is " + saved4.first);

    // the answer contains the held message itself with its own PTS
    auto t5 = now();
    push_message(59, 109);  // PTS 108 is late; the current PTS is 107
    auto from7 = answer_repair(t5, {message(59)}, 109);
    auto count59 = count(59);
    auto from8 = answer_fill(t5, {message(58)}, 109);
    check('B', from7 == 107, "the repair is requested from PTS " + td::to_string(from7));
    check('P', count59 == 0 && count(59) == 1 && from8 == 107 && count(58) == 1,
          "an answer with the held message 59 of PTS 109 isn't applied as PTS 108 (x" + str(count59) +
              " at once), and getDifference from PTS " + td::to_string(from8) +
              " without message 59 delivers message 58; each once: 58 x" + str(count(58)) + ", 59 x" + str(count(59)));

    // the server gave the PTS in another order than the identifiers: message 61 has PTS 110, message 60 has PTS 111;
    // 61 is an own message of the bot, whose result comes after the answer to the repair
    auto t7 = now();
    driver.send(inst.client,
                td_api::make_object<td_api::sendMessage>(
                    user_id, nullptr, nullptr, nullptr, nullptr,
                    td_api::make_object<td_api::inputMessageText>(
                        td_api::make_object<td_api::formattedText>("secret text 61",
                                                                   vector<td_api::object_ptr<td_api::textEntity>>()),
                        nullptr, false)));
    vector<WireMessage> send_wire;
    auto *send_query = wait_query(driver, dc, send_wire, "messages.sendMessage", t7, 10);
    bool sent = send_query != nullptr && send_query->long_args.size() == 2;
    push_message(60, 111);  // PTS 110 is late; the current PTS is 109
    auto *repair = wait_query(driver, dc, wire, "updates.getDifference", t7, 5, "pts_limit");
    auto own_message = Tl().i32(0x7600b9d3).i32(2 | 256).i32(0).i32(61).i32(0x59511722).i64(123456).i32(0x59511722)
                           .i64(static_cast<uint64>(user_id)).i32(static_cast<uint32>(date))
                           .raw(tl_string("secret text 61")).s;  // out, from_id
    if (sent && repair != nullptr) {
      auto update_message_id =
          Tl().i32(0x4e90bfd6).i32(61).i64(static_cast<uint64>(send_query->long_args[1])).s;  // updateMessageID
      sent &= dc.send_result(repair->connection, repair->msg_id,
                             Tl().i32(0xa8fb1981).vec({own_message}).vec({}).vec({update_message_id}).vec({})
                                 .vec({tl_user(user_id), bot_user}).raw(tl_updates_state(110, 50, date)).s);
      driver.pump(0.2);
      sent &= dc.send_result(send_query->connection, send_query->msg_id, tl_short_sent_message(61, 110, date));
      driver.pump(0.3);
    }
    auto confirmed = driver.sent_message_count(inst.client, static_cast<int64>(61) << 20);
    check('B', sent && confirmed == 1 && count(61) == 0 && count(60) == 1,
          "the own message 61 of the answer is confirmed: updateMessageSendSucceeded x" + str(confirmed) +
              ", updateNewMessage x" + str(count(61)) + "; 60 x" + str(count(60)));

    // a later copy of the own message, for example, in the result of sendMessage, which contains updates
    sent &= dc.send_push(connection, tl_updates({tl_update_new_message(own_message, 110)}, date,
                                                {tl_user(user_id), bot_user}));
    driver.pump(0.3);
    check('B', sent && count(61) == 0,
          "a later copy of the confirmed own message 61 isn't sent as a new message: updateNewMessage x" +
              str(count(61)));

    // the same with an incoming message, of which no other copy comes
    auto t8 = now();
    push_message(62, 113);  // PTS 112 is late; the current PTS is 111
    auto from9 = answer_repair(t8, {message(63)}, 112);
    driver.pump(0.3);
    auto saved8 = copied_state(dir, work_dir + "/s14-copy8");
    check('B', from9 == 111 && count(63) == 1 && count(62) == 1 && saved8.first == "113",
          "message 63 of the missing PTS 112 is applied, though its identifier is after the held message 62 of PTS 113: "
          "63 x" + str(count(63)) + ", 62 x" + str(count(62)) + ", the saved PTS is " + saved8.first);

    // the push of the missing PTS comes before the answer to the repair, which contains a later message; no other copy
    // of it comes
    auto t9 = now();
    push_message(65, 115);  // PTS 114 is late; the current PTS is 113
    repair = wait_query(driver, dc, wire, "updates.getDifference", t9, 5, "pts_limit");
    push_message(64, 114);
    driver.pump(0.2);
    auto from10 = answer_repair(t9, {message(66)}, 116);
    driver.pump(0.3);
    check('P', from10 == 113 && count(64) == 1 && count(65) == 1 && count(66) == 1,
          "message 66 of an answer, which comes after the gap was closed, is applied under its own PTS 116: 64 x" +
              str(count(64)) + ", 65 x" + str(count(65)) + ", 66 x" + str(count(66)));

    // a later message, which neither getDifference nor a push brings
    auto t10 = now();
    push_message(68, 118);  // PTS 117 is late; the current PTS is 116
    auto from11 = answer_repair(t10, {message(69)}, 119);
    auto from12 = answer_fill(t10, {message(67), message(68)}, 118);
    auto saved10 = copied_state(dir, work_dir + "/s14-copy10");
    check('P', from11 == 116 && from12 == 116 && count(67) == 1 && count(68) == 1 && count(69) == 1 &&
                   saved10.first == "119",
          "message 69 of PTS 119 from the answer to the repair of PTS 117 is held under its own PTS and delivered after "
          "getDifference: 67 x" + str(count(67)) + ", 68 x" + str(count(68)) + ", 69 x" + str(count(69)) +
              ", the saved PTS is " + saved10.first);

    // the line of getDifference names at most 16 ranges of messages
    auto t6 = now();
    push_message(120, 200);  // PTS 120-199 are missing; the repair is left unanswered
    vector<string> many_messages{message(75), message(76)};
    for (int32 id = 78; id <= 110; id += 2) {
      many_messages.push_back(message(id));
    }
    many_messages.push_back(message(120));
    auto from6 = answer_fill(t6, many_messages, 200);
    check('P', pushed == 13 && from6 == 119 && count(120) == 1 && count(110) == 1,
          "getDifference from PTS " + td::to_string(from6) + " returns 20 messages: 120 x" + str(count(120)));
    auto log6 = get_log(inst.client, inst.start);
    check('P',
          count_log(log6, {"In get difference receive 20 messages (server messages 75-76, 78, 80, 82, 84, 86, 88, 90, "
                           "92, 94, 96, 98, 100, 102, 104, 106, ...), 0 encrypted messages and 0 other updates"}) == 1,
          "the line \"In get difference receive 20 messages (server messages 75-76, 78, ..., 106, ...), ...\" lists "
          "16 ranges");
    td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("get_difference", 3));
    close_instance(driver, inst);
    auto log = get_log(inst.client, inst.start);
    check('P', count_log(log, {"[ 2]", "Filling gap in PTS from "}) >= 2 && count_log(log, {"secret text"}) == 0,
          "the warnings \"Filling gap\" and the lines of the tag get_difference contain no text of a message");
    check('B', count_log(log, {"[ 1]"}) == 0, "TDLib logs no error");
  }

  // ------------------------------------------------------------------ S15: td-patch 0005, pushes after Td::clear
  if (want("S15")) {
    std::printf(
        "S15 td-patch 0005: pushes, which a closing instance receives after Td::clear, are dropped; each one is "
        "logged with at most 5 updates and without the content, and so is a result of getDifference (the fake DC "
        "pushes)\n");
    string dir = work_dir + "/s15";
    auto date = static_cast<int32>(td::Clocks::system());
    create_fake_db(dir, 0, {}, 1);  // the real port of the fake DC is set by open_instance
    with_pmc(dir, [&](auto &pmc, auto &config) {
      pmc.set("updates.pts", "100");
      pmc.set("updates.qts", "50");
      pmc.set("updates.date", td::to_string(date - 10));
    });
    auto inst = open_instance(driver, work_dir, "s15", 0, {}, {}, false, dir);
    auto &dc = *inst.dc;
    vector<WireMessage> wire;
    auto *first = wait_query(driver, dc, wire, "updates.getDifference", 0, 10, "");
    int connection = first != nullptr ? first->connection : 0;
    bool answered = first != nullptr && dc.send_result(connection, first->msg_id, tl_difference_empty(date, 1));
    driver.pump(0.3);

    const int64 user_id = 5000001;
    auto count = [&](int32 server_message_id) {
      return driver.new_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };
    auto message = [&](int32 server_message_id) {  // the text must never be logged
      return tl_message(server_message_id, user_id, date, "secret text " + td::to_string(server_message_id));
    };
    // a getDifference, which is running at the close: a gap at PTS 101
    auto t1 = now();
    bool pushed1 = dc.send_push(connection, tl_updates({tl_update_new_message(message(70), 102)}, date,
                                                       {tl_user(user_id)}));
    bool in_flight = wait_query(driver, dc, wire, "updates.getDifference", t1, 5, "") != nullptr;
    // pushes of a bot update with QTS and 6 messages each, sent without a pause from 0.05 s before the close until the
    // connection is closed; before Td::clear they are postponed by the running getDifference
    std::atomic<bool> stop_pushing{false};
    std::mutex pushed_mutex;
    std::set<int32> pushed_ids;
    std::thread pusher([&] {
      int32 next_id = 101;
      int32 next_pts = 103;
      int32 next_qts = 51;
      for (int i = 0; i < 20000 && !stop_pushing; i++) {
        vector<string> updates{tl_update_bot_stopped(user_id, date, next_qts++)};
        vector<int32> ids;
        for (int j = 0; j < 6; j++) {
          ids.push_back(next_id);
          updates.push_back(tl_update_new_message(message(next_id++), next_pts++));
        }
        if (!dc.send_push(connection, tl_updates(updates, date, {tl_user(user_id)}))) {
          break;
        }
        std::lock_guard<std::mutex> guard(pushed_mutex);
        pushed_ids.insert(ids.begin(), ids.end());
      }
    });
    driver.pump(0.05);
    auto t_close = now();
    driver.send(inst.client, td_api::make_object<td_api::close>());
    bool closed = driver.wait_auth_state(inst.client, td_api::authorizationStateClosed::ID, 15);
    stop_pushing = true;
    pusher.join();
    dc.stop();
    driver.pump(0.2);
    auto log = get_log(inst.client, t_close);
    auto drops = find_log(log, {"[ 2]", "Drop pushed updates of 7: updateBotStopped with QTS "});
    size_t well_formed = 0;
    size_t named_twice = 0;
    size_t named_delivered = 0;
    size_t named_unknown = 0;
    std::set<int32> named_ids;
    for (auto &line : drops) {
      size_t listed = 0;
      for (auto pos = line.text.find("server message "); pos != string::npos;
           pos = line.text.find("server message ", pos + 1)) {
        auto id = static_cast<int32>(std::atoi(line.text.c_str() + pos + 15));
        listed++;
        named_twice += !named_ids.insert(id).second;
        named_delivered += count(id) != 0;
        named_unknown += pushed_ids.count(id) == 0;
      }
      well_formed += listed == 4 && number_after(line.text, "updateBotStopped with QTS ") > 50 &&
                     line.text.find(", updateNewMessage with server message ") != string::npos &&
                     line.text.find(" and 2 more after close from session with auth key ") != string::npos;
    }
    size_t delivered = 0;
    for (auto id : pushed_ids) {
      delivered += count(id) != 0;
    }
    auto held_lines = find_log(log, {"[ 2]", "Drop held updates at close with current PTS 100: 0 pending and "});
    auto held_count = held_lines.size() == 1 ? number_after(held_lines[0].text, " 0 pending and ") : -1;
    std::printf("  %d pushes of 7 updates; %d messages delivered, %d held at close; %d dropped pushes logged\n",
                static_cast<int>(pushed_ids.size() / 6), static_cast<int>(delivered), static_cast<int>(held_count),
                static_cast<int>(drops.size()));
    check('B', inst.ready && answered && pushed1 && in_flight && closed && count(70) == 0,
          "the instance closes while getDifference fills the gap at PTS 101; message 70, which it holds, isn't "
          "delivered");
    check('P', !drops.empty() && drops.size() <= 20 && well_formed == drops.size(),
          "pushes after Td::clear are logged as \"Drop pushed updates of 7: updateBotStopped with QTS <QTS>, "
          "updateNewMessage with server message <id> and PTS <PTS>, ... and 2 more after close from session with auth "
          "key <id>\" with 5 updates each, at most 20 a second: " + str(drops.size()) + " lines");
    check('P',
          !drops.empty() && named_twice == 0 && named_delivered == 0 && named_unknown == 0 &&
              count_log(log, {"secret text"}) + count_log(log, {"5000001"}) == 0,
          "each logged message was pushed and isn't delivered, none is logged twice, and no line contains the text "
          "of a message or a user identifier");
    check('P', count_log(log, {"[ 2]", "Drop the result of updates.getDifference after close"}) >= 1,
          "the result of the getDifference, which was running, is logged as \"Drop the result of "
          "updates.getDifference after close\"");
    // the pushes, which the limit didn't log, are counted by the next line or at the end of the close; the dropped
    // pushes have consecutive QTS from the first logged one, after the held ones (the pushes between them reached
    // UpdatesManager, but were neither held nor logged; see VERIFICATION.md)
    auto final_lines =
        find_log(log, {"[ 2]", " more pushes dropped after close by TDLib instances of this thread weren't logged"});
    int64 final_count = 0;
    for (auto &line : final_lines) {
      auto pos = line.text.rfind('\t');
      final_count += std::atoll(line.text.c_str() + (pos == string::npos ? 0 : pos + 1));
    }
    int64 inline_count = 0;
    int64 min_qts = 0;
    int64 max_qts = 0;
    for (auto &line : drops) {
      inline_count += td::max(number_after(line.text, "; "), static_cast<int64>(0));
      auto qts = number_after(line.text, "updateBotStopped with QTS ");
      min_qts = min_qts == 0 ? qts : td::min(min_qts, qts);
      max_qts = td::max(max_qts, qts);
    }
    auto dropped_count = static_cast<int64>(drops.size()) + inline_count + final_count;
    auto held_pushes = held_count > 0 ? (held_count - 1) / 6 : -1;  // message 70 and 6 messages a push
    auto sent_pushes = static_cast<int64>(pushed_ids.size() / 6);
    std::printf(
        "  %lld dropped pushes: %d logged, %lld counted in the lines, %lld counted at the close; QTS %lld-%lld "
        "of the logged ones; %lld pushes between the %lld held ones and the first dropped one\n",
        static_cast<long long>(dropped_count), static_cast<int>(drops.size()), static_cast<long long>(inline_count),
        static_cast<long long>(final_count), static_cast<long long>(min_qts), static_cast<long long>(max_qts),
        static_cast<long long>(min_qts - 51 - held_pushes), static_cast<long long>(held_pushes));
    bool is_last = !final_lines.empty() && !drops.empty() && final_lines.back().index > drops.back().index;
    check(
        'P',
        drops.size() == 20 && final_lines.size() == 1 && final_count > 0 && is_last && held_pushes >= 0 &&
            min_qts >= 51 + held_pushes && max_qts < min_qts + dropped_count &&
            (min_qts - 51) + dropped_count <= sent_pushes,
        "the dropped pushes, which the limit of 20 lines didn't log, are counted at the end of the close by \"<n> more "
        "pushes dropped after close by TDLib instances of this thread weren't logged\"; the logged and the counted "
        "pushes are the pushes after the held ones: " +
            td::to_string(dropped_count));
  }

  // ------------------------------------------------------------------ S16: td-patch 0005, updates held at close
  if (want("S16")) {
    std::printf(
        "S16 td-patch 0005: updates, which an instance holds at its close, are logged without the content, and so "
        "are the remaining counts of skipped messages (the fake DC answers)\n");
    const int64 user_id = 5000001;
    auto date = static_cast<int32>(td::Clocks::system());
    auto message = [&](int32 server_message_id) {  // the text must never be logged
      return tl_message(server_message_id, user_id, date, "secret text " + td::to_string(server_message_id));
    };
    const char *held = "Drop held updates at close";
    // an instance with the update state PTS 100 and QTS 50, whose first getDifference is answered with an empty one
    auto open = [&](const string &name, Instance &inst, int &connection) {
      string dir = work_dir + "/" + name;
      create_fake_db(dir, 0, {}, 1);  // the real port of the fake DC is set by open_instance
      with_pmc(dir, [&](auto &pmc, auto &config) {
        pmc.set("updates.pts", "100");
        pmc.set("updates.qts", "50");
        pmc.set("updates.date", td::to_string(date - 10));
      });
      inst = open_instance(driver, work_dir, name, 0, {}, {}, false, dir);
      vector<WireMessage> wire;
      auto *first = wait_query(driver, *inst.dc, wire, "updates.getDifference", 0, 10, "");
      connection = first != nullptr ? first->connection : 0;
      bool answered = first != nullptr && inst.dc->send_result(connection, first->msg_id, tl_difference_empty(date, 1));
      driver.pump(0.3);
      return inst.ready && answered;
    };
    auto count = [&](const Instance &inst, int32 server_message_id) {
      return driver.new_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };

    // pending: messages 21-27 with PTS 102-108, 23 outgoing, and a bot update with QTS 52 wait for PTS 101 and QTS 51
    Instance a;
    int connection_a = 0;
    bool opened_a = open("s16a", a, connection_a);
    vector<string> updates_a;
    for (int32 id = 21; id <= 27; id++) {
      auto m = message(id);
      if (id == 23) {
        m[4] = 2;  // the flag out
      }
      updates_a.push_back(tl_update_new_message(m, id + 81));
    }
    updates_a.push_back(tl_update_bot_stopped(user_id, date, 52));
    bool pushed_a = a.dc->send_push(connection_a, tl_updates(updates_a, date, {tl_user(user_id)}));
    driver.pump(0.2);  // the repair of PTS 101 is left unanswered; getDifference would start 0.7 s after the push
    close_instance(driver, a);
    size_t delivered_a = 0;
    for (int32 id = 21; id <= 27; id++) {
      delivered_a += count(a, id);
    }
    auto log_a = get_log(a.client, a.start);
    check('B', opened_a && pushed_a && delivered_a == 0,
          "an instance, which is closed 0.2 s after it received messages 21-27 with PTS 102-108 without PTS 101, "
          "delivers none of them: " + str(delivered_a));
    check('P',
          count_log(log_a, {"[ 2]",
                            "Drop held updates at close with current PTS 100: 7 pending and 0 postponed PTS updates, "
                            "7 of them updateNewMessage: server message 21 in PTS 102, server message 22 in PTS 103, "
                            "server message 23 out PTS 104, server message 24 in PTS 105, server message 25 in PTS "
                            "106, server message 26 in PTS 107, server message 27 in PTS 108; 0 postponed update "
                            "chunks, 0 seq and 1 QTS updates"}) == 1 &&
              count_log(log_a, {held}) == 1,
          "TDLib logs once \"Drop held updates at close with current PTS 100: 7 pending and 0 postponed PTS updates, 7 "
          "of them updateNewMessage: server message 21 in PTS 102, ..., server message 27 in PTS 108; 0 postponed "
          "update chunks, 0 seq and 1 QTS updates\": every held message is listed (report 7.4)");

    // postponed: message 31 with PTS 102 waits for getDifference, which is running and gets messages 32 and 33
    Instance b;
    int connection_b = 0;
    bool opened_b = open("s16b", b, connection_b);
    auto t_b = now();
    bool pushed_b = b.dc->send_push(connection_b, tl_updates({tl_update_new_message(message(31), 102)}, date,
                                                            {tl_user(user_id)}));
    vector<WireMessage> wire_b;
    bool running_b = wait_query(driver, *b.dc, wire_b, "updates.getDifference", t_b, 5, "") != nullptr;
    pushed_b &= b.dc->send_push(
        connection_b,
        tl_updates({tl_update_new_message(message(32), 103), tl_update_new_message(message(33), 104)}, date,
                   {tl_user(user_id)}));
    driver.pump(0.2);
    close_instance(driver, b);
    auto log_b = get_log(b.client, b.start);
    check('B', opened_b && pushed_b && running_b && count(b, 31) + count(b, 32) + count(b, 33) == 0,
          "an instance, which is closed while getDifference fills the gap at PTS 101, delivers none of messages 31-33");
    check('P',
          count_log(log_b, {"[ 2]",
                            "Drop held updates at close with current PTS 100: 0 pending and 3 postponed PTS updates, 3 "
                            "of them updateNewMessage: server message 31 in PTS 102, server message 32 in PTS 103, "
                            "server message 33 in PTS 104; 0 postponed update chunks, 0 seq and 0 QTS updates"}) == 1,
          "TDLib logs \"Drop held updates at close with current PTS 100: 0 pending and 3 postponed PTS updates, 3 of "
          "them updateNewMessage: server message 31 in PTS 102, server message 32 in PTS 103, server message 33 in "
          "PTS 104; ...\"");

    // control: nothing is held; a repeated update is counted, and the count since the last summary is logged at close
    Instance c;
    int connection_c = 0;
    bool opened_c = open("s16c", c, connection_c);
    bool pushed_c = true;
    for (int i = 0; i < 3; i++) {  // the first one is applied, the copies are skipped as known
      pushed_c &= c.dc->send_push(connection_c, tl_updates({tl_update_new_message(message(41), 101)}, date,
                                                          {tl_user(user_id)}));
      driver.pump(0.3);
    }
    // an update, which TDLib can't parse, isn't dumped in the log
    auto broken = Tl().i32(0x0badc0de).raw(tl_string("secret text 99")).s;
    pushed_c &= c.dc->send_push(connection_c, broken);
    driver.pump(0.5);
    auto line_close = log_size();
    close_instance(driver, c);
    auto log_c = get_log(c.client, c.start);
    const char *summary = "Don't deliver skipped updates since the previous summary: ";
    auto summaries = find_log(log_c, {"[ 2]", summary});
    check('B', opened_c && pushed_c && count(c, 41) == 1, "message 41, received 3 times, is delivered once");
    check('P', count_log(log_c, {held}) == 0 && count_log(log_a, {held}) + count_log(log_b, {held}) == 2,
          "only the instances, which hold updates at the close, log \"Drop held updates at close\"");
    check('P',
          summaries.size() == 2 &&
              summaries[0].text.find(string(summary) + "1 known, 0 of them in channels; 0 lines about other skipped "
                                                       "updates weren't logged, 0 of them in channels") !=
                  string::npos &&
              summaries[1].index >= line_close &&
              summaries[1].text.find(string(summary) + "1 known, 0 of them in channels; 0 lines about other skipped "
                                                       "updates weren't logged, 0 of them in channels") !=
                  string::npos,
          "the first copy is counted in a summary at once, and the second one in the summary at close: " +
              str(summaries.size()) + " summaries");
    // the line ends after the constructor: the update isn't dumped after it
    auto fetch_failures = find_log(log_c, {"[ 1]", "Failed to fetch update: "});
    const string fetch_end = ", size 20, constructor 0x0badc0de";
    auto fetch_end_pos = fetch_failures.size() == 1 ? fetch_failures[0].text.find(fetch_end) : string::npos;
    check('P',
          fetch_end_pos != string::npos &&
              fetch_failures[0].text.find_first_not_of("\r\n", fetch_end_pos + fetch_end.size()) == string::npos &&
              count_log(log_c, {"secret text"}) + count_log(log_a, {"secret text"}) +
                      count_log(log_b, {"secret text"}) ==
                  0,
          "an update, which TDLib can't parse, is logged as \"Failed to fetch update: ..., size 20, constructor "
          "0x0badc0de\" without a dump of its content, and no line contains the text of a message");
  }

  // ------------------------------------------------------------------ S17: td-patch 0005, identity of skipped updates
  if (want("S17")) {
    std::printf(
        "S17 td-patch 0005: skipped messages and edits are decided by their identity (I5 of the report RC2): a "
        "loaded message isn't a delivered one, edits by their edit date, messages of channels, the rule \"PTS up to "
        "the start\" only for a cold start; the next instance of a hot handover postpones the updates received during "
        "its first getDifference; in normal work a repeated container with an old seq is dropped (the fake DC "
        "answers)\n");
    auto date = static_cast<int32>(td::Clocks::system());
    const int64 user_id = 5000001;
    const int64 channel_id = 1000000001;
    auto count = [&](const Instance &inst, int32 server_message_id) {
      return driver.new_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };
    auto edited = [&](const Instance &inst, int32 server_message_id) {
      return driver.edited_message_count(inst.client, static_cast<int64>(server_message_id) << 20);
    };
    auto peer_user = [&] {
      return Tl().i32(0x59511722).i64(static_cast<uint64>(user_id)).s;
    };
    auto peer_channel = [&] {
      return Tl().i32(0xa2a5371e).i64(static_cast<uint64>(channel_id)).s;
    };
    // message#7600b9d3 in the private chat with the user or a post of the channel, edited at edit_date, if it isn't 0
    auto message = [&](int32 id, bool is_channel, int32 edit_date = 0, int32 message_date = 0) {
      uint32 flags = (is_channel ? 1u << 14 : 0u) | (edit_date != 0 ? 1u << 15 : 0u);
      Tl tl;
      tl.i32(0x7600b9d3)
          .i32(flags)
          .i32(0)
          .i32(static_cast<uint32>(id))
          .raw(is_channel ? peer_channel() : peer_user())
          .i32(static_cast<uint32>(message_date != 0 ? message_date : date))
          .raw(tl_string("secret text " + td::to_string(id)));
      if (edit_date != 0) {
        tl.i32(static_cast<uint32>(edit_date));
      }
      return tl.s;
    };
    auto update = [&](uint32 constructor, const string &m, int32 pts) {
      return Tl().i32(constructor).raw(m).i32(static_cast<uint32>(pts)).i32(1).s;
    };
    const uint32 NEW_MESSAGE = 0x1f2b0afd;
    const uint32 EDIT_MESSAGE = 0xe40370a3;
    const uint32 NEW_CHANNEL_MESSAGE = 0x62ba04d9;
    const uint32 EDIT_CHANNEL_MESSAGE = 0x1b3f4df7;
    // channel#d49f34c6 broadcast with access_hash, title, chatPhotoEmpty and date; the bot is a member
    auto channel = [&] {
      return Tl().i32(0xd49f34c6).i32((1u << 5) | (1u << 13)).i32(0).i64(static_cast<uint64>(channel_id)).i64(0x4321)
          .raw(tl_string("Channel")).i32(0x37c1011c).i32(static_cast<uint32>(date)).s;
    };
    // updates#74ae4240 with the users, the chats and the seq
    auto updates = [&](const vector<string> &list, int32 seq = 0) {
      return Tl().i32(0x74ae4240).vec(list).vec({tl_user(user_id)}).vec({channel()}).i32(static_cast<uint32>(date))
          .i32(static_cast<uint32>(seq)).s;
    };
    // opens an instance with the update state PTS 100, QTS 50, seq 1; during its first getDifference the fake DC
    // pushes the message early_id with PTS 101, which the answer passes without returning it
    auto open = [&](const string &name, bool is_successor, int32 early_id, Instance &inst, int &connection) {
      string dir = work_dir + "/" + name;
      create_fake_db(dir, 0, {}, 1);
      with_pmc(dir, [&](auto &pmc, auto &config) {
        pmc.set("updates.pts", "100");
        pmc.set("updates.qts", "50");
        pmc.set("updates.date", td::to_string(date - 10));
      });
      Options options;
      if (is_successor) {
        options.emplace_back("xsingle_main_session", 1);  // as the server sets it for the next instance of a handover
      }
      inst = open_instance(driver, work_dir, name, 0, {}, options, false, dir);
      inst.dc->set_auto_service(true);  // pongs keep the connection, which TDLib would close without them
      vector<WireMessage> wire;
      auto *first = wait_query(driver, *inst.dc, wire, "updates.getDifference", 0, 10, "");
      connection = first != nullptr ? first->connection : 0;
      bool ok = first != nullptr &&
                inst.dc->send_push(connection, updates({update(NEW_MESSAGE, message(early_id, false), 101)}));
      driver.pump(0.3);  // the push is received while the getDifference, which TDLib sent before, runs
      ok &= first != nullptr && inst.dc->send_result(connection, first->msg_id,
                                                     tl_difference({}, {tl_user(user_id)}, tl_updates_state(101, 50, date)));
      // the date guard of td-patch 0005 uses half of it: 500 seconds
      auto r_unload = driver.call(inst.client, set_integer("message_unload_delay", 1000));
      ok &= r_unload != nullptr && r_unload->get_id() == td_api::ok::ID;
      driver.pump(0.5);
      return ok && inst.ready;
    };
    auto push = [&](Instance &inst, int connection, const string &body) {
      bool ok = inst.dc->send_push(connection, body);
      driver.pump(0.4);
      return ok;
    };

    // the cold start
    Instance a;
    int connection_a = 0;
    bool opened_a = open("s17a", false, 60, a, connection_a);
    auto opened_a_at = td::Clocks::system();
    check('B', opened_a && count(a, 60) == 0,
          "at a cold start a bot drops an update received during its first getDifference: 60 x" + str(count(a, 60)));

    // P7: a message, which the instance loaded, for example, as the reply target of another one, isn't a delivered one;
    // message 71 creates the chat, in which getMessage loads message 72 with messages.getMessages
    bool pushed_a = push(a, connection_a, updates({update(NEW_MESSAGE, message(71, false), 102)}));
    auto t1 = now();
    driver.send(a.client, td_api::make_object<td_api::getMessage>(user_id, static_cast<int64>(72) << 20));
    vector<WireMessage> wire_a;
    auto *get_messages = wait_query(driver, *a.dc, wire_a, "messages.getMessages", t1, 10, "");
    bool loaded = get_messages != nullptr &&
                  a.dc->send_result(get_messages->connection, get_messages->msg_id,
                                    Tl().i32(0x1d73e7ea).vec({message(72, false)}).vec({}).vec({}).vec({tl_user(user_id)}).s);
    driver.pump(0.5);
    pushed_a &= push(a, connection_a, updates({update(NEW_MESSAGE, message(73, false), 103)}));
    check('B', loaded && pushed_a && count(a, 72) == 0 && count(a, 71) == 1 && count(a, 73) == 1,
          "message 72 is loaded by getMessage without updateNewMessage (x" + str(count(a, 72)) +
              "); messages 71 and 73 are delivered in order");
    pushed_a &= push(a, connection_a, updates({update(NEW_MESSAGE, message(72, false), 102)}));
    auto log_a = get_log(a.client, a.start);
    check('P',
          pushed_a && count(a, 72) == 1 &&
              count_log(log_a, {"[ 2]", "Deliver skipped updateNewMessage with server message 72 in a private chat, "
                                        "PTS 102, current PTS 103, getDifference from PTS 100, from updateNewMessage: "
                                        "added"}) == 1,
          "a skipped update of the loaded message 72, which the instance never sent as an update, is delivered once "
          "(P7; known is not delivered): 72 x" + str(count(a, 72)));

    // edits: a skipped edit is delivered, if the instance didn't send this or a newer version as an update
    pushed_a &= push(a, connection_a, updates({update(EDIT_MESSAGE, message(71, false, date + 5), 102)}));
    auto edited71 = edited(a, 71);
    pushed_a &= push(a, connection_a, updates({update(EDIT_MESSAGE, message(71, false, date + 5), 102)}));
    pushed_a &= push(a, connection_a, updates({update(EDIT_MESSAGE, message(71, false, date + 2), 102)}));
    pushed_a &= push(a, connection_a, updates({update(EDIT_MESSAGE, message(74, false, date + 3), 103)}));
    log_a = get_log(a.client, a.start);
    check('P', pushed_a && edited71 == 1 && edited(a, 71) == 1,
          "a skipped edit of the delivered message 71 is delivered once; the same version again and an older one "
          "aren't (no rollback): " + str(edited71) + ", then " + str(edited(a, 71)) + " updateMessageEdited");
    string edit_line =
        "Deliver skipped updateEditMessage with server message 71 edited at " + td::to_string(date + 5) +
        " in a private chat, PTS 102, current PTS 103";
    check('P', count_log(log_a, {"[ 2]", edit_line.c_str()}) == 1,
          "TDLib logs \"Deliver skipped updateEditMessage with server message 71 edited at <date> ...: edited\"");
    check('P', edited(a, 74) == 1 && count(a, 74) == 0,
          "a skipped edit of message 74, which the instance doesn't know, is delivered as an edit: " +
              str(edited(a, 74)) + " updateMessageEdited, " + str(count(a, 74)) + " updateNewMessage");

    // the rule S: at a cold start an update with a PTS up to the PTS of the start (100) is an old one
    pushed_a &= push(a, connection_a, updates({update(NEW_MESSAGE, message(75, false), 100)}));
    log_a = get_log(a.client, a.start);
    check('B', pushed_a && count(a, 75) == 0,
          "at a cold start an update with the PTS 100 of the start isn't delivered: 75 x" + str(count(a, 75)));
    check('P',
          count_log(log_a, {"[ 2]", "Don't deliver skipped updateNewMessage with server message 75 in a private chat, "
                                    "PTS 100, current PTS 103, getDifference from PTS 100, from updateNewMessage: its "
                                    "PTS isn't after the PTS 100 of the cold start"}) == 1,
          "TDLib logs it with its identifier: \"...: its PTS isn't after the PTS 100 of the cold start\"");

    // W28: in normal work a container with a seq, which the server sends again, is dropped as old: one delivery of
    // its callback query (the updates without a sequence of old containers are processed only for continued sessions)
    auto callback = tl_update_bot_callback_query(9001, user_id, 71, "data");
    pushed_a &= push(a, connection_a, updates({callback}, 2));
    pushed_a &= push(a, connection_a, updates({callback}, 2));
    log_a = get_log(a.client, a.start);
    check('B', pushed_a && driver.callback_query_count(a.client, 9001) == 1,
          "a container with seq 2 received twice delivers its callback query once: " +
              str(driver.callback_query_count(a.client, 9001)));
    check('B', count_log(log_a, {"from a continued session"}) == 0,
          "and the updates of an old container aren't processed for a session, which doesn't continue another one");

    // a channel at a cold start: an old update of a channel, which was made before the start and never sent by the
    // instance, isn't delivered, because the instance doesn't keep the PTS of a channel at its start
    pushed_a &= push(a, connection_a, updates({update(NEW_CHANNEL_MESSAGE, message(91, true), 10)}));
    pushed_a &= push(a, connection_a, updates({update(NEW_CHANNEL_MESSAGE, message(92, true), 11)}));
    pushed_a &= push(a, connection_a, updates({update(NEW_CHANNEL_MESSAGE, message(93, true), 11)}));
    pushed_a &= push(a, connection_a, updates({update(NEW_CHANNEL_MESSAGE, message(92, true), 11)}));
    log_a = get_log(a.client, a.start);
    check('B', pushed_a && count(a, 91) == 1 && count(a, 92) == 1 && count(a, 93) == 0,
          "channel posts 91 and 92 are delivered in order (x" + str(count(a, 91)) + ", x" + str(count(a, 92)) +
              "), the old update of post 93 isn't at a cold start (x" + str(count(a, 93)) + ")");
    check('P',
          count_log(log_a, {"[ 2]", "Don't deliver skipped updateNewChannelMessage with server message 93 in ",
                            ", channel PTS 11, current channel PTS 11, from ", ": it is an old update of a channel at a "
                                                                              "cold start"}) == 1,
          "TDLib logs it with its identifier");
    // an update made after the start can't be one, which the previous run delivered: it only came after the update with
    // the next PTS, for example from another session (review of v10.3.7, N2: a production bot lost such an edit)
    while (td::Clocks::system() < opened_a_at + 2) {
      driver.pump(0.1);
    }
    auto new_date = static_cast<int32>(td::Clocks::system());
    pushed_a &= push(a, connection_a, updates({update(NEW_CHANNEL_MESSAGE, message(94, true, 0, new_date), 11)}));
    pushed_a &= push(a, connection_a, updates({update(NEW_CHANNEL_MESSAGE, message(94, true, 0, new_date), 11)}));
    pushed_a &= push(a, connection_a, updates({update(EDIT_CHANNEL_MESSAGE, message(91, true, new_date), 11)}));
    pushed_a &= push(a, connection_a, updates({update(EDIT_CHANNEL_MESSAGE, message(92, true, date - 5), 11)}));
    log_a = get_log(a.client, a.start);
    check('P',
          pushed_a && count(a, 94) == 1 && edited(a, 91) == 1 &&
              count_log(log_a, {"[ 2]", "Deliver skipped updateNewChannelMessage with server message 94 in ",
                                ", channel PTS 11, current channel PTS 11, from ", ": added"}) == 1,
          "the old update of post 94 and the old edit of post 91, which were made after the cold start, are delivered "
          "once (x" +
              str(count(a, 94)) + ", x" + str(edited(a, 91)) + ")");
    check('P',
          edited(a, 92) == 0 &&
              count_log(log_a, {"[ 2]", "Don't deliver skipped updateEditChannelMessage with server message 92 ",
                                ": it is an old update of a channel at a cold start"}) == 1,
          "the edit of post 92, which was made before the start, isn't (x" + str(edited(a, 92)) + ")");
    close_instance(driver, a);
    log_a = get_log(a.client, a.start);
    const char *summary = "Don't deliver skipped updates since the previous summary: ";
    int64 known_a = 0;
    int64 known_channel_a = 0;
    for (auto &line : find_log(log_a, {"[ 2]", summary})) {
      known_a += number_after(line.text, summary);
      known_channel_a += number_after(line.text, " known, ");
    }
    check('P', known_a == 4 && known_channel_a == 2,
          "the known skipped updates (71 edited at <date + 5> again, the older edit of 71, channel posts 92 and 94 "
          "again) are counted in the summaries, the channel posts also as those of channels (report 5.4): " +
              td::to_string(known_a) + " known, " + td::to_string(known_channel_a) + " of them in channels");

    // the next instance of a hot handover: no rule S, the updates of its first getDifference are postponed
    Instance b;
    int connection_b = 0;
    bool opened_b = open("s17b", true, 80, b, connection_b);
    auto log_b = get_log(b.client, b.start);
    check('P',
          opened_b && count(b, 80) == 1 &&
              count_log(log_b, {"[ 2]", "Deliver skipped updateNewMessage with server message 80 in a private chat, "
                                        "PTS 101, current PTS 101, getDifference from PTS 100"}) == 1,
          "the next instance of a hot handover postpones the update received during its first getDifference and "
          "delivers it after the answer passed it: 80 x" + str(count(b, 80)));
    bool pushed_b = push(b, connection_b, updates({update(NEW_MESSAGE, message(81, false), 100)}));
    log_b = get_log(b.client, b.start);
    check('P',
          pushed_b && count(b, 81) == 1 &&
              count_log(log_b, {"[ 2]", "Deliver skipped updateNewMessage with server message 81 in a private chat, "
                                        "PTS 100, current PTS 101, getDifference from PTS 100"}) == 1,
          "the next instance applies no rule \"PTS up to the start\": message 81 with the PTS 100 of its start, which "
          "it never sent, is delivered once (the mutation s_rule_successor loses it): 81 x" + str(count(b, 81)));
    pushed_b &= push(b, connection_b, updates({update(NEW_CHANNEL_MESSAGE, message(91, true), 10)}));
    pushed_b &= push(b, connection_b, updates({update(NEW_CHANNEL_MESSAGE, message(92, true), 11)}));
    pushed_b &= push(b, connection_b, updates({update(NEW_CHANNEL_MESSAGE, message(93, true), 11)}));
    pushed_b &= push(b, connection_b, updates({update(NEW_CHANNEL_MESSAGE, message(92, true), 11)}));
    pushed_b &= push(b, connection_b, updates({update(EDIT_CHANNEL_MESSAGE, message(91, true, date + 4), 11)}));
    log_b = get_log(b.client, b.start);
    check('B', pushed_b && count(b, 91) == 1 && count(b, 92) == 1,
          "channel posts 91 and 92 are delivered once (x" + str(count(b, 91)) + ", x" + str(count(b, 92)) + ")");
    check('P', count(b, 93) == 1 && edited(b, 91) == 1,
          "the old update of channel post 93, which the next instance never sent, is delivered once (x" +
              str(count(b, 93)) + "), and so is the skipped edit of post 91 (x" + str(edited(b, 91)) + ")");
    close_instance(driver, b);
    log_b = get_log(b.client, b.start);
    check('B', count_log(log_a, {"[ 1]"}) + count_log(log_b, {"[ 1]"}) == 0, "TDLib logs no error");
    check('P',
          count_log(log_a, {"Deliver skipped updateEditMessage"}) > 0 &&
              count_log(log_a, {"secret text"}) + count_log(log_b, {"secret text"}) == 0,
          "no line about a skipped update contains the text of a message");
  }

  // ------------------------------------------------------------------ S18
  if (want("S18")) {
    std::printf(
        "S18 td-patch 0005: the matrix of the answers to the repair of a single missing PTS: every kind of update X, "
        "whose PTS is the missing one or a later one, and every order of the answer and the other copies of X (the fake "
        "DC answers as the Telegram server does)\n");
    run_repair_matrix(work_dir);
  }

  // ------------------------------------------------------------------ S19
  if (want("S19")) {
    std::printf(
        "S19 td-patch 0005: a send, which Telegram answers with 500 POSTPONED_TIMEOUT after it created the message: "
        "the matrix of the answers to the repeated query and of the orders of the surrounding updates\n");
    run_send_matrix(work_dir);
  }

  std::printf("baseline: %d passed, %d failed; patch: %d passed, %d failed\n", baseline_passed, baseline_failed,
              patch_passed, patch_failed);
  bool ok = expect_unpatched ? baseline_failed == 0 && patch_passed == 0 : baseline_failed == 0 && patch_failed == 0;
  std::printf("%s (%s)\n", ok ? "ALL OK" : "FAILED", expect_unpatched ? "unpatched TDLib expected" : "patched TDLib");
  std::fflush(stdout);
  std::_Exit(ok ? 0 : 1);
}

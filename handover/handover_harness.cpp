// Live harness for hot handovers of a bot between two TDLib instances (td-patch 0003-hot-handover-sessions).
//
// Runs the stage 0 and stage 1 experiments of the design on a real test bot directly with TDLib, without the Bot API
// server: the instances of the bot under test are TDLib clients in this process, the poster bot posts numbered posts
// through api.telegram.org with curl. Every event is written to events-<mode>-<time>.jsonl and analysed at the end.
//
//   stage0     one ordinary instance: session_count (the server's tmp_sessions), PFS, and whether posts arrive
//   overlap    E1: instance A on the bot database and instance B on a copy run together with one main session each
//   subscribe  E4: overlap; then A sends queries in invokeWithoutUpdates and reconnects; then A is offline for a while
//   handover   E2/E3: repeated hot handovers exactly as the design cuts them, with posts, bursts, load, manual
//              messages and buttons, and an in-flight request that must complete in the old instance after the cut
//   analyze    analyse an events file again
//   selftest   offline: the analysis on synthetic events and the database copy (no network, no token)
//   dryrun     offline: real TDLib instances on a fake database behind a local fake DC, 3 handovers (no token)
//
// Tokens and identifiers are read only from environment variables; see README.md.

#include "fake_dc.h"

#include "td/telegram/Client.h"
#include "td/telegram/td_api.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/JsonBuilder.h"
#include "td/utils/misc.h"
#include "td/utils/port/FileFd.h"
#include "td/utils/port/path.h"
#include "td/utils/port/Stat.h"
#include "td/utils/Random.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace {

using td::int32;
using td::int64;
using td::string;
using td::uint64;
using td::vector;
namespace td_api = td::td_api;
using Object = td_api::object_ptr<td_api::Object>;
using Function = td_api::object_ptr<td_api::Function>;

double now() {
  return td::Clocks::system();
}

// ------------------------------------------------------------------------------------------------ output
double g_start_time = now();

void say(const char *format, ...) {
  char buf[2048];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buf, sizeof(buf), format, args);
  va_end(args);
  std::printf("[%8.3f] %s\n", now() - g_start_time, buf);
  std::fflush(stdout);
}

string json_escape(td::Slice s) {
  string r;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      r += '\\';
      r += static_cast<char>(c);
    } else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", c);
      r += buf;
    } else {
      r += static_cast<char>(c);
    }
  }
  return r;
}

class EventLog {
 public:
  void open(const string &path) {
    file_ = std::fopen(path.c_str(), "w");
    if (file_ == nullptr) {
      say("can't open %s", path.c_str());
      std::exit(2);
    }
  }
  void write(const string &line) {
    std::lock_guard<std::mutex> guard(mutex_);
    lines_.push_back(line);
    if (file_ != nullptr) {
      std::fprintf(file_, "%s\n", line.c_str());
      std::fflush(file_);
    }
  }
  vector<string> lines() {
    std::lock_guard<std::mutex> guard(mutex_);
    return lines_;
  }
  void close() {
    if (file_ != nullptr) {
      std::fclose(file_);
      file_ = nullptr;
    }
  }

 private:
  std::mutex mutex_;
  FILE *file_ = nullptr;
  vector<string> lines_;
};
EventLog g_events;

// a JSON line of the events file: Ev("name").str("key", value).num(...).emit()
class Ev {
 public:
  explicit Ev(const char *name, double t = 0) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "{\"t\":%.6f,\"ev\":\"", t == 0 ? now() : t);
    s_ = buf;
    s_ += name;
    s_ += '"';
  }
  Ev &str(const char *key, const char *value) {
    return str(key, td::CSlice(value, value + std::strlen(value)));
  }
  Ev &str(const char *key, td::CSlice value) {
    s_ += PSTRING() << ",\"" << key << "\":\"" << json_escape(value) << '"';
    return *this;
  }
  Ev &num(const char *key, int64 value) {
    s_ += PSTRING() << ",\"" << key << "\":" << value;
    return *this;
  }
  Ev &dbl(const char *key, double value) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), ",\"%s\":%.6f", key, value);
    s_ += buf;
    return *this;
  }
  string line() const {
    return s_ + "}";
  }
  void emit() const {
    g_events.write(line());
  }

 private:
  string s_;
};

// ------------------------------------------------------------------------------------------------ configuration
struct Config {
  string mode;
  string dir = "harness-data";
  int32 api_id = 0;
  string api_hash;
  string bot_token;
  string poster_token;
  int64 chat_id = 0;
  int64 user_id = 0;
  string inflight_url;
  bool test_dc = false;
  std::map<string, string> args;

  double num(const string &key, double default_value) const {
    auto it = args.find(key);
    return it == args.end() ? default_value : std::atof(it->second.c_str());
  }
  string str(const string &key, const string &default_value) const {
    auto it = args.find(key);
    return it == args.end() ? default_value : it->second;
  }
};
Config cfg;

string env(const char *name) {
  const char *value = std::getenv(name);
  return value == nullptr ? string() : string(value);
}

// ------------------------------------------------------------------------------------------------ Bot API by curl
struct HttpResponse {
  int code = 0;  // HTTP status, 0 if curl failed
  string body;
};

// the token is passed to curl in its configuration on stdin, so it never appears in a command line
HttpResponse bot_api(const string &token, const string &method, const vector<std::pair<string, string>> &params,
                     int max_time) {
  auto quote = [](const string &s) {
    string r = "\"";
    for (char c : s) {
      if (c == '"' || c == '\\') {
        r += '\\';
      }
      r += c;
    }
    return r + "\"";
  };
  string config = "url = " + quote("https://api.telegram.org/bot" + token + "/" + method) + "\n";
  config += "max-time = " + td::to_string(max_time) + "\n";
  for (auto &param : params) {
    config += "data-urlencode = " + quote(param.first + "=" + param.second) + "\n";
  }
  config += "write-out = \"\\n%{http_code}\"\n";
  int in[2];
  int out[2];
  if (pipe(in) != 0 || pipe(out) != 0) {
    return {};
  }
  pid_t pid = fork();
  if (pid == 0) {
    dup2(in[0], 0);
    dup2(out[1], 1);
    close(in[0]);
    close(in[1]);
    close(out[0]);
    close(out[1]);
    execlp("curl", "curl", "-sS", "-K", "-", static_cast<char *>(nullptr));
    _exit(127);
  }
  close(in[0]);
  close(out[1]);
  if (pid < 0) {
    close(in[1]);
    close(out[0]);
    return {};
  }
  auto written = ::write(in[1], config.data(), config.size());
  (void)written;
  close(in[1]);
  string output;
  char buf[65536];
  ssize_t r;
  while ((r = ::read(out[0], buf, sizeof(buf))) > 0) {
    output.append(buf, static_cast<size_t>(r));
  }
  close(out[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  HttpResponse response;
  auto pos = output.rfind('\n');
  if (pos != string::npos) {
    response.code = std::atoi(output.c_str() + pos + 1);
    response.body = output.substr(0, pos);
  }
  return response;
}

// returns the field "result" of a Bot API answer, or an error
td::Result<td::JsonValue> parse_bot_api(string &body) {
  TRY_RESULT(value, td::json_decode(body));
  if (value.type() != td::JsonValue::Type::Object) {
    return td::Status::Error("not an object");
  }
  auto &object = value.get_object();
  TRY_RESULT(ok, object.get_optional_bool_field("ok"));
  if (!ok) {
    TRY_RESULT(description, object.get_optional_string_field("description"));
    return td::Status::Error(description);
  }
  return object.extract_field("result");
}

// ------------------------------------------------------------------------------------------------ poster bot P
// posts "#<n> t=<unix ms>" into the channel: periodically and at scheduled moments (bursts around handovers)
class Poster {
 public:
  void start(double interval) {
    interval_ = interval;
    thread_ = std::thread([this] { run(); });
  }
  void schedule(double at) {
    std::lock_guard<std::mutex> guard(mutex_);
    scheduled_.insert(at);
    cv_.notify_all();
  }
  void stop_periodic() {
    std::lock_guard<std::mutex> guard(mutex_);
    interval_ = 0;
  }
  void stop() {
    {
      std::lock_guard<std::mutex> guard(mutex_);
      stop_ = true;
      cv_.notify_all();
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  int64 sent() const {
    return next_n_ - 1;
  }

 private:
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::multiset<double> scheduled_;
  double interval_ = 0;
  double next_periodic_ = 0;
  bool stop_ = false;
  std::atomic<int64> next_n_{1};

  void run() {
    next_periodic_ = now() + 1;
    while (true) {
      bool burst = false;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
          if (stop_) {
            return;
          }
          double next = interval_ > 0 ? next_periodic_ : 1e100;
          if (!scheduled_.empty()) {
            next = std::min(next, *scheduled_.begin());
          }
          if (now() >= next) {
            if (!scheduled_.empty() && *scheduled_.begin() <= now()) {
              scheduled_.erase(scheduled_.begin());
              burst = true;
            } else {
              next_periodic_ = std::max(next_periodic_ + interval_, now());
            }
            break;
          }
          cv_.wait_for(lock,
                       std::chrono::milliseconds(std::max(1, std::min(200, static_cast<int>((next - now()) * 1000)))));
        }
      }
      post(burst);
    }
  }

  void post(bool burst) {
    auto n = next_n_++;
    auto ts = now();
    auto text = PSTRING() << '#' << n << " t=" << static_cast<int64>(ts * 1000);
    auto response =
        bot_api(cfg.poster_token, "sendMessage",
                {{"chat_id", td::to_string(cfg.chat_id)}, {"text", text}, {"disable_notification", "true"}}, 15);
    int64 mid = 0;
    string error;
    auto result = parse_bot_api(response.body);
    if (result.is_ok() && result.ok().type() == td::JsonValue::Type::Object) {
      mid = result.ok().get_object().get_optional_long_field("message_id").move_as_ok();
    } else if (result.is_error()) {
      error = result.error().message().str();
    }
    Ev("p_send")
        .num("n", n)
        .num("mid", mid)
        .num("code", response.code)
        .dbl("ts", ts)
        .dbl("lat", now() - ts)
        .num("burst", burst)
        .str("err", error)
        .emit();
    if (response.code != 200) {
      say("poster: #%" PRId64 " failed: HTTP %d %s", n, response.code, error.c_str());
    }
  }
};

// P's getUpdates: channel posts of the bot under test, to check that each in-flight post exists exactly once
class Observer {
 public:
  void start() {
    thread_ = std::thread([this] { run(); });
  }
  void stop() {
    stop_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::thread thread_;
  std::atomic<bool> stop_{false};

  void run() {
    int64 offset = 0;
    while (!stop_) {
      auto response = bot_api(cfg.poster_token, "getUpdates",
                              {{"offset", td::to_string(offset)},
                               {"timeout", "5"},
                               {"allowed_updates", "[\"channel_post\",\"edited_channel_post\"]"}},
                              15);
      if (response.code == 409) {
        say("observer: the poster bot has a webhook or another getUpdates consumer; observer is disabled");
        Ev("p_obs_disabled").num("code", response.code).emit();
        return;
      }
      auto result = parse_bot_api(response.body);
      if (result.is_error() || result.ok().type() != td::JsonValue::Type::Array) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        continue;
      }
      auto value = result.move_as_ok();
      for (auto &update : value.get_array()) {
        if (update.type() != td::JsonValue::Type::Object) {
          continue;
        }
        auto &object = update.get_object();
        offset = std::max(offset, object.get_optional_long_field("update_id").move_as_ok() + 1);
        for (string field : {"channel_post", "edited_channel_post"}) {
          if (!object.has_field(field)) {
            continue;
          }
          auto post = object.extract_field(field);
          if (post.type() != td::JsonValue::Type::Object) {
            continue;
          }
          auto &p = post.get_object();
          auto text = p.get_optional_string_field("caption").move_as_ok();
          if (text.empty()) {
            text = p.get_optional_string_field("text").move_as_ok();
          }
          Ev("p_obs")
              .str("field", field)
              .num("mid", p.get_optional_long_field("message_id").move_as_ok())
              .str("text", text.substr(0, 64))
              .emit();
        }
      }
    }
  }
};

// ------------------------------------------------------------------------------------------------ TDLib log
struct TdLogLine {
  double t;
  int client;
  string text;
};
std::mutex g_td_log_mutex;
std::deque<TdLogLine> g_td_log;

void on_td_log(int verbosity_level, const char *message) {
  int client = 0;
  const char *tag = std::strstr(message, "[#");
  if (tag != nullptr) {
    client = std::atoi(tag + 2);
  }
  std::lock_guard<std::mutex> guard(g_td_log_mutex);
  g_td_log.push_back({now(), client, message});
}

// what a log line of TDLib means for the experiment
const char *ABORT_PATTERNS[] = {"AUTH_KEY_DUPLICATED", "Invalidate main key", "Drop main key",     "Destroy auth key",
                                "SESSION_REVOKED",     "USER_DEACTIVATED",    "Lost authorization"};
const char *FAIL_PATTERNS[] = {"AUTH_KEY_",
                               "Invalidate tmp_key",
                               "Receive MTProto error",
                               "BindKey failed",
                               "Check main key failed",
                               "Session failed",
                               // a catch-up that skips updates (UpdatesManager.cpp:2168-2175, 4608-4618, 3056-3066)
                               "from on updates_differenceTooLong",
                               "from updatePtsChanged",
                               "PTS changes from",
                               "PTS decreases from",
                               "Receive differenceTooLong"};
const char *INFO_PATTERNS[] = {"Generate new session_id", "[session_count:", "tmp_auth_key", "auth_dropTempAuthKeys",
                               "Update auth key",         "BEGIN GET DIFFERENCE"};

string classify_td_log(const string &text) {
  for (auto p : ABORT_PATTERNS) {
    if (text.find(p) != string::npos) {
      return "abort";
    }
  }
  for (auto p : FAIL_PATTERNS) {
    if (text.find(p) != string::npos) {
      return "fail";
    }
  }
  for (auto p : INFO_PATTERNS) {
    if (text.find(p) != string::npos) {
      return "info";
    }
  }
  return string();
}

// ------------------------------------------------------------------------------------------------ TDLib clients
class Tdlib {
 public:
  using Handler = std::function<void(Object)>;

  int create() {
    return client_manager_.create_client_id();
  }
  void send(int client, Function f, Handler handler = nullptr) {
    auto id = next_id_++;
    if (handler) {
      handlers_[id] = std::move(handler);
    }
    client_manager_.send(client, id, std::move(f));
  }
  void set_update_handler(std::function<void(int, Object)> handler) {
    on_update_ = std::move(handler);
  }
  void receive(double timeout) {
    auto response = client_manager_.receive(timeout);
    if (response.object == nullptr) {
      return;
    }
    if (response.request_id == 0) {
      on_update_(response.client_id, std::move(response.object));
      return;
    }
    auto it = handlers_.find(response.request_id);
    if (it != handlers_.end()) {
      auto handler = std::move(it->second);
      handlers_.erase(it);
      handler(std::move(response.object));
    }
  }

 private:
  td::ClientManager client_manager_;
  uint64 next_id_ = 1;
  std::map<uint64, Handler> handlers_;
  std::function<void(int, Object)> on_update_;
};

bool is_ok(const Object &object) {
  return object != nullptr && object->get_id() != td_api::error::ID;
}
string error_text(const Object &object) {
  if (object == nullptr) {
    return "timeout";
  }
  if (object->get_id() == td_api::error::ID) {
    auto &error = static_cast<const td_api::error &>(*object);
    return PSTRING() << error.code_ << ' ' << error.message_;
  }
  return string();
}

td_api::object_ptr<td_api::setOption> option(const string &name, int value) {  // 1 - true, -1 - empty
  if (value < 0) {
    return td_api::make_object<td_api::setOption>(name, td_api::make_object<td_api::optionValueEmpty>());
  }
  return td_api::make_object<td_api::setOption>(name, td_api::make_object<td_api::optionValueBoolean>(value > 0));
}

td_api::object_ptr<td_api::formattedText> text(const string &s) {
  return td_api::make_object<td_api::formattedText>(s, vector<td_api::object_ptr<td_api::textEntity>>());
}

const char *auth_state_name(int32 id) {
  switch (id) {
    case td_api::authorizationStateWaitTdlibParameters::ID:
      return "waitTdlibParameters";
    case td_api::authorizationStateWaitPhoneNumber::ID:
      return "waitPhoneNumber";
    case td_api::authorizationStateReady::ID:
      return "ready";
    case td_api::authorizationStateLoggingOut::ID:
      return "loggingOut";
    case td_api::authorizationStateClosing::ID:
      return "closing";
    case td_api::authorizationStateClosed::ID:
      return "closed";
    default:
      return "other";
  }
}

const char *connection_state_name(int32 id) {
  switch (id) {
    case td_api::connectionStateWaitingForNetwork::ID:
      return "waitingForNetwork";
    case td_api::connectionStateConnectingToProxy::ID:
      return "connectingToProxy";
    case td_api::connectionStateConnecting::ID:
      return "connecting";
    case td_api::connectionStateUpdating::ID:
      return "updating";
    case td_api::connectionStateReady::ID:
      return "ready";
    default:
      return "other";
  }
}

// ------------------------------------------------------------------------------------------------ database files
string slot_dir(int slot) {
  return cfg.dir + "/bot-" + td::to_string(slot);
}
string pointer_path() {
  return cfg.dir + "/bot-db";
}

int read_pointer() {
  auto r = td::read_file_str(pointer_path());
  return r.is_ok() && !r.ok().empty() && r.ok()[0] == '1' ? 1 : 0;
}

td::Status write_file_synced(const string &path, td::Slice data) {
  auto tmp = path + ".tmp";
  TRY_RESULT(fd, td::FileFd::open(tmp, td::FileFd::Write | td::FileFd::Create | td::FileFd::Truncate));
  TRY_RESULT(written, fd.write(data));
  if (written != data.size()) {
    return td::Status::Error("short write");
  }
  TRY_STATUS(fd.sync());
  fd.close();
  TRY_STATUS(td::rename(tmp, path));
  auto dir = path.substr(0, path.rfind('/'));
  int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (dir_fd >= 0) {
    ::fsync(dir_fd);
    ::close(dir_fd);
  }
  return td::Status::OK();
}

// copies td.binlog of a slot into another slot and optionally moves the pointer there; fails if the file changed
// during the copy, because then the copy may end with a torn record
td::Result<size_t> copy_database(int from_slot, int to_slot, bool move_pointer) {
  auto path = slot_dir(from_slot) + "/td.binlog";
  TRY_RESULT(stat_before, td::stat(path));
  TRY_RESULT(data, td::read_file_str(path));
  TRY_RESULT(stat_after, td::stat(path));
  if (static_cast<size_t>(stat_before.size_) != data.size() || static_cast<size_t>(stat_after.size_) != data.size() ||
      stat_before.mtime_nsec_ != stat_after.mtime_nsec_) {
    return td::Status::Error("the binlog changed during the copy");
  }
  TRY_STATUS(td::mkpath(slot_dir(to_slot) + "/"));
  TRY_STATUS(write_file_synced(slot_dir(to_slot) + "/td.binlog", data));
  if (move_pointer) {
    TRY_STATUS(write_file_synced(pointer_path(), td::to_string(to_slot)));
  }
  return data.size();
}

// ------------------------------------------------------------------------------------------------ the harness
struct PendingSend {
  string kind;  // "load", "inflight", "prompt"
  int64 k = 0;
  double t_enqueue = 0;
  bool held = false;
};

struct Instance {
  string name;
  int client = 0;
  int slot = 0;
  bool successor = false;
  bool allow_login = false;
  int32 auth_state = 0;
  bool ready = false;
  bool retired = false;
  bool closing = false;
  bool closed = false;
  double t_create = 0;
  double t_ready = 0;
  double t_connected = 0;
  double t_retired = 0;
  double t_last_update = 0;
  double drain_deadline = 0;
  int pending_requests = 0;
  std::map<int64, PendingSend> pending_sends;  // temporary message identifier -> what was sent
  string session_count;
  td::unique_ptr<fake_dc::FakeDc> dry_dc;  // dryrun only
};

struct HeldRequest {
  string kind;
  string marker;
  std::function<Function()> make;
  double t_enqueue;
};

class Harness {
 public:
  Harness() {
    td_.set_update_handler([this](int client, Object object) { on_update(client, std::move(object)); });
  }

  // ---------------------------------------------------------------- basic loop
  void pump(double seconds) {
    auto end = now() + seconds;
    do {
      td_.receive(std::min(0.02, std::max(0.0, end - now())));
      tick();
    } while (now() < end);
  }

  bool pump_until(const std::function<bool()> &condition, double timeout) {
    auto end = now() + timeout;
    while (now() < end) {
      if (condition()) {
        return true;
      }
      td_.receive(0.01);
      tick();
    }
    return condition();
  }

  Object call(Instance &inst, Function f, double timeout = 10) {
    bool done = false;
    Object result;
    inst.pending_requests++;
    td_.send(inst.client, std::move(f), [&done, &result, &inst](Object object) {
      inst.pending_requests--;
      result = std::move(object);
      done = true;
    });
    pump_until([&] { return done; }, timeout);
    return result;
  }

  // ---------------------------------------------------------------- instances
  enum class Options { Plain, Single, Successor };

  Instance &create_instance(const string &name, int slot, Options options, bool allow_login = false) {
    auto inst = td::make_unique<Instance>();
    inst->name = name;
    inst->slot = slot;
    inst->successor = options == Options::Successor;
    inst->allow_login = allow_login;
    inst->client = td_.create();
    inst->t_create = now();
    td::mkpath(slot_dir(slot) + "/").ensure();
    td::mkpath(cfg.dir + "/files/").ensure();
    Ev("inst_create")
        .str("inst", name)
        .num("slot", slot)
        .num("successor", inst->successor)
        .str("options", options == Options::Plain    ? "plain"
                        : options == Options::Single ? "single"
                                                     : "successor")
        .emit();
    // the x-options are persistent, so all of them are set explicitly at every start
    auto on_option = [name](Object r) {
      Ev("inst_option").str("inst", name).num("ok", is_ok(r)).str("err", error_text(r)).emit();
    };
    td_.send(inst->client, option("xsingle_main_session", options == Options::Plain ? -1 : 1), on_option);
    td_.send(inst->client, option("xkeep_temp_auth_keys", options == Options::Successor || keep_all_ ? 1 : -1),
             on_option);
    td_.send(inst->client, option("xinvoke_without_updates", -1), on_option);
    auto parameters = td_api::make_object<td_api::setTdlibParameters>();
    parameters->use_test_dc_ = cfg.test_dc;
    parameters->database_directory_ = slot_dir(slot);
    parameters->files_directory_ = cfg.dir + "/files";
    parameters->use_message_database_ = false;
    parameters->api_id_ = cfg.api_id;
    parameters->api_hash_ = cfg.api_hash;
    parameters->system_language_code_ = "en";
    parameters->device_model_ = "server";
    parameters->application_version_ = "handover-harness";
    td_.send(inst->client, std::move(parameters));
    by_client_[inst->client] = inst.get();
    instances_.push_back(std::move(inst));
    return *instances_.back();
  }

  void close_instance(Instance &inst, double timeout = 30) {
    if (inst.closed) {
      return;
    }
    inst.closing = true;
    td_.send(inst.client, td_api::make_object<td_api::close>());
    pump_until([&] { return inst.closed; }, timeout);
  }

  string get_option(Instance &inst, const string &name) {
    auto r = call(inst, td_api::make_object<td_api::getOption>(name), 10);
    if (r == nullptr) {
      return "timeout";
    }
    switch (r->get_id()) {
      case td_api::optionValueBoolean::ID:
        return static_cast<td_api::optionValueBoolean &>(*r).value_ ? "true" : "false";
      case td_api::optionValueInteger::ID:
        return td::to_string(static_cast<td_api::optionValueInteger &>(*r).value_);
      case td_api::optionValueString::ID:
        return static_cast<td_api::optionValueString &>(*r).value_;
      case td_api::optionValueEmpty::ID:
        return "empty";
      default:
        return "error";
    }
  }

  // ---------------------------------------------------------------- safety
  [[noreturn]] void abort_run(const string &reason) {
    say("ABORT: %s", reason.c_str());
    Ev("abort").str("reason", reason).emit();
    aborting_ = true;
    for (auto &inst : instances_) {
      if (!inst->closed) {
        inst->closing = true;
        td_.send(inst->client, td_api::make_object<td_api::close>());
      }
    }
    pump_until(
        [&] {
          for (auto &inst : instances_) {
            if (!inst->closed) {
              return false;
            }
          }
          return true;
        },
        20);
    finish(3);
  }

  // the instance must have one main session with temporary keys, i.e. td-patch 0003 is in the binary and
  // the server allows at least 2 main sessions; otherwise an overlap would invalidate the bot's key
  void check_guard(Instance &inst, bool bypass_session_count = false) {
    for (int i = 0;
         i < (bypass_session_count ? 1 : 30) && (inst.session_count.empty() || inst.session_count == "empty"); i++) {
      inst.session_count = get_option(inst, "session_count");
      if (inst.session_count.empty() || inst.session_count == "empty") {
        pump(1.0);
      }
    }
    pump(bypass_session_count ? 0.5 : 3.0);  // let the main session start and log
    drain_td_log();
    auto n = std::atoi(inst.session_count.c_str());
    size_t warnings = 0;
    size_t temp_main = 0;
    size_t main_sessions = 0;
    for (auto &line : td_log_by_client_[inst.client]) {
      warnings += line.find("[session_count:") != string::npos;
      bool generate = line.find("Generate new session_id") != string::npos && line.find("for main DC") != string::npos;
      main_sessions += generate;
      temp_main += generate && line.find("temp") != string::npos;
    }
    Ev("guard")
        .str("inst", inst.name)
        .num("session_count", n)
        .num("session_count_warnings", warnings)
        .num("main_sessions", main_sessions)
        .num("temp_main_sessions", temp_main)
        .emit();
    say("guard: session_count=%d, main sessions=%zu (with temporary keys %zu), session_count warnings=%zu", n,
        main_sessions, temp_main, warnings);
    if (warnings != 0 || main_sessions == 0) {
      abort_run("the instance doesn't run one main session: td-patch 0003 is missing or not applied");
    }
    // --ignore-session-limit=1 runs two instances even without the server's permission, to find out whether the
    // server enforces the limit for bots; for test bots only: the documented result is AUTH_KEY_DUPLICATED
    bool ignore_limit = !bypass_session_count && n < 2 && cfg.num("ignore-session-limit", 0) > 0;
    if (ignore_limit) {
      Ev("limit_ignored").str("inst", inst.name).num("session_count", n).emit();
      say("WARNING: the server allows %d main session(s) for this bot; the limit is ignored by "
          "--ignore-session-limit=1, two instances at once may invalidate the bot's key",
          n);
    } else if (!bypass_session_count && n < 2) {
      abort_run(PSTRING() << "NO-GO: the server allows " << n
                          << " main session(s) for this bot; two instances at once would invalidate its key");
    }
    if (!bypass_session_count && !ignore_limit && temp_main == 0) {
      abort_run("the main session doesn't use a temporary key, although the server requires it for parallel sessions");
    }
  }

  // ---------------------------------------------------------------- updates
  void on_update(int client, Object object) {
    auto it = by_client_.find(client);
    if (it == by_client_.end()) {
      return;
    }
    auto &inst = *it->second;
    switch (object->get_id()) {
      case td_api::updateAuthorizationState::ID: {
        auto id = static_cast<td_api::updateAuthorizationState &>(*object).authorization_state_->get_id();
        inst.auth_state = id;
        Ev("auth_state").str("inst", inst.name).str("state", auth_state_name(id)).emit();
        if (id == td_api::authorizationStateWaitPhoneNumber::ID) {
          if (!inst.allow_login) {
            abort_run(PSTRING() << "the database of " << inst.name << " isn't authorized");
          }
          say("%s: logging in with the bot token", inst.name.c_str());
          td_.send(inst.client, td_api::make_object<td_api::checkAuthenticationBotToken>(cfg.bot_token), [](Object r) {
            if (!is_ok(r)) {
              say("login failed: %s", error_text(r).c_str());
            }
          });
        } else if (id == td_api::authorizationStateReady::ID) {
          inst.ready = true;
          inst.t_ready = now();
          say("%s: authorized %.3f s after creation", inst.name.c_str(), inst.t_ready - inst.t_create);
        } else if (id == td_api::authorizationStateLoggingOut::ID || id == td_api::authorizationStateClosing::ID ||
                   id == td_api::authorizationStateClosed::ID) {
          if (id == td_api::authorizationStateClosed::ID) {
            inst.closed = true;
            on_closed(inst);
          }
          if (!inst.closing && !aborting_) {
            abort_run(PSTRING() << inst.name << " lost its authorization: " << auth_state_name(id));
          }
        }
        return;
      }
      case td_api::updateConnectionState::ID: {
        auto id = static_cast<td_api::updateConnectionState &>(*object).state_->get_id();
        Ev("conn_state").str("inst", inst.name).str("state", connection_state_name(id)).emit();
        if (id == td_api::connectionStateReady::ID && inst.t_connected == 0) {
          inst.t_connected = now();
        }
        return;
      }
      case td_api::updateOption::ID: {
        auto &update = static_cast<td_api::updateOption &>(*object);
        if (update.name_ == "use_pfs" || update.name_ == "session_count") {
          Ev("option").str("inst", inst.name).str("name", update.name_).emit();
        }
        return;
      }
      case td_api::updateNewMessage::ID:
        return on_message(inst, *static_cast<td_api::updateNewMessage &>(*object).message_);
      case td_api::updateMessageEdited::ID: {
        auto &update = static_cast<td_api::updateMessageEdited &>(*object);
        inst.t_last_update = now();
        Ev("upd")
            .str("inst", inst.name)
            .str("kind", "edit")
            .str("box", box(update.chat_id_))
            .num("chat", update.chat_id_)
            .num("mid", update.message_id_ >> 20)
            .num("edit", update.edit_date_)
            .emit();
        return;
      }
      case td_api::updateNewCallbackQuery::ID: {
        auto &update = static_cast<td_api::updateNewCallbackQuery &>(*object);
        inst.t_last_update = now();
        string data;
        if (update.payload_ != nullptr && update.payload_->get_id() == td_api::callbackQueryPayloadData::ID) {
          data = static_cast<td_api::callbackQueryPayloadData &>(*update.payload_).data_;
        }
        int64 k = data.size() > 1 && data[0] == 'b' ? std::atoll(data.c_str() + 1) : -1;
        Ev("upd")
            .str("inst", inst.name)
            .str("kind", "cb")
            .str("box", "none")
            .num("k", k)
            .num("qid", update.id_)
            .str("text", data)
            .emit();
        say("%s: button %s pressed", inst.name.c_str(), data.c_str());
        auto query_id = update.id_;
        auto answer = PSTRING() << data << " received by " << inst.name;
        route("answer", data, [query_id, answer] {
          return td_api::make_object<td_api::answerCallbackQuery>(query_id, answer, false, string(), 0);
        });
        return;
      }
      case td_api::updateChatMember::ID: {  // a QTS update: updateBotStopped, updateChannelParticipant, ...
        auto &update = static_cast<td_api::updateChatMember &>(*object);
        inst.t_last_update = now();
        auto status = update.new_chat_member_ == nullptr || update.new_chat_member_->status_ == nullptr
                          ? string("none")
                          : td::to_string(update.new_chat_member_->status_->get_id());
        Ev("upd")
            .str("inst", inst.name)
            .str("kind", "member")
            .str("box", "qts")
            .num("chat", update.chat_id_)
            .num("edit", update.date_)
            .str("text", status)
            .emit();
        say("%s: chat member update in %" PRId64, inst.name.c_str(), update.chat_id_);
        return;
      }
      case td_api::updateMessageSendSucceeded::ID: {
        auto &update = static_cast<td_api::updateMessageSendSucceeded &>(*object);
        on_send_result(inst, update.old_message_id_, update.message_->id_ >> 20, string());
        return;
      }
      case td_api::updateMessageSendFailed::ID: {
        auto &update = static_cast<td_api::updateMessageSendFailed &>(*object);
        on_send_result(inst, update.old_message_id_, 0,
                       update.error_ == nullptr ? string("error")
                                                : PSTRING() << update.error_->code_ << ' ' << update.error_->message_);
        return;
      }
      default:
        return;
    }
  }

  static const char *box(int64 chat_id) {
    if (chat_id > 0) {
      return "common";  // private chats
    }
    return chat_id <= -1000000000000 ? "channel" : "common";  // supergroups and channels, or basic groups
  }

  static string message_text(const td_api::message &message) {
    if (message.content_ == nullptr) {
      return string();
    }
    switch (message.content_->get_id()) {
      case td_api::messageText::ID:
        return static_cast<const td_api::messageText &>(*message.content_).text_->text_;
      case td_api::messageDocument::ID: {
        auto &caption = static_cast<const td_api::messageDocument &>(*message.content_).caption_;
        return caption == nullptr ? string() : caption->text_;
      }
      case td_api::messageVideo::ID: {
        auto &caption = static_cast<const td_api::messageVideo &>(*message.content_).caption_;
        return caption == nullptr ? string() : caption->text_;
      }
      default:
        return string();
    }
  }

  void on_message(Instance &inst, const td_api::message &message) {
    if (message.is_outgoing_) {
      return;  // own messages, as the Bot API doesn't send them as updates either
    }
    inst.t_last_update = now();
    auto t = message_text(message);
    string kind = "msg";
    int64 n = -1;
    if (t.size() > 1 && t[0] == '#' && message.chat_id_ == cfg.chat_id) {
      kind = "post";
      n = std::atoll(t.c_str() + 1);
    } else if (t.size() > 1 && t[0] == 'm' && message.chat_id_ > 0 && std::isdigit(static_cast<unsigned char>(t[1]))) {
      kind = "dm";
      n = std::atoll(t.c_str() + 1);
    }
    Ev("upd")
        .str("inst", inst.name)
        .str("kind", kind)
        .str("box", box(message.chat_id_))
        .num("chat", message.chat_id_)
        .num("mid", message.id_ >> 20)
        .num(kind == "dm" ? "k" : "n", n)
        .num("date", message.date_)
        .str("text", t.substr(0, 64))
        .emit();
    if (kind == "dm") {
      say("%s: private message %s", inst.name.c_str(), t.c_str());
    }
  }

  void on_send_result(Instance &inst, int64 old_message_id, int64 server_id, const string &error) {
    auto it = inst.pending_sends.find(old_message_id);
    if (it == inst.pending_sends.end()) {
      return;
    }
    auto send = it->second;
    inst.pending_sends.erase(it);
    auto lat = now() - send.t_enqueue;
    if (send.kind == "inflight") {
      Ev("inflight_done")
          .num("k", send.k)
          .str("inst", inst.name)
          .num("ok", error.empty())
          .str("err", error)
          .num("mid", server_id)
          .dbl("dur", lat)
          .num("after_retire", inst.retired)
          .emit();
      say("%s: in-flight v%" PRId64 " %s after %.1f s%s", inst.name.c_str(), send.k, error.empty() ? "sent" : "FAILED",
          lat, inst.retired ? " (in the retired instance)" : "");
    } else {
      Ev("req")
          .str("inst", inst.name)
          .str("kind", send.kind)
          .dbl("te", send.t_enqueue)
          .dbl("lat", lat)
          .num("ok", error.empty())
          .str("err", error)
          .num("held", send.held)
          .emit();
    }
    check_error_text(error);
  }

  void check_error_text(const string &error) {
    if (error.find("AUTH_KEY") != string::npos || error.find("SESSION_REVOKED") != string::npos) {
      abort_run("request failed with " + error);
    }
  }

  void on_closed(Instance &inst) {
    if (!inst.retired) {
      return;
    }
    auto after = now() - inst.t_retired;
    Ev("retired_closed")
        .str("inst", inst.name)
        .dbl("after", after)
        .num("timeout", now() >= inst.drain_deadline)
        .num("pending", static_cast<int64>(inst.pending_sends.size()))
        .emit();
    say("%s: retired instance closed %.3f s after the cut", inst.name.c_str(), after);
    if (active_ != nullptr && active_->successor && !active_->closed) {
      auto &b = *active_;
      td_.send(b.client, option("xkeep_temp_auth_keys", -1),
               [name = b.name](Object r) { Ev("keep_cleared").str("inst", name).num("ok", is_ok(r)).emit(); });
    }
    draining_ = nullptr;
  }

  // ---------------------------------------------------------------- requests of the bot
  // a request of the bot goes to the active instance; during a cut it is held, like ClientManager holds queries
  void route(const string &kind, const string &marker, std::function<Function()> make) {
    if (holding_ || active_ == nullptr) {
      held_.push_back({kind, marker, std::move(make), now()});
      return;
    }
    send_request(*active_, kind, make(), now(), false);
  }

  void send_request(Instance &inst, const string &kind, Function f, double t_enqueue, bool held) {
    bool is_send = f->get_id() == td_api::sendMessage::ID;
    inst.pending_requests++;
    td_.send(inst.client, std::move(f), [this, &inst, kind, t_enqueue, held, is_send](Object r) {
      inst.pending_requests--;
      if (is_send && is_ok(r) && r->get_id() == td_api::message::ID) {
        inst.pending_sends[static_cast<td_api::message &>(*r).id_] = {kind, 0, t_enqueue, held};
        return;  // completed by updateMessageSendSucceeded or updateMessageSendFailed
      }
      auto error = error_text(r);
      Ev("req")
          .str("inst", inst.name)
          .str("kind", kind)
          .dbl("te", t_enqueue)
          .dbl("lat", now() - t_enqueue)
          .num("ok", error.empty())
          .str("err", error)
          .num("held", held)
          .emit();
      check_error_text(error);
    });
  }

  void flush_held() {
    auto held = std::move(held_);
    held_.clear();
    for (auto &request : held) {
      send_request(*active_, request.kind, request.make(), request.t_enqueue, true);
    }
  }

  int64 load_target() const {
    return cfg.user_id != 0 ? cfg.user_id : cfg.chat_id;
  }

  // ---------------------------------------------------------------- periodic work
  void tick() {
    drain_td_log();
    auto t = now();
    if (load_interval_ > 0 && t >= next_load_) {
      next_load_ = t + load_interval_;
      auto chat = load_target();
      if (load_kind_ == "local") {  // dryrun: a request answered by TDLib itself, which still goes through routing
        route("local", string(), [] { return td_api::make_object<td_api::testSquareInt>(3); });
      } else {
        route("action", string(), [chat] {
          return td_api::make_object<td_api::sendChatAction>(chat, nullptr, string(),
                                                             td_api::make_object<td_api::chatActionTyping>());
        });
      }
    }
    if (load_send_interval_ > 0 && t >= next_load_send_) {
      next_load_send_ = t + load_send_interval_;
      auto chat = load_target();
      auto seq = ++load_seq_;
      route("send", string(), [chat, seq] {
        return td_api::make_object<td_api::sendMessage>(
            chat, nullptr, nullptr, nullptr, nullptr,
            td_api::make_object<td_api::inputMessageText>(text(PSTRING() << "load " << seq), nullptr, false));
      });
    }
    if (draining_ != nullptr && !draining_->closing) {
      auto &a = *draining_;
      bool idle = a.pending_sends.empty() && a.pending_requests == 0 && t >= a.t_retired + min_drain_;
      if (idle || t >= a.drain_deadline) {
        say("%s: closing the retired instance (%s)", a.name.c_str(), idle ? "idle" : "drain timeout");
        a.closing = true;
        td_.send(a.client, td_api::make_object<td_api::close>());
      }
    }
    for (auto it = timers_.begin(); it != timers_.end() && it->first <= t;) {
      auto f = std::move(it->second);
      it = timers_.erase(it);
      f();
    }
  }

  void drain_td_log() {
    std::deque<TdLogLine> lines;
    {
      std::lock_guard<std::mutex> guard(g_td_log_mutex);
      lines.swap(g_td_log);
    }
    for (auto &line : lines) {
      td_log_by_client_[line.client].push_back(line.text);
      auto level = classify_td_log(line.text);
      if (level.empty()) {
        continue;
      }
      auto it = by_client_.find(line.client);
      string name = it == by_client_.end() ? string() : it->second->name;
      auto tab = line.text.find('\t');
      Ev("td_log", line.t)
          .str("inst", name)
          .str("level", level)
          .str("text", tab == string::npos ? line.text : line.text.substr(tab + 1))
          .emit();
      if (level == "abort" && !aborting_) {
        abort_run("TDLib: " + line.text);
      }
      if (level == "fail") {
        say("TDLib warning in %s: %s", name.c_str(), line.text.c_str());
      }
    }
  }

  void at(double t, std::function<void()> f) {
    timers_.emplace(t, std::move(f));
  }

  // ---------------------------------------------------------------- the cut
  // A: network off, a quiet period, retirement (TDLib saves the delayed PTS and QTS and stops saving them; updates
  // delivered after the answer are after the cut), binlog barrier, size-checked copy, pointer (the commit), network on;
  // then B on the copy. Every step before the pointer write may cancel; nothing after it does.
  bool hot_handover(int64 k, const std::function<void(Instance &)> &before_successor = nullptr) {
    auto &a = *active_;
    auto t0 = now();
    auto deadline = t0 + cfg.num("cut-timeout", 2.0);  // RESTART_HOT_CUT_TIMEOUT of the design
    say("handover %" PRId64 ": %s", k, a.name.c_str());
    Ev("handover_start").num("k", k).str("from", a.name).emit();
    holding_ = true;
    bool retired = false;
    auto cancel = [&](const string &reason) {
      say("handover %" PRId64 " cancelled: %s", k, reason.c_str());
      Ev("handover_cancel").num("k", k).str("reason", reason).emit();
      if (retired) {  // a cancelled retirement: TDLib saves its state again
        td_.send(a.client, option("xinvoke_without_updates", -1));
        td_.send(a.client, option("xkeep_temp_auth_keys", -1));
      }
      td_.send(a.client, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeOther>()));
      holding_ = false;
      flush_held();
      return false;
    };
    auto left = [&] {
      return std::max(0.05, deadline - now());
    };
    auto r = call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeNone>()),
                  left());
    if (!is_ok(r)) {
      return cancel("setNetworkType(None): " + error_text(r));
    }
    auto t_off = now();
    // RESTART_HOT_OFFLINE_DELAY: 2 * MAX_PTS_SAVE_DELAY after the network-off answer and after the last update
    if (!pump_until([&] { return now() >= t_off + 0.1 && now() >= a.t_last_update + 0.1; }, left())) {
      return cancel("no quiet period before the cut deadline");
    }
    auto t_quiet = now();
    auto r1 = call(a, option("xkeep_temp_auth_keys", 1), left());
    auto r2 = call(a, option("xinvoke_without_updates", 1), left());
    retired = true;
    auto t_boundary = now();
    if (!is_ok(r1) || !is_ok(r2)) {
      return cancel("retirement options: " + error_text(r1) + " " + error_text(r2));
    }
    auto new_slot = 1 - a.slot;
    td::Result<size_t> r_size = td::Status::Error("not copied");
    double t_barrier = 0;
    for (int attempt = 0; attempt < 2 && r_size.is_error(); attempt++) {
      r = call(a, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()), left());
      if (!is_ok(r)) {
        return cancel("setDatabaseEncryptionKey: " + error_text(r));
      }
      t_barrier = now();
      r_size = copy_database(a.slot, new_slot, false);
    }
    if (r_size.is_error()) {
      return cancel("copy: " + r_size.error().message().str());
    }
    auto t_copy = now();
    if (now() >= deadline) {
      return cancel("the cut deadline expired");
    }
    auto r_pointer = write_file_synced(pointer_path(), td::to_string(new_slot));
    if (r_pointer.is_error()) {
      return cancel("pointer: " + r_pointer.message().str());
    }
    // the commit: the pointer refers to the copy; the handover can't be cancelled anymore
    a.retired = true;
    a.t_retired = t_boundary;
    a.drain_deadline = now() + drain_timeout_;
    td_.send(a.client, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeOther>()));
    if (before_successor) {
      before_successor(a);
    }
    auto successor_delay = cfg.num("successor-delay", 0);
    if (successor_delay > 0) {  // the catch-up of B starts later; the retired A already works
      pump(successor_delay);
    }
    auto &b = create_instance(next_name(), new_slot, Options::Successor);
    active_ = &b;
    draining_ = &a;
    holding_ = false;
    flush_held();
    auto t_switch = now();
    Ev("handover_switched")
        .num("k", k)
        .str("from", a.name)
        .str("to", b.name)
        .dbl("t_retired", a.t_retired)
        .dbl("cut", t_switch - t0)
        .dbl("net_off", t_off - t0)
        .dbl("quiet", t_quiet - t_off)
        .dbl("barrier", t_barrier - t_boundary)
        .dbl("copy", t_copy - t_barrier)
        .num("size", static_cast<int64>(r_size.ok()))
        .num("options_ok", 1)
        .num("delayed", successor_delay > 0)
        .emit();
    say("handover %" PRId64 ": %s -> %s, cut %.3f s (network off %.3f, quiet %.3f, retirement %.3f, barrier %.3f, copy "
        "%.3f, %zu bytes)",
        k, a.name.c_str(), b.name.c_str(), t_switch - t0, t_off - t0, t_quiet - t_off, t_boundary - t_quiet,
        t_barrier - t_boundary, t_copy - t_barrier, r_size.ok());
    return true;
  }

  string next_name() {
    return PSTRING() << "T" << ++instance_counter_;
  }

  // ---------------------------------------------------------------- modes
  int run_stage0();
  int run_overlap(bool subscribe);
  int run_handover();
  int run_dryrun();

  [[noreturn]] void finish(int code);

 private:
  Tdlib td_;
  vector<td::unique_ptr<Instance>> instances_;
  std::map<int, Instance *> by_client_;
  std::map<int, vector<string>> td_log_by_client_;
  std::multimap<double, std::function<void()>> timers_;
  Instance *active_ = nullptr;
  Instance *draining_ = nullptr;
  bool holding_ = false;
  bool aborting_ = false;
  bool keep_all_ = false;  // overlap experiments: both instances keep the other's temporary keys
  std::deque<HeldRequest> held_;
  double load_interval_ = 0;
  double load_send_interval_ = 0;
  double next_load_ = 0;
  double next_load_send_ = 0;
  int64 load_seq_ = 0;
  double drain_timeout_ = 300;
  double min_drain_ = 2;
  int instance_counter_ = 0;
  td::unique_ptr<fake_dc::FakeDc> pending_dc_;  // dryrun only
  string load_kind_ = "action";

 public:
  Poster poster_;
  Observer observer_;
  bool poster_started_ = false;
  bool observer_started_ = false;
};

Harness *g_harness = nullptr;

// ------------------------------------------------------------------------------------------------ analysis
struct E {
  double t = 0;
  string ev, inst, kind, box, text, err, from, to, name, state, mode, reason, level, field, options, what;
  int64 n = -1, k = -1, mid = 0, chat = 0, code = 0, slot = -1, size = 0, qid = 0, edit = 0;
  int64 ok = 0, held = 0, burst = 0, timeout = 0, successor = 0, after_retire = 0, options_ok = 0, delayed = 0;
  int64 session_count = -1, main_sessions = -1, temp_main_sessions = -1, session_count_warnings = -1;
  double lat = -1, te = 0, ts = 0, cut = -1, t_retired = 0, dur = -1, after = -1, net_off = -1, quiet = -1,
         barrier = -1, copy = -1;
};

E parse_event(const string &line) {
  static const std::map<string, string E::*> strings{
      {"ev", &E::ev},       {"inst", &E::inst},   {"kind", &E::kind},       {"box", &E::box},
      {"text", &E::text},   {"err", &E::err},     {"from", &E::from},       {"to", &E::to},
      {"name", &E::name},   {"state", &E::state}, {"mode", &E::mode},       {"reason", &E::reason},
      {"level", &E::level}, {"field", &E::field}, {"options", &E::options}, {"what", &E::what}};
  static const std::map<string, int64 E::*> ints{{"n", &E::n},
                                                 {"k", &E::k},
                                                 {"mid", &E::mid},
                                                 {"chat", &E::chat},
                                                 {"code", &E::code},
                                                 {"slot", &E::slot},
                                                 {"size", &E::size},
                                                 {"qid", &E::qid},
                                                 {"edit", &E::edit},
                                                 {"ok", &E::ok},
                                                 {"held", &E::held},
                                                 {"burst", &E::burst},
                                                 {"timeout", &E::timeout},
                                                 {"successor", &E::successor},
                                                 {"after_retire", &E::after_retire},
                                                 {"options_ok", &E::options_ok},
                                                 {"delayed", &E::delayed},
                                                 {"session_count", &E::session_count},
                                                 {"main_sessions", &E::main_sessions},
                                                 {"temp_main_sessions", &E::temp_main_sessions},
                                                 {"session_count_warnings", &E::session_count_warnings}};
  static const std::map<string, double E::*> doubles{
      {"t", &E::t},         {"lat", &E::lat},         {"te", &E::te},
      {"ts", &E::ts},       {"cut", &E::cut},         {"t_retired", &E::t_retired},
      {"dur", &E::dur},     {"after", &E::after},     {"net_off", &E::net_off},
      {"quiet", &E::quiet}, {"barrier", &E::barrier}, {"copy", &E::copy}};
  E e;
  string copy = line;
  auto r = td::json_decode(copy);
  if (r.is_error() || r.ok().type() != td::JsonValue::Type::Object) {
    return e;
  }
  r.ok().get_object().foreach([&](td::Slice key, const td::JsonValue &v) {
    auto name = key.str();
    auto is_number = v.type() == td::JsonValue::Type::Number;
    auto s_it = strings.find(name);
    auto i_it = ints.find(name);
    auto d_it = doubles.find(name);
    if (s_it != strings.end() && v.type() == td::JsonValue::Type::String) {
      e.*(s_it->second) = v.get_string().str();
    } else if (i_it != ints.end() && is_number) {
      e.*(i_it->second) = static_cast<int64>(std::atoll(v.get_number().str().c_str()));
    } else if (d_it != doubles.end() && is_number) {
      e.*(d_it->second) = std::atof(v.get_number().str().c_str());
    }
  });
  return e;
}

double percentile(vector<double> v, double p) {
  if (v.empty()) {
    return 0;
  }
  std::sort(v.begin(), v.end());
  auto index = static_cast<size_t>(std::ceil(p * static_cast<double>(v.size()))) - 1;
  return v[std::min(index, v.size() - 1)];
}

struct Report {
  vector<string> lines;
  vector<std::pair<string, bool>> criteria;
  bool aborted = false;

  void add(const string &line) {
    lines.push_back(line);
  }
  void criterion(const string &text, bool ok) {
    criteria.emplace_back(text, ok);
  }
  bool passed() const {
    if (aborted) {
      return false;
    }
    for (auto &c : criteria) {
      if (!c.second) {
        return false;
      }
    }
    return true;
  }
  string to_string() const {
    string r;
    for (auto &line : lines) {
      r += line + "\n";
    }
    r += "criteria:\n";
    for (auto &c : criteria) {
      r += string("  ") + (c.second ? "PASS  " : "FAIL  ") + c.first + "\n";
    }
    r += aborted ? "RESULT: ABORTED\n" : passed() ? "RESULT: PASS\n" : "RESULT: FAIL\n";
    return r;
  }
};

struct InstInfo {
  double t_create = 0, t_ready = 0, t_retired = 0, t_closed = 0, t_connected = 0;
  string predecessor;
};

// what the Bot API would deliver: the gate of the retired instance and the dedup set of channel updates
struct Delivery {
  string key;  // "post:<n>", "dm:<k>", "cb:<qid>", "msg:<chat>:<mid>", "edit:<chat>:<mid>:<edit>"
  string inst;
  double t;
  bool delivered;  // false: dropped by the gate or skipped by the dedup set
  string reason;
};

vector<Delivery> apply_gate(const vector<E> &updates, const std::map<string, InstInfo> &insts,
                            const vector<E> &switches) {
  vector<Delivery> result;
  std::set<string> overlap_keys;  // the dedup set: channel updates delivered after a cut
  size_t switch_index = 0;
  for (auto &u : updates) {
    while (switch_index < switches.size() && switches[switch_index].t_retired <= u.t) {
      overlap_keys.clear();  // a new handover resets the set
      switch_index++;
    }
    string key;
    if (u.kind == "post") {
      key = "post:" + td::to_string(u.n);
    } else if (u.kind == "dm") {
      key = "dm:" + td::to_string(u.k);
    } else if (u.kind == "cb") {
      key = "cb:" + td::to_string(u.qid);
    } else if (u.kind == "edit") {
      key = PSTRING() << "edit:" << u.chat << ':' << u.mid << ':' << u.edit;
    } else if (u.kind == "member") {
      key = PSTRING() << "member:" << u.chat << ':' << u.edit << ':' << u.text;
    } else {
      key = PSTRING() << "msg:" << u.chat << ':' << u.mid;
    }
    auto it = insts.find(u.inst);
    bool retired = it != insts.end() && it->second.t_retired != 0 && u.t >= it->second.t_retired;
    bool overlap = retired;
    if (!retired && it != insts.end() && !it->second.predecessor.empty()) {
      overlap = true;  // a successor checks the dedup set until the next handover
    }
    Delivery d{key, u.inst, u.t, true, string()};
    if (retired && (u.box == "common" || u.box == "qts")) {
      d.delivered = false;
      d.reason = "gate";  // the successor gets it by getDifference
    } else if (overlap && u.box == "channel") {
      if (overlap_keys.count(key)) {
        d.delivered = false;
        d.reason = "dedup";
      } else {
        overlap_keys.insert(key);
      }
    }
    result.push_back(d);
  }
  return result;
}

Report analyze(const vector<string> &lines) {
  Report report;
  vector<E> events;
  for (auto &line : lines) {
    auto e = parse_event(line);
    if (!e.ev.empty()) {
      events.push_back(std::move(e));
    }
  }
  std::stable_sort(events.begin(), events.end(), [](const E &a, const E &b) { return a.t < b.t; });
  string mode;
  double t_begin = events.empty() ? 0 : events.front().t;
  double t_end = events.empty() ? 0 : events.back().t;
  std::map<string, InstInfo> insts;
  vector<E> updates, switches, starts, cancels, reqs, inflight_done, inflight_start, closes, guards, phases, prompts;
  std::map<int64, E> posts_sent;
  vector<E> td_logs, p_obs, option_results;
  for (auto &e : events) {
    if (e.ev == "run") {
      mode = e.mode;
    } else if (e.ev == "abort") {
      report.aborted = true;
      report.add("ABORT: " + e.reason);
    } else if (e.ev == "inst_create") {
      insts[e.inst].t_create = e.t;
    } else if (e.ev == "auth_state" && e.state == "ready") {
      insts[e.inst].t_ready = e.t;
    } else if (e.ev == "auth_state" && e.state == "closed") {
      insts[e.inst].t_closed = e.t;
    } else if (e.ev == "conn_state" && e.state == "ready" && insts[e.inst].t_connected == 0) {
      insts[e.inst].t_connected = e.t;
    } else if (e.ev == "upd") {
      updates.push_back(e);
    } else if (e.ev == "handover_start") {
      starts.push_back(e);
    } else if (e.ev == "handover_switched") {
      switches.push_back(e);
      insts[e.from].t_retired = e.t_retired;
      insts[e.to].predecessor = e.from;
    } else if (e.ev == "handover_cancel") {
      cancels.push_back(e);
    } else if (e.ev == "p_send") {
      posts_sent[e.n] = e;
    } else if (e.ev == "req") {
      reqs.push_back(e);
    } else if (e.ev == "inflight_start") {
      inflight_start.push_back(e);
    } else if (e.ev == "inflight_done") {
      inflight_done.push_back(e);
    } else if (e.ev == "retired_closed") {
      closes.push_back(e);
    } else if (e.ev == "td_log") {
      td_logs.push_back(e);
    } else if (e.ev == "p_obs") {
      p_obs.push_back(e);
    } else if (e.ev == "guard") {
      guards.push_back(e);
    } else if (e.ev == "limit_ignored") {
      report.add(PSTRING() << "WARNING: " << e.inst << " ran although the server allows " << e.session_count
                           << " main session(s) (--ignore-session-limit=1)");
    } else if (e.ev == "phase") {
      phases.push_back(e);
    } else if (e.ev == "prompt") {
      prompts.push_back(e);
    } else if (e.ev == "inst_option") {
      option_results.push_back(e);
    }
  }
  report.add(PSTRING() << "mode: " << mode << ", duration " << static_cast<int>(t_end - t_begin) << " s, "
                       << events.size() << " events");

  size_t log_fail = 0;
  size_t log_abort = 0;
  for (auto &l : td_logs) {
    if (l.level == "fail" || l.level == "abort") {
      (l.level == "fail" ? log_fail : log_abort)++;
      if (log_fail + log_abort <= 5) {
        report.add("  TDLib " + l.level + " line in " + l.inst + ": " + l.text.substr(0, 200));
      }
    }
  }
  if (mode == "stage0") {
    int64 n = -1;
    for (auto &g : guards) {
      n = g.session_count;
      report.add(PSTRING() << "session_count (tmp_sessions of the server) = " << g.session_count << ", main sessions = "
                           << g.main_sessions << ", with temporary keys = " << g.temp_main_sessions
                           << ", [session_count:N] warnings = " << g.session_count_warnings);
    }
    size_t posts = 0;
    for (auto &u : updates) {
      posts += u.kind == "post";
    }
    report.add(PSTRING() << "posts sent by the poster: " << posts_sent.size() << ", received: " << posts);
    report.criterion("no AUTH_KEY_*, logout or session error", log_fail + log_abort == 0);
    bool ignored = n < 2 && cfg.num("ignore-session-limit", 0) > 0;
    report.criterion(PSTRING() << "G0: the server allows at least 2 main sessions (session_count = " << n << ")"
                               << (ignored ? ", ignored by --ignore-session-limit=1" : ""),
                     n >= 2 || ignored);
    if (!posts_sent.empty()) {
      report.criterion("the bot under test receives the poster's channel posts", posts > 0);
    }
    return report;
  }

  if (mode == "overlap" || mode == "subscribe") {
    report.criterion("no AUTH_KEY_*, logout or session error during the overlap", log_fail + log_abort == 0);
    bool lost_auth = false;
    for (auto &e : events) {
      lost_auth |= e.ev == "auth_state" && (e.state == "loggingOut" || e.state == "closing") && e.t < t_end - 30;
    }
    std::map<string, std::pair<double, double>> phase_ranges;
    for (size_t i = 0; i < phases.size(); i++) {
      phase_ranges[phases[i].name] = {phases[i].t, i + 1 < phases.size() ? phases[i + 1].t : t_end};
    }
    if (phase_ranges.empty()) {
      phase_ranges["overlap"] = {t_begin, t_end};
    }
    size_t total_lost = 0;
    for (auto &phase : phases.empty() ? vector<E>{E()} : phases) {
      auto range = phases.empty() ? std::make_pair(t_begin, t_end) : phase_ranges[phase.name];
      if (phase.name == "end") {
        continue;
      }
      std::map<string, size_t> first_by;
      std::map<string, size_t> push_by;  // received within 0.3 s of the first receipt: a push, not a gap fill
      vector<double> second_delays;
      size_t lost = 0;
      size_t sent = 0;
      for (auto &it : posts_sent) {
        auto &p = it.second;
        if (p.ts < range.first || p.ts >= range.second || p.code != 200) {
          continue;
        }
        sent++;
        vector<std::pair<string, double>> receipts;
        for (auto &u : updates) {
          if (u.kind == "post" && u.n == it.first) {
            receipts.emplace_back(u.inst, u.t);
          }
        }
        if (receipts.empty()) {
          if (p.ts < t_end - 30) {
            lost++;
          }
          continue;
        }
        std::sort(
            receipts.begin(), receipts.end(),
            [](const std::pair<string, double> &a, const std::pair<string, double> &b) { return a.second < b.second; });
        first_by[receipts[0].first]++;
        std::set<string> pushed;
        for (auto &r : receipts) {
          if (r.second <= receipts[0].second + 0.3) {
            pushed.insert(r.first);
          }
        }
        for (auto &name : pushed) {
          push_by[name]++;
        }
        if (receipts.size() > 1) {
          second_delays.push_back(receipts[1].second - receipts[0].second);
        }
      }
      total_lost += lost;
      string first_text;
      for (auto &f : first_by) {
        first_text += PSTRING() << ' ' << f.first << '=' << f.second;
      }
      string push_text;
      for (auto &f : push_by) {
        push_text += PSTRING() << ' ' << f.first << '=' << f.second;
      }
      std::map<string, size_t> cb_by;
      for (auto &u : updates) {
        if (u.kind == "cb" && u.t >= range.first && u.t < range.second) {
          cb_by[u.inst]++;
        }
      }
      string cb_text;
      for (auto &f : cb_by) {
        cb_text += PSTRING() << ' ' << f.first << '=' << f.second;
      }
      report.add(PSTRING() << "phase " << (phase.name.empty() ? "overlap" : phase.name) << ": posts " << sent
                           << ", lost " << lost << "; first received by:" << first_text << "; pushed to:" << push_text
                           << "; second receipt after p50 " << percentile(second_delays, 0.5) << " s, max "
                           << percentile(second_delays, 1.0)
                           << " s; buttons by:" << (cb_text.empty() ? " none" : cb_text));
      if (phase.name == "a-wrapped" && sent >= 5) {
        auto a_push = push_by.count("A") ? push_by["A"] : 0;
        report.add(a_push == 0 ? "  E4: after invokeWithoutUpdates and a reconnection A receives no pushes: "
                                 "the subscription is per connection"
                               : PSTRING() << "  E4: A still receives " << a_push << " of " << sent
                                           << " posts by push: the subscription is per session (latency fallback)");
      }
      if (phase.name == "a-offline") {
        report.add("  E4c: see which instance received the posts sent while A was offline, and when");
      }
    }
    std::map<string, vector<double>> lat_by;
    size_t req_errors = 0;
    for (auto &r : reqs) {
      lat_by[r.inst].push_back(r.lat);
      req_errors += r.ok == 0;
    }
    for (auto &l : lat_by) {
      report.add(PSTRING() << "requests of " << l.first << ": " << l.second.size() << ", latency p50 "
                           << percentile(l.second, 0.5) << " s, p99 " << percentile(l.second, 0.99) << " s");
    }
    report.criterion("both instances stayed authorized", !lost_auth && !report.aborted);
    report.criterion(PSTRING() << "every post was received by at least one instance (lost: " << total_lost << ")",
                     total_lost == 0);
    report.criterion(PSTRING() << "no request failed (" << req_errors << ")", req_errors == 0);
    return report;
  }

  if (mode == "handover" || mode == "dryrun") {
    auto deliveries = apply_gate(updates, insts, switches);
    std::map<string, vector<const Delivery *>> by_key;
    size_t gated = 0;
    size_t deduped = 0;
    for (auto &d : deliveries) {
      by_key[d.key].push_back(&d);
      gated += d.reason == "gate";
      deduped += d.reason == "dedup";
    }
    // posts
    size_t lost = 0;
    size_t dups = 0;
    size_t sent_ok = 0;
    size_t inversions = 0;
    vector<double> baseline_lat;
    vector<double> window_lat;
    vector<double> trigger_times;
    for (auto &s : starts) {
      trigger_times.push_back(s.t);
    }
    auto near_trigger = [&](double t, double before, double after) {
      for (auto tt : trigger_times) {
        if (t >= tt - before && t <= tt + after) {
          return true;
        }
      }
      return false;
    };
    vector<std::pair<double, int64>> delivery_order;
    for (auto &it : posts_sent) {
      auto &p = it.second;
      if (p.code != 200) {
        continue;
      }
      sent_ok++;
      auto key = "post:" + td::to_string(it.first);
      size_t delivered = 0;
      double first = 0;
      for (auto *d : by_key[key]) {
        if (d->delivered) {
          if (delivered == 0) {
            first = d->t;
          }
          delivered++;
        }
      }
      if (delivered == 0) {
        if (p.ts < t_end - 30) {
          lost++;
          if (lost <= 10) {
            report.add(PSTRING() << "  LOST post #" << it.first << " sent at +" << (p.ts - t_begin) << " s");
          }
        }
        continue;
      }
      if (delivered > 1) {
        dups++;
        if (dups <= 10) {
          report.add(PSTRING() << "  DUPLICATE post #" << it.first << " delivered " << delivered << " times");
        }
      }
      delivery_order.emplace_back(first, it.first);
      auto lat = first - p.ts;
      (near_trigger(p.ts, 1.0, 5.0) ? window_lat : baseline_lat).push_back(lat);
    }
    std::sort(delivery_order.begin(), delivery_order.end());
    for (size_t i = 1; i < delivery_order.size(); i++) {
      inversions += delivery_order[i].second < delivery_order[i - 1].second;
    }
    // manual messages and buttons
    std::map<string, size_t> manual;
    for (auto &it : by_key) {
      if (it.first.compare(0, 3, "dm:") == 0 || it.first.compare(0, 3, "cb:") == 0 ||
          it.first.compare(0, 7, "member:") == 0) {
        size_t delivered = 0;
        for (auto *d : it.second) {
          delivered += d->delivered;
        }
        manual[it.first] = delivered;
      }
    }
    size_t manual_bad = 0;
    for (auto &m : manual) {
      manual_bad += m.second != 1;
    }
    std::set<int64> prompted;
    for (auto &p : prompts) {
      prompted.insert(p.k);
    }
    std::set<int64> dm_received;
    std::set<int64> cb_received;
    for (auto &u : updates) {
      if (u.kind == "dm") {
        dm_received.insert(u.k);
      } else if (u.kind == "cb") {
        cb_received.insert(u.k);
      }
    }
    string unconfirmed;
    for (auto k : prompted) {
      if (!dm_received.count(k)) {
        unconfirmed += PSTRING() << " m" << k;
      }
      if (!cb_received.count(k)) {
        unconfirmed += PSTRING() << " b" << k;
      }
    }
    // requests
    size_t req_errors = 0;
    vector<double> req_baseline;
    vector<double> req_window;
    for (auto &r : reqs) {
      if (mode == "dryrun" && r.kind == "inflight-probe") {
        continue;  // never answered by the fake DC; aborted when the retired instance is closed at the deadline
      }
      req_errors += r.ok == 0;
      if (r.ok != 0) {
        (near_trigger(r.te, 1.0, 2.0) ? req_window : req_baseline).push_back(r.lat);
      }
      if (r.ok == 0 && req_errors <= 5) {
        report.add("  request " + r.kind + " in " + r.inst + " failed: " + r.err);
      }
    }
    // in-flight requests
    size_t inflight_bad = 0;
    std::map<int64, const E *> done_by_k;
    for (auto &d : inflight_done) {
      done_by_k[d.k] = &d;
    }
    bool observer = !p_obs.empty();
    for (auto &s : inflight_start) {
      auto it = done_by_k.find(s.k);
      bool ok = it != done_by_k.end() && it->second->ok != 0;
      size_t copies = 0;
      for (auto &o : p_obs) {
        copies += o.field == "channel_post" && o.text == "v" + td::to_string(s.k);
      }
      if (!ok || (observer && copies != 1)) {
        inflight_bad++;
      }
      report.add(PSTRING() << "in-flight v" << s.k << " (" << s.what << ") in " << s.inst << ": "
                           << (it == done_by_k.end() ? string("not completed")
                                                     : (it->second->ok ? "sent" : "FAILED " + it->second->err))
                           << (it != done_by_k.end() ? PSTRING() << " after " << it->second->dur << " s"
                                                                 << (it->second->after_retire ? ", after the cut" : "")
                                                     : string())
                           << (observer ? PSTRING() << ", channel copies seen by the poster: " << copies : string()));
    }
    // handovers
    size_t drain_timeouts = 0;
    for (auto &c : closes) {
      drain_timeouts += c.timeout != 0;
    }
    vector<double> cuts;
    for (auto &s : switches) {
      cuts.push_back(s.cut);
      auto &b = insts[s.to];
      auto &a = insts[s.from];
      report.add(PSTRING() << "handover " << s.k << ": " << s.from << " -> " << s.to << ", cut " << s.cut
                           << " s (network off " << s.net_off << ", quiet " << s.quiet << ", barrier " << s.barrier
                           << ", copy " << s.copy << ", " << s.size << " bytes); " << s.to << " authorized after "
                           << (b.t_ready > 0 ? b.t_ready - b.t_create : -1) << " s, connected after "
                           << (b.t_connected > 0 ? b.t_connected - b.t_create : -1) << " s; " << s.from << " closed "
                           << (a.t_closed > 0 ? a.t_closed - s.t_retired : -1) << " s after the cut");
    }
    report.add(PSTRING() << "posts: sent " << sent_ok << ", lost " << lost << ", duplicates " << dups
                         << ", order inversions " << inversions << "; dropped by the gate " << gated
                         << ", skipped by the dedup set " << deduped);
    report.add(PSTRING() << "post latency: baseline p50 " << percentile(baseline_lat, 0.5) << " p99 "
                         << percentile(baseline_lat, 0.99) << " s; around handovers p50 " << percentile(window_lat, 0.5)
                         << " max " << percentile(window_lat, 1.0) << " s");
    report.add(PSTRING() << "request latency: baseline p50 " << percentile(req_baseline, 0.5) << " p99 "
                         << percentile(req_baseline, 0.99) << " s; around handovers max " << percentile(req_window, 1.0)
                         << " s");
    if (!unconfirmed.empty()) {
      report.add("manual actions not received; if they weren't made, rerun analyze with --unconfirmed-ok:" +
                 unconfirmed);
    }
    double update_pause = percentile(window_lat, 1.0) - percentile(baseline_lat, 0.5);
    double request_pause = percentile(req_window, 1.0) - percentile(req_baseline, 0.5);
    size_t requested = static_cast<size_t>(cfg.num("count", 0));
    // evidence: every handover needs posts and requests around it, otherwise the pause criteria prove nothing
    size_t thin_handovers = 0;
    for (auto &st : switches) {
      size_t posts_near = 0;
      size_t reqs_near = 0;
      for (auto &it : posts_sent) {
        posts_near += it.second.code == 200 && it.second.ts >= st.t_retired - 1.0 && it.second.ts <= st.t_retired + 5.0;
      }
      for (auto &rq : reqs) {
        reqs_near += rq.ok != 0 && rq.te >= st.t_retired - 1.0 && rq.te <= st.t_retired + 2.0;
      }
      if (posts_near < 3 || reqs_near < 10) {
        thin_handovers++;
        report.add(PSTRING() << "  handover " << st.k << " has too little evidence: " << posts_near << " posts, "
                             << reqs_near << " requests around it");
      }
    }
    size_t option_errors = 0;
    for (auto &o : option_results) {
      option_errors += o.ok == 0;
    }
    bool delayed_successor = false;
    for (auto &st : switches) {
      delayed_successor |= st.delayed != 0;
    }
    report.criterion(PSTRING() << "every post exactly once (lost " << lost << ", duplicates " << dups << ")",
                     lost == 0 && dups == 0);
    report.criterion(PSTRING() << "posts in order (inversions " << inversions << ")", inversions == 0);
    report.criterion(PSTRING() << "every manual message and button exactly once (" << manual.size() << " keys, "
                               << manual_bad << " bad)",
                     manual_bad == 0);
    report.criterion(PSTRING() << "every in-flight request completed once (" << inflight_start.size() << ", "
                               << inflight_bad << " bad)",
                     inflight_bad == 0);
    report.criterion(PSTRING() << "no request failed (" << req_errors << ")", req_errors == 0);
    if (delayed_successor) {
      report.add("the successor was started later on purpose: the pause criteria don't apply");
    } else {
      report.criterion(PSTRING() << "update pause <= 1.0 s (" << update_pause << " s above the baseline median)",
                       (mode == "dryrun" || !window_lat.empty()) && update_pause <= 1.0);
      report.criterion(PSTRING() << "request pause <= 1.0 s (" << request_pause << " s above the baseline median)",
                       !req_window.empty() && request_pause <= 1.0);
    }
    if (mode != "dryrun") {
      report.criterion(PSTRING() << "every handover has at least 3 posts and 10 requests around it (" << thin_handovers
                                 << " without)",
                       thin_handovers == 0);
      report.criterion(PSTRING() << "every prompted manual action was received (missing:"
                                 << (unconfirmed.empty() ? string(" none") : unconfirmed) << ")",
                       unconfirmed.empty() || cfg.num("unconfirmed-ok", 0) > 0);
    }
    report.criterion(PSTRING() << "every instance set its x-options (" << option_results.size() << " results, "
                               << option_errors << " errors)",
                     !option_results.empty() && option_errors == 0);
    report.criterion(PSTRING() << "all handovers switched (" << switches.size() << " of "
                               << (requested ? requested : starts.size()) << ", cancelled " << cancels.size()
                               << ", max cut " << percentile(cuts, 1.0) << " s)",
                     mode == "dryrun" ? switches.size() == 3 && cancels.size() == 1
                                      : cancels.empty() && switches.size() == (requested ? requested : starts.size()));
    report.criterion(PSTRING() << "no AUTH_KEY_*, logout, session or catch-up error (" << log_fail + log_abort << ")",
                     log_fail + log_abort == 0);
    report.criterion(PSTRING() << "retired instances closed before the drain timeout (" << closes.size() << " closed, "
                               << drain_timeouts << " at the timeout)",
                     drain_timeouts == 0 || mode == "dryrun");
    return report;
  }
  report.add("unknown mode");
  return report;
}

// ------------------------------------------------------------------------------------------------ modes
void Harness::finish(int code) {
  poster_.stop();
  observer_.stop();
  Ev("end").emit();
  g_events.close();
  auto report = analyze(g_events.lines());
  auto text = report.to_string();
  std::printf("\n%s", text.c_str());
  auto path = cfg.str("summary", string());
  if (!path.empty()) {
    td::write_file(path, text).ignore();
    std::printf("summary: %s\n", path.c_str());
  }
  std::fflush(stdout);
  std::_Exit(code != 0 ? code : report.passed() ? 0 : 1);
}

int Harness::run_stage0() {
  auto &inst = create_instance("S", read_pointer(), Options::Plain, true);
  if (!pump_until([&] { return inst.ready; }, 120)) {
    abort_run("the instance wasn't authorized in 120 s");
  }
  active_ = &inst;
  for (int i = 0; i < 60; i++) {
    inst.session_count = get_option(inst, "session_count");
    if (inst.session_count != "empty" && inst.session_count != "timeout") {
      break;
    }
    pump(1.0);
  }
  pump(5.0);
  drain_td_log();
  size_t warnings = 0, main_sessions = 0, temp_main = 0;
  for (auto &line : td_log_by_client_[inst.client]) {
    warnings += line.find("[session_count:") != string::npos;
    bool generate = line.find("Generate new session_id") != string::npos && line.find("for main DC") != string::npos;
    main_sessions += generate;
    temp_main += generate && line.find("temp") != string::npos;
  }
  auto n = std::atoi(inst.session_count.c_str());
  Ev("guard")
      .str("inst", inst.name)
      .num("session_count", n)
      .num("session_count_warnings", warnings)
      .num("main_sessions", main_sessions)
      .num("temp_main_sessions", temp_main)
      .emit();
  say("stage 0: session_count=%d (use_pfs=%s), main session starts=%zu, with temporary keys=%zu, warnings=%zu", n,
      get_option(inst, "use_pfs").c_str(), main_sessions, temp_main, warnings);
  auto observe = cfg.num("observe", 0);
  if (observe > 0 && !cfg.poster_token.empty() && cfg.chat_id != 0) {
    poster_.start(cfg.num("post-interval", 5));
    poster_started_ = true;
    say("observing posts for %.0f s", observe);
    pump(observe);
    poster_.stop_periodic();
    pump(10);
  }
  close_instance(inst);
  finish(0);
}

int Harness::run_overlap(bool subscribe) {
  keep_all_ = true;
  auto slot = read_pointer();
  auto &a = create_instance("A", slot, Options::Single);
  if (!pump_until([&] { return a.ready; }, 60)) {
    abort_run("A wasn't authorized in 60 s");
  }
  check_guard(a);
  // a consistent copy, as in a cut, but A goes back online and the pointer stays at A
  call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeNone>()), 5);
  pump(0.15);
  call(a, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()), 5);
  auto r_size = copy_database(slot, 1 - slot, false);
  if (r_size.is_error()) {
    abort_run("copy failed: " + r_size.error().message().str());
  }
  call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeOther>()), 5);
  auto &b = create_instance("B", 1 - slot, Options::Successor);
  if (!pump_until([&] { return b.ready; }, 60)) {
    abort_run("B wasn't authorized in 60 s");
  }
  if (!cfg.poster_token.empty() && cfg.chat_id != 0) {
    poster_.start(cfg.num("post-interval", 5));
  }
  // each instance sends its own chat actions, to compare main sessions
  auto chat = load_target();
  auto load_both = [this, &a, &b, chat] {
    for (auto *inst : {&a, &b}) {
      if (!inst->closing) {
        send_request(*inst, "action",
                     td_api::make_object<td_api::sendChatAction>(chat, nullptr, string(),
                                                                 td_api::make_object<td_api::chatActionTyping>()),
                     now(), false);
      }
    }
  };
  // both instances upload documents, so that their file sessions run at the same time
  auto upload_every = cfg.num("upload-every", 0);
  auto upload_mb = static_cast<size_t>(cfg.num("upload-mb", 5));
  double next_upload = now() + upload_every;
  int64 upload_seq = 0;
  auto upload_both = [&] {
    for (auto *inst : {&a, &b}) {
      auto path = PSTRING() << cfg.dir << "/overlap-upload-" << ++upload_seq << ".bin";
      string data(upload_mb << 20, '\0');
      td::Random::secure_bytes(td::MutableSlice(data));
      td::write_file(path, data).ignore();
      send_request(*inst, "upload",
                   td_api::make_object<td_api::sendMessage>(
                       cfg.chat_id, nullptr, nullptr, nullptr, nullptr,
                       td_api::make_object<td_api::inputMessageDocument>(
                           td_api::make_object<td_api::inputDocument>(td_api::make_object<td_api::inputFileLocal>(path),
                                                                      nullptr, true),
                           text(PSTRING() << "u" << upload_seq))),
                   now(), false);
    }
  };
  auto run_phase = [&](const string &name, double duration) {
    Ev("phase").str("name", name).emit();
    say("phase %s for %.0f s", name.c_str(), duration);
    auto end = now() + duration;
    while (now() < end) {
      if (cfg.user_id != 0) {
        load_both();
      }
      if (upload_every > 0 && cfg.chat_id != 0 && now() >= next_upload) {
        next_upload = now() + upload_every;
        upload_both();
      }
      pump(std::min(cfg.num("load-interval", 2), end - now()));
    }
  };
  auto prompt = [&](int64 k, const string &what) {
    if (cfg.user_id == 0) {
      return;
    }
    route("prompt", string(), [k] {
      vector<vector<td_api::object_ptr<td_api::inlineKeyboardButton>>> rows(1);
      rows[0].push_back(td_api::make_object<td_api::inlineKeyboardButton>(
          PSTRING() << 'b' << k, 0, nullptr,
          td_api::make_object<td_api::inlineKeyboardButtonTypeCallback>(PSTRING() << 'b' << k)));
      return td_api::make_object<td_api::sendMessage>(
          cfg.user_id, nullptr, nullptr, nullptr,
          td_api::make_object<td_api::replyMarkupInlineKeyboard>(std::move(rows), false),
          td_api::make_object<td_api::inputMessageText>(text(PSTRING() << "b" << k << ": press it"), nullptr, false));
    });
    Ev("prompt").num("k", k).emit();
    say("NOW: %s", what.c_str());
  };
  active_ = &b;  // the bot's requests (answers to buttons) go to B
  if (!subscribe) {
    run_phase("overlap", cfg.num("duration", 120));
  } else {
    auto phase = cfg.num("phase", 40);
    prompt(1, "press button b1 in the private chat with the bot 3 times during this phase");
    run_phase("both-subscribed", phase);
    call(a, option("xinvoke_without_updates", 1), 5);
    call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeNone>()), 5);
    pump(0.3);
    call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeOther>()), 5);
    prompt(2, "press button b2 3 times during this phase");
    run_phase("a-wrapped", phase);
    call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeNone>()), 5);
    auto offline = cfg.num("offline", 8);
    for (double d : {0.5, 2.0, 4.0}) {
      if (d < offline) {
        poster_.schedule(now() + d);
      }
    }
    prompt(3, "press button b3 now, while A is offline");
    run_phase("a-offline", offline);
    call(a, td_api::make_object<td_api::setNetworkType>(td_api::make_object<td_api::networkTypeOther>()), 5);
    run_phase("a-wrapped-reconnected", 15);
  }
  Ev("phase").str("name", "end").emit();
  poster_.stop_periodic();
  pump(cfg.num("tail", 30));
  close_instance(a);
  close_instance(b);
  for (int64 i = 1; i <= upload_seq; i++) {
    td::unlink(PSTRING() << cfg.dir << "/overlap-upload-" << i << ".bin").ignore();
  }
  finish(0);
}

int Harness::run_handover() {
  drain_timeout_ = cfg.num("drain-timeout", 300);
  min_drain_ = cfg.num("min-drain", 2);
  auto count = static_cast<int64>(cfg.num("count", 10));
  auto interval = cfg.num("interval", 60);
  auto manual_every = static_cast<int64>(cfg.num("manual-every", 5));
  auto inflight = cfg.str("inflight", cfg.inflight_url.empty() ? "upload" : "url");
  auto upload_mb = static_cast<int64>(cfg.num("upload-mb", 20));
  auto &a = create_instance(next_name(), read_pointer(), Options::Single);
  if (!pump_until([&] { return a.ready; }, 60)) {
    abort_run("the first instance wasn't authorized in 60 s");
  }
  check_guard(a);
  active_ = &a;
  if (!cfg.poster_token.empty() && cfg.chat_id != 0) {
    poster_.start(cfg.num("post-interval", 5));
    observer_.start();
  }
  // chat actions go to the user; without a user only messages are sent, into the channel
  load_interval_ = cfg.num("load-interval", cfg.user_id != 0 ? 1 : 0);
  load_send_interval_ = cfg.num("load-send-interval", 10);
  say("baseline for %.0f s", cfg.num("warmup", 20));
  pump(cfg.num("warmup", 20));
  double last_trigger = 0;
  for (int64 k = 1; k <= count; k++) {
    if (!pump_until([&] { return draining_ == nullptr; }, drain_timeout_ + 60)) {
      abort_run("the previous retired instance didn't close");
    }
    pump(1.0);  // let the successor clear xkeep_temp_auth_keys
    auto t_trigger = std::max(now() + 10, last_trigger + interval);
    for (double offset : {-0.2, 0.05, 0.15, 0.4}) {
      poster_.schedule(t_trigger + offset);
    }
    // dense probes from -1 s to +2 s: getMe is answered by TDLib itself (routing and holding), testNetwork needs the
    // connection of the instance (help.getConfig) and is sent at most 4 times per second
    for (int i = -20; i <= 40; i++) {
      at(t_trigger + i * 0.05, [this, i] {
        if (i % 5 == 0) {
          route("probe-net", string(), [] { return td_api::make_object<td_api::testNetwork>(); });
        } else {
          route("probe", string(), [] { return td_api::make_object<td_api::getMe>(); });
        }
      });
    }
    if (manual_every > 0 && k % manual_every == 0 && cfg.user_id != 0) {
      at(t_trigger - 8, [this, k] {
        route("prompt", string(), [k] {
          vector<vector<td_api::object_ptr<td_api::inlineKeyboardButton>>> rows(1);
          rows[0].push_back(td_api::make_object<td_api::inlineKeyboardButton>(
              PSTRING() << 'b' << k, 0, nullptr,
              td_api::make_object<td_api::inlineKeyboardButtonTypeCallback>(PSTRING() << 'b' << k)));
          return td_api::make_object<td_api::sendMessage>(
              cfg.user_id, nullptr, nullptr, nullptr,
              td_api::make_object<td_api::replyMarkupInlineKeyboard>(std::move(rows), false),
              td_api::make_object<td_api::inputMessageText>(
                  text(PSTRING() << "handover " << k << ": when the harness says NOW, send m" << k << ", press b"
                                 << k << ", then block and unblock the bot"),
                  nullptr, false));
        });
      });
      at(t_trigger + 0.3, [k] {
        Ev("prompt").num("k", k).emit();
        say("NOW: send m%" PRId64 " to the bot, press b%" PRId64 ", then block and unblock the bot", k, k);
      });
    }
    if (inflight != "none" && cfg.chat_id != 0) {
      at(t_trigger - cfg.num("inflight-lead", 2), [this, k, inflight, upload_mb] {
        auto &inst = *active_;
        td_api::object_ptr<td_api::InputMessageContent> content;
        if (inflight == "url") {
          auto url = cfg.inflight_url + (cfg.inflight_url.find('?') == string::npos ? "?" : "&") +
                     "k=" + td::to_string(k) + "&r=" + td::to_string(td::Random::secure_uint32());
          content = td_api::make_object<td_api::inputMessageVideo>(
              td_api::make_object<td_api::inputVideo>(td_api::make_object<td_api::inputFileRemote>(url), nullptr,
                                                      nullptr, 0, vector<int32>(), 0, 0, 0, true),
              text(PSTRING() << 'v' << k), false, nullptr, false);
        } else {
          auto path = PSTRING() << cfg.dir << "/upload-" << k << ".bin";
          string data(static_cast<size_t>(upload_mb) << 20, '\0');
          td::Random::secure_bytes(td::MutableSlice(data));
          td::write_file(path, data).ignore();
          content = td_api::make_object<td_api::inputMessageDocument>(
              td_api::make_object<td_api::inputDocument>(td_api::make_object<td_api::inputFileLocal>(path), nullptr,
                                                         true),
              text(PSTRING() << 'v' << k));
        }
        Ev("inflight_start").num("k", k).str("inst", inst.name).str("what", inflight).emit();
        auto t_start = now();
        inst.pending_requests++;
        td_.send(inst.client,
                 td_api::make_object<td_api::sendMessage>(cfg.chat_id, nullptr, nullptr, nullptr, nullptr,
                                                          std::move(content)),
                 [&inst, k, t_start](Object r) {
                   inst.pending_requests--;
                   if (is_ok(r) && r->get_id() == td_api::message::ID) {
                     inst.pending_sends[static_cast<td_api::message &>(*r).id_] = {"inflight", k, t_start, false};
                   } else {
                     Ev("inflight_done")
                         .num("k", k)
                         .str("inst", inst.name)
                         .num("ok", 0)
                         .str("err", error_text(r))
                         .dbl("dur", now() - t_start)
                         .emit();
                   }
                 });
      });
    }
    pump_until([&] { return now() >= t_trigger; }, t_trigger - now() + 1);
    last_trigger = t_trigger;
    hot_handover(k);
  }
  pump_until([&] { return draining_ == nullptr; }, drain_timeout_ + 60);
  load_interval_ = 0;
  load_send_interval_ = 0;
  poster_.stop_periodic();
  say("tail for %.0f s", cfg.num("tail", 40));
  pump(cfg.num("tail", 40));
  close_instance(*active_);
  for (int64 k = 1; k <= count; k++) {
    td::unlink(PSTRING() << cfg.dir << "/upload-" << k << ".bin").ignore();
  }
  finish(0);
}

// offline: real TDLib instances on a fake database, each behind its own fake DC; checks the cut mechanics
int Harness::run_dryrun() {
  // the fake DC never answers, so TDLib closes each connection after a ping timeout of 5 s and then backs off;
  // the instances are handed over faster than that, so that each retired instance reconnects at once
  drain_timeout_ = cfg.num("drain-timeout", 2.5);
  min_drain_ = 0.5;
  for (auto path : {slot_dir(0), slot_dir(1), cfg.dir + "/files"}) {
    td::rmrf(path).ignore();
  }
  td::unlink(pointer_path()).ignore();
  load_kind_ = "local";
  auto make_dc = [] {
    std::map<uint64, std::pair<string, string>> keys;
    for (int dc_id = 1; dc_id <= 5; dc_id++) {
      keys[fake_dc::main_key_id(dc_id)] = {"main", fake_dc::main_key(dc_id)};
    }
    return td::make_unique<fake_dc::FakeDc>(std::move(keys));
  };
  int failures = 0;
  auto expect = [&failures](bool ok, const string &what) {
    failures += !ok;
    say("dryrun: %s  %s", ok ? "PASS" : "FAIL", what.c_str());
    Ev("dry_check").num("ok", ok).str("text", what).emit();
  };

  // 1. the guard on an instance whose server allows 4 main sessions
  {
    auto dc = make_dc();
    fake_dc::create_fake_db(slot_dir(0), 4, {}, dc->start());
    auto &g = create_instance("G", 0, Options::Single);
    expect(pump_until([&] { return g.ready; }, 15), "the instance is authorized from the fake database");
    check_guard(g, true);  // aborts if the instance doesn't run exactly one main session
    expect(std::atoi(g.session_count.c_str()) == 4, "the guard reads session_count = " + g.session_count);
    close_instance(g);
    dc->stop();
  }

  // 2. three handovers of an instance without PFS, so that the fake DC sees its queries
  auto tl = cfg.str("tl", "/usr/local/share/handover/telegram_api.tl");
  auto mtproto_tl = cfg.str("mtproto-tl", "/usr/local/share/handover/mtproto_api.tl");
  if (td::stat(tl).is_error() || td::stat(mtproto_tl).is_error()) {
    say("dryrun needs telegram_api.tl and mtproto_api.tl of TDLib: --tl=<path> --mtproto-tl=<path>");
    finish(2);
  }
  fake_dc::load_tl_names(tl, false);
  fake_dc::load_tl_names(mtproto_tl, true);
  auto dc = make_dc();
  fake_dc::create_fake_db(slot_dir(0), 0, {}, dc->start());
  td::write_file(pointer_path(), "0").ensure();
  auto *a = &create_instance(next_name(), 0, Options::Single);
  a->dry_dc = std::move(dc);
  expect(pump_until([&] { return a->ready; }, 15), "the first instance is authorized");
  check_guard(*a, true);
  active_ = a;
  load_interval_ = 0.2;
  for (int64 k = 1; k <= 3; k++) {
    // a request that is never answered stays in flight in the old instance
    send_request(*active_, "inflight-probe", td_api::make_object<td_api::testNetwork>(), now(), false);
    pump(0.3);
    auto &old = *active_;
    auto ok = hot_handover(k, [&](Instance &retired) {
      // the retired instance sends a new query, which must be wrapped; the successor gets its own fake DC
      td_.send(retired.client, td_api::make_object<td_api::setCommands>(
                                   nullptr, string(), vector<td_api::object_ptr<td_api::botCommand>>()));
      auto next_dc = make_dc();
      auto port = next_dc->start();
      fake_dc::with_pmc(slot_dir(1 - retired.slot),
                        [&](auto &pmc, auto &config) { pmc.set("proxy", fake_dc::serialize_proxy(port)); });
      pending_dc_ = std::move(next_dc);
    });
    expect(ok, PSTRING() << "handover " << k << " switched");
    active_->dry_dc = std::move(pending_dc_);
    auto &b = *active_;
    bool ready = pump_until([&] { return b.ready; }, 5);
    expect(ready && b.t_ready - b.t_create < 1.0,
           PSTRING() << b.name << " is authorized from the copy within " << (b.t_ready - b.t_create) << " s");
    expect(read_pointer() == b.slot, PSTRING() << "the pointer refers to slot " << b.slot);
    expect(get_option(old, "xinvoke_without_updates") == "true" && get_option(old, "xkeep_temp_auth_keys") == "true",
           "the retired instance has both retirement options");
    expect(get_option(b, "xsingle_main_session") == "true" && get_option(b, "xkeep_temp_auth_keys") == "true" &&
               get_option(b, "xinvoke_without_updates") == "empty",
           "the successor has one main session, keeps the other's keys and doesn't wrap");
    expect(pump_until([&] { return old.closed; }, drain_timeout_ + 10),
           PSTRING() << old.name << " is closed at the drain deadline");
    pump(0.3);
    expect(get_option(b, "xkeep_temp_auth_keys") == "empty", "the successor clears xkeep_temp_auth_keys");
    old.dry_dc->stop();
    auto wire = old.dry_dc->messages();
    if (cfg.num("debug", 0) > 0) {
      for (auto &m : wire) {
        say("  wire %s: %+.3f s conn %d %s %s%s wrap=%d", old.name.c_str(), m.time - old.t_retired, m.connection,
            m.key.c_str(), m.is_query ? "query " : "", m.name.c_str(), m.wrap_count);
      }
    }
    size_t after = 0, wrapped_after = 0, before = 0, wrapped_before = 0;
    for (auto &m : wire) {
      if (!m.is_query) {
        continue;
      }
      if (m.time >= old.t_retired) {  // both retirement options were set before t_retired
        after++;
        wrapped_after += m.wrap_count == 1;
      } else if (m.time < old.t_retired - 0.05) {
        before++;
        wrapped_before += m.wrap_count != 0;
      }
    }
    expect(after > 0 && wrapped_after == after,
           PSTRING() << old.name << ": every query after the cut is wrapped (" << wrapped_after << "/" << after << ")");
    expect(wrapped_before == 0, PSTRING() << old.name << ": no query before the cut is wrapped (" << before << ")");
  }
  // 3. a failed pointer write, the last step before the commit, cancels the handover: A stays active, saves its state
  // again and gets the held requests; the pointer is unchanged
  {
    auto &cur = *active_;
    auto pointer_before = read_pointer();
    td::mkpath(pointer_path() + ".tmp/").ensure();  // the temporary file of the pointer can't be created
    auto ok = hot_handover(4);
    td::rmrf(pointer_path() + ".tmp").ignore();
    pump(0.3);
    expect(!ok && active_ == &cur && !cur.retired, "a failed pointer write cancels the handover; A stays active");
    expect(read_pointer() == pointer_before, "the pointer is unchanged");
    expect(get_option(cur, "xinvoke_without_updates") == "empty" && get_option(cur, "xkeep_temp_auth_keys") == "empty",
           "the cancelled retirement is undone in A");
    expect(!holding_ && held_.empty(), "no request is held after the cancellation");
  }
  load_interval_ = 0;
  pump(1.0);
  close_instance(*active_);
  active_->dry_dc->stop();
  size_t successor_wrapped = 0;
  for (auto &m : active_->dry_dc->messages()) {
    successor_wrapped += m.is_query && m.wrap_count != 0;
  }
  expect(successor_wrapped == 0, "the last successor never wrapped a query");
  say("dryrun: %d failed checks", failures);
  Ev("dry_result").num("failures", failures).emit();
  if (failures != 0) {
    finish(1);
  }
  finish(0);
}

// ------------------------------------------------------------------------------------------------ selftest
int run_selftest() {
  int failures = 0;
  auto expect = [&failures](bool ok, const string &what) {
    failures += !ok;
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
  };
  auto ev = [](double t, const char *name) {
    return Ev(name, 1000 + t);
  };
  // a synthetic handover: A1 -> T2 at t=10 (retired at 10.0), A1 closed at 13
  auto base = [&] {
    vector<string> l;
    l.push_back(ev(0, "run").str("mode", "handover").line());
    l.push_back(ev(0, "inst_create").str("inst", "T1").line());
    l.push_back(ev(9.9, "handover_start").num("k", 1).str("from", "T1").line());
    l.push_back(ev(10.1, "handover_switched")
                    .num("k", 1)
                    .str("from", "T1")
                    .str("to", "T2")
                    .dbl("t_retired", 1010.0)
                    .dbl("cut", 0.2)
                    .line());
    l.push_back(ev(13, "retired_closed").str("inst", "T1").dbl("after", 3).num("timeout", 0).line());
    for (int n = 1; n <= 6; n++) {
      l.push_back(ev(n * 5 - 4.5, "p_send").num("n", n).num("code", 200).dbl("ts", 1000 + n * 5 - 4.6).line());
    }
    l.push_back(ev(100, "end").line());
    return l;
  };
  auto post = [&](double t, const char *inst, int n, const char *box = "channel") {
    return ev(t, "upd").str("inst", inst).str("kind", "post").str("box", box).num("n", n).line();
  };
  auto criterion = [](const Report &r, const char *prefix) {
    for (auto &c : r.criteria) {
      if (c.first.compare(0, strlen(prefix), prefix) == 0) {
        return c.second;
      }
    }
    return false;
  };
  std::printf("selftest: analysis\n");
  {
    auto l = base();
    for (int n = 1; n <= 6; n++) {
      l.push_back(post(n * 5 - 4.4, n * 5 - 4.4 < 10 ? "T1" : "T2", n));
    }
    auto r = analyze(l);
    expect(criterion(r, "every post exactly once"), "clean handover: every post exactly once");
    expect(criterion(r, "posts in order"), "clean handover: in order");
  }
  {
    auto l = base();
    for (int n = 1; n <= 6; n++) {
      if (n != 3) {
        l.push_back(post(n * 5 - 4.4, n * 5 - 4.4 < 10 ? "T1" : "T2", n));
      }
    }
    expect(!criterion(analyze(l), "every post exactly once"), "a lost post is detected");
  }
  {
    auto l = base();
    for (int n = 1; n <= 6; n++) {
      l.push_back(post(n * 5 - 4.4, n * 5 - 4.4 < 10 ? "T1" : "T2", n));
    }
    l.push_back(post(10.5, "T2", 2));  // B delivers again a post that A delivered before the cut
    expect(!criterion(analyze(l), "every post exactly once"), "a duplicate of a pre-cut post is detected");
  }
  {
    auto l = base();
    for (int n = 1; n <= 6; n++) {
      l.push_back(post(n * 5 - 4.4, n * 5 - 4.4 < 10 ? "T1" : "T2", n));
    }
    l.push_back(post(11.2, "T1", 3));  // A gets a channel post after the cut that B also delivers: dedup
    auto r = analyze(l);
    expect(criterion(r, "every post exactly once"), "a channel post in both instances after the cut is deduplicated");
  }
  {
    auto l = base();
    l.push_back(ev(10.5, "upd").str("inst", "T1").str("kind", "dm").str("box", "common").num("k", 7).line());
    l.push_back(ev(10.9, "upd").str("inst", "T2").str("kind", "dm").str("box", "common").num("k", 7).line());
    for (int n = 1; n <= 6; n++) {
      l.push_back(post(n * 5 - 4.4, n * 5 - 4.4 < 10 ? "T1" : "T2", n));
    }
    expect(criterion(analyze(l), "every manual message"),
           "a private message in A after the cut is dropped by the gate");
  }
  {
    auto l = base();
    l.push_back(ev(10.5, "upd").str("inst", "T1").str("kind", "dm").str("box", "common").num("k", 8).line());
    expect(!criterion(analyze(l), "every manual message"),
           "a private message only in A after the cut is reported (the successor must get it)");
  }
  {
    auto l = base();
    l.push_back(
        ev(10.5, "upd").str("inst", "T1").str("kind", "cb").str("box", "none").num("k", 5).num("qid", 99).line());
    expect(criterion(analyze(l), "every manual message"), "a button in A after the cut is forwarded once");
  }
  {
    auto l = base();
    l.push_back(ev(10.5, "td_log").str("inst", "T2").str("level", "fail").str("text", "AUTH_KEY_UNREGISTERED").line());
    expect(!criterion(analyze(l), "no AUTH_KEY_"), "an AUTH_KEY_ log line fails the run");
  }
  {
    auto l = base();
    l.push_back(ev(10.5, "req")
                    .str("inst", "T2")
                    .str("kind", "send")
                    .dbl("te", 1010.2)
                    .dbl("lat", 0.3)
                    .num("ok", 0)
                    .str("err", "400 Bad Request")
                    .line());
    expect(!criterion(analyze(l), "no request failed"), "a failed request fails the run");
  }
  {
    auto l = base();
    for (int n = 1; n <= 6; n++) {
      l.push_back(post(n * 5 - 4.4 + (n == 3 ? 2.5 : 0), n * 5 - 4.4 < 10 ? "T1" : "T2", n));
    }
    for (int i = 0; i < 20; i++) {
      l.push_back(ev(30 + i, "req")
                      .str("inst", "T2")
                      .str("kind", "action")
                      .dbl("te", 1030 + i)
                      .dbl("lat", 0.1)
                      .num("ok", 1)
                      .line());
    }
    l.push_back(
        ev(11.5, "req").str("inst", "T2").str("kind", "action").dbl("te", 1009.95).dbl("lat", 1.6).num("ok", 1).line());
    auto r = analyze(l);
    expect(!criterion(r, "update pause"), "an update delayed by 2.5 s around a handover fails the pause criterion");
    expect(!criterion(r, "request pause"), "a request held for 1.6 s fails the pause criterion");
  }
  {
    auto l = base();
    l.push_back(ev(10.5, "upd").str("inst", "T1").str("kind", "member").str("box", "qts").num("chat", 5).num("edit", 1010)
                    .str("text", "x").line());
    l.push_back(ev(10.9, "upd").str("inst", "T2").str("kind", "member").str("box", "qts").num("chat", 5).num("edit", 1010)
                    .str("text", "x").line());
    expect(criterion(analyze(l), "every manual message"),
           "a QTS update in A after the cut is dropped by the gate and delivered by the successor once");
    l.pop_back();
    expect(!criterion(analyze(l), "every manual message"), "a QTS update only in A after the cut is reported as lost");
  }
  {
    auto l = base();
    l.push_back(ev(9.0, "prompt").num("k", 4).line());
    expect(!criterion(analyze(l), "every prompted manual action"), "a prompted message nobody received fails the run");
    cfg.args["unconfirmed-ok"] = "1";
    expect(criterion(analyze(l), "every prompted manual action"), "unless the operator confirms it wasn't made");
    cfg.args.erase("unconfirmed-ok");
  }
  {
    auto l = base();
    expect(!criterion(analyze(l), "every handover has at least"), "a handover without enough posts and requests fails");
    for (int i = 0; i < 12; i++) {
      l.push_back(ev(9.5 + i * 0.1, "req").str("inst", "T2").str("kind", "probe").dbl("te", 1009.5 + i * 0.1)
                      .dbl("lat", 0.01).num("ok", 1).line());
    }
    for (int n = 7; n <= 9; n++) {
      l.push_back(ev(10, "p_send").num("n", n).num("code", 200).dbl("ts", 1010 + (n - 7) * 0.2).line());
      l.push_back(post(10.2 + (n - 7) * 0.2, "T2", n));
    }
    expect(criterion(analyze(l), "every handover has at least"), "with 3 posts and 12 requests around it, it passes");
    expect(!criterion(analyze(l), "every instance set its x-options"), "a run without option results fails");
    l.push_back(ev(1, "inst_option").str("inst", "T1").num("ok", 1).line());
    expect(criterion(analyze(l), "every instance set its x-options"), "with successful option results it passes");
    l.push_back(ev(10.2, "inst_option").str("inst", "T2").num("ok", 0).str("err", "400 x").line());
    expect(!criterion(analyze(l), "every instance set its x-options"), "a failed option fails the run");
  }
  {
    auto l = base();
    l.push_back(ev(10.5, "td_log").str("inst", "T2").str("level", classify_td_log("[ 2][UpdatesManager.cpp:510]\t-----BEGIN "
                "GET DIFFERENCE----- from on updates_differenceTooLong with PTS = 5, QTS = 1")).str("text", "x").line());
    expect(!criterion(analyze(l), "no AUTH_KEY_"), "a getDifference after differenceTooLong fails the run");
    expect(classify_td_log("-----BEGIN GET DIFFERENCE----- from init_state with PTS = 5") == "info",
           "an ordinary getDifference is only logged");
  }
  {
    vector<string> l{ev(0, "run").str("mode", "stage0").line(),
                     ev(5, "guard").str("inst", "S").num("session_count", 1).num("main_sessions", 1).line()};
    expect(!criterion(analyze(l), "G0"), "stage 0 with session_count = 1 is NO-GO");
    l[1] = ev(5, "guard").str("inst", "S").num("session_count", 4).num("main_sessions", 4).line();
    expect(criterion(analyze(l), "G0"), "stage 0 with session_count = 4 is GO");
    l[1] = ev(5, "guard").str("inst", "S").num("session_count", 0).num("main_sessions", 1).line();
    cfg.args["ignore-session-limit"] = "1";
    expect(criterion(analyze(l), "G0"), "stage 0 with session_count = 0 passes G0 only with --ignore-session-limit=1");
    cfg.args.erase("ignore-session-limit");
    expect(!criterion(analyze(l), "G0"), "stage 0 with session_count = 0 is NO-GO without the option");
  }
  std::printf("selftest: database copy and pointer\n");
  {
    cfg.dir = "selftest-data";
    td::rmrf(cfg.dir).ignore();
    td::mkpath(slot_dir(0) + "/").ensure();
    string data(100000, 'x');
    td::Random::secure_bytes(td::MutableSlice(data));
    td::write_file(slot_dir(0) + "/td.binlog", data).ensure();
    expect(read_pointer() == 0, "no pointer means slot 0");
    auto r = copy_database(0, 1, true);
    expect(r.is_ok() && r.ok() == data.size(), "the binlog is copied to slot 1");
    expect(td::read_file_str(slot_dir(1) + "/td.binlog").move_as_ok() == data, "the copy is identical");
    expect(read_pointer() == 1, "the pointer refers to slot 1");
    expect(td::stat(slot_dir(1) + "/td.binlog.tmp").is_error() && td::stat(pointer_path() + ".tmp").is_error(),
           "no temporary files remain");
    td::write_file(slot_dir(1) + "/td.binlog", "changed").ensure();
    r = copy_database(1, 0, true);
    expect(r.is_ok() && td::read_file_str(slot_dir(0) + "/td.binlog").move_as_ok() == "changed" && read_pointer() == 0,
           "the next copy goes back to slot 0 and overwrites it");
    td::rmrf(slot_dir(1)).ensure();
    td::write_file(slot_dir(1), "a file instead of the directory").ensure();
    r = copy_database(0, 1, true);
    expect(r.is_error() && read_pointer() == 0, "a failed copy leaves the pointer unchanged");
    td::unlink(slot_dir(1)).ignore();
    td::rmrf(cfg.dir).ignore();
  }
  std::printf("selftest: %s (%d failed)\n", failures ? "FAILED" : "ALL OK", failures);
  return failures ? 1 : 0;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ main
int main(int argc, char **argv) {
  if (argc < 2) {
    std::printf(
        "Usage: %s stage0|overlap|subscribe|handover|dryrun|selftest|analyze <events.jsonl> [--key=value ...]\n",
        argv[0]);
    return 2;
  }
  cfg.mode = argv[1];
  vector<string> positional;
  for (int i = 2; i < argc; i++) {
    string arg = argv[i];
    if (arg.compare(0, 2, "--") == 0) {
      auto eq = arg.find('=');
      cfg.args[arg.substr(2, eq == string::npos ? string::npos : eq - 2)] =
          eq == string::npos ? "1" : arg.substr(eq + 1);
    } else {
      positional.push_back(arg);
    }
  }
  if (cfg.mode == "selftest") {
    return run_selftest();
  }
  if (cfg.mode == "analyze") {
    if (positional.empty()) {
      std::printf("analyze needs an events file\n");
      return 2;
    }
    auto r = td::read_file_str(positional[0]);
    if (r.is_error()) {
      std::printf("can't read %s\n", positional[0].c_str());
      return 2;
    }
    vector<string> lines = td::full_split(r.ok(), '\n');
    auto report = analyze(lines);
    std::printf("%s", report.to_string().c_str());
    return report.passed() ? 0 : 1;
  }
  cfg.dir = env("HARNESS_DIR").empty() ? cfg.dir : env("HARNESS_DIR");
  cfg.api_id = std::atoi(env("HARNESS_API_ID").c_str());
  cfg.api_hash = env("HARNESS_API_HASH");
  cfg.bot_token = env("HARNESS_BOT_TOKEN");
  cfg.poster_token = env("HARNESS_POSTER_TOKEN");
  cfg.chat_id = std::atoll(env("HARNESS_CHAT_ID").c_str());
  cfg.user_id = std::atoll(env("HARNESS_USER_ID").c_str());
  cfg.inflight_url = env("HARNESS_INFLIGHT_URL");
  cfg.test_dc = env("HARNESS_TEST_DC") == "1";
  if (cfg.mode == "dryrun") {
    cfg.dir = cfg.str("dir", "dryrun-data");
    cfg.api_id = 1;
    cfg.api_hash = "0123456789abcdef0123456789abcdef";
  } else if (cfg.api_id == 0 || cfg.api_hash.empty() || cfg.bot_token.empty()) {
    std::printf("HARNESS_API_ID, HARNESS_API_HASH and HARNESS_BOT_TOKEN must be set\n");
    return 2;
  } else if (cfg.mode != "stage0" && cfg.mode != "overlap" && cfg.mode != "subscribe" && cfg.mode != "handover") {
    std::printf("unknown mode %s\n", cfg.mode.c_str());
    return 2;
  }
  td::mkpath(cfg.dir + "/").ensure();
  auto stamp = PSTRING() << cfg.mode << '-' << static_cast<int64>(now());
  auto events_path = cfg.dir + "/events-" + stamp + ".jsonl";
  if (!cfg.args.count("summary")) {
    cfg.args["summary"] = cfg.dir + "/summary-" + stamp + ".txt";
  }
  g_events.open(events_path);
  say("events: %s", events_path.c_str());
  string args;
  for (auto &a : cfg.args) {
    args += " --" + a.first + "=" + a.second;
  }
  Ev("run").str("mode", cfg.mode).str("args", args).num("chat", cfg.chat_id).num("user", cfg.user_id).emit();

  td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(td_api::make_object<td_api::logStreamFile>(
      cfg.dir + "/tdlib-" + stamp + ".log", static_cast<int64>(1) << 31, false)));
  auto td_verbosity = static_cast<int32>(cfg.num("td-verbosity", 2));
  if (td_verbosity >= 3 && cfg.mode != "dryrun" && cfg.num("allow-verbose-log", 0) == 0) {
    std::printf("--td-verbosity >= 3 writes queries of TDLib into the log; pass --allow-verbose-log=1 to confirm\n");
    return 2;
  }
  td::ClientManager::execute(td_api::make_object<td_api::setLogVerbosityLevel>(td_verbosity));
  // td_requests would log setTdlibParameters with api_hash and checkAuthenticationBotToken with the token at INFO;
  // get_difference logs every getDifference with its source, PTS and QTS, which shows how the successor caught up
  td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("td_requests", 1024));
  td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("get_difference", 2));
  td::ClientManager::set_log_message_callback(2, on_td_log);

  Harness harness;
  g_harness = &harness;
  if (cfg.mode == "stage0") {
    return harness.run_stage0();
  }
  if (cfg.mode == "overlap") {
    return harness.run_overlap(false);
  }
  if (cfg.mode == "subscribe") {
    return harness.run_overlap(true);
  }
  if (cfg.mode == "handover") {
    return harness.run_handover();
  }
  return harness.run_dryrun();
}

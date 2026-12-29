// Offline test of session continuation (td-patch 0008): the next TDLib instance of a bot in the process continues the
// main sessions of a closed instance with their session_id, so that it gets what the server kept for them, through the
// real TDLib code, without network.
//
// The fake DC (fake_dc.h) runs the MTProto session layer of a server (FakeDc::set_session_layer): a server seq_no and
// an outbox of unacknowledged content-related messages per (key_id, session_id), a queue for messages to a session
// without a connection, the re-send of the outbox on a new connection of the session, new_session_created for an
// unknown session, the checks of the client's msg_id and seq_no, and a record of two live connections of one session.
// As in successor_key_test.cpp all instances share one fake DC, which creates keys with a test RSA key, which TDLib
// trusts through the test-only patch handover/0007-test-only-trust-test-rsa-key.patch. It answers pings, acknowledges
// queries, answers help.getConfig (tmp_sessions = 4), getNearestDc, dropTempAuthKeys, bindTempAuthKey and
// bots.setBotCommands, and answers getState and getDifference from a log of new messages with PTS. A message of the log
// in the omit mode (M2) is covered by the PTS of a getDifference, but not returned by it: Telegram's answers of
// getDifference sometimes omit a message, which was already pushed (docs/hot-handover/README.md, the losses "overlap"
// and "unseen").
//
// N = 4 main sessions allowed (the policy "reserve 1": an instance runs 3; a successor starts with 1 and grows to 3
// after its predecessor closed). The database of the first instance has saved bound temporary keys for #0-#3. The
// instances set xcontinue_main_sessions of td-patch 0008 before setTdlibParameters, as the server does.
//
// C0, the model: a raw MTProto client without TDLib checks the session layer itself.
// C1, a hot handover with the option: A runs S_0-S_2 on K_0-K_2; A's msg_ids on S_2 run 20 s ahead of the server's
//   clock (C2); the model of an offline A, which reconnects S_1 and gets what was queued for it; A prepares the key of
//   its successor in a separate session S_s, which A hands over, and a callback query Q4 is queued for S_s; the cut;
//   B starts with one main session, which continues S_s (C4): Q4 is re-sent there during B's first getDifference,
//   which the next instance of a hot handover postpones instead of dropping (td-patch 0005, W7), and Q4b, pushed later,
//   reaches B; A receives a callback query Q0 and a message M0 and goes offline before it acknowledges them (C3); Q2, a
//   callback query Q2s in a container with seq 1, M2 (omitted by getDifference) and M3 are queued for S_2, Q7 and M7 for
//   S_0; after A's close M5 (omitted by getDifference) is queued for S_2, and B's getDifference passes it, before it
//   grows (W5); A
//   closes and hands over S_1 and S_2, but not S_0, because B's session #0 runs (the orphan); B's
//   auth.dropTempAuthKeys keeps K_1 and K_2 before B uses them and drops K_0 (C6); B grows and continues S_1, with the
//   key K_1, which it adopts instead of the key of its copy of the database (C8), and S_2: no new_session_created, no
//   bad_msg, B's first msg_id above A's last one, its seq_no at least A's (C2); Q2, M2 and M3 reach B once, M5, whose
//   PTS is up to the start of B's getDifference, once (td-patch 0005 decides it by its identity, W5), Q2s of the
//   re-sent container with an old seq once (B never received it, so td-patch 0008 processes it, W6), the repeats of
//   Q0 and M0, which A received, are dropped by their msg_id, because the continued session takes over the duplicate
//   checkers of A's session (td-patch 0008, P1); Q7 is lost: in this flow with the key of td-patch 0004, which the
//   server no longer uses with continuation, nothing continues S_0 (R0 tests the release of S_0 at the cut).
// C7, the same without the option: today's behaviour, unchanged by the patch: Q2, M2 and Q4b are lost, B opens new
//   session_ids, and its auth.dropTempAuthKeys doesn't keep K_1 and K_2.
// C5, the server forgot S_1 ("created anew", getDifference) and a strict server refuses S_2 with bad_msg_notification
//   32 (C9: "Give up" after 3 refused messages, then a new session_id that works).
// C9b, a strict server refuses the continued S_2 at once with bad_msg_notification 17: the session fails, and its
//   replacement opens a new session_id (the table gives a session to one Session only).
// C13, the server sends again a 300 KiB answer to a query of the closed Session in the continued session: B
//   acknowledges it and keeps the session, without "Too many dropped packets" and "Give up".
// C14-C17, closed connections don't give a continued session up, but refusals do (closed_connections.h).
// W23, the clock of the table of handed over sessions moves 11 seconds after the release and the close of the old
//   one (the test hook of handover/0090), and another bot runs the code, which dropped sessions of the table after 10
//   seconds before: the sessions are kept by events, so the
//   next instance and its second attempt continue them without a new key (W23b); and the counter of updates, which
//   can't be parsed (level 2), in the line about the session.
// C10, a successor, which grows while the old instance is alive and offline, doesn't continue its sessions, and the old
//   instance reconnects them; C10b, the old instance closes with its network on, and the successor grows as soon as the
//   old one handed over a session; never two live connections on one session in any scenario.
// C11, a session that fails is never handed over: the session preparing the successor's key fails after the bind.
// C12, two bots in one process, closed and started again, continue their own sessions only.
// R0 (report RC2, step 2), the main session #0 of A at the cut: with xfirst_main_session it gets no new queries, and
//   xfirst_main_session_idle comes only after its query in flight was answered (W11); xrelease_first_main_session is
//   answered only after #0 is closed and published (W22, the test-only hold point of
//   handover/0090-test-only-hold-hooks.patch); B's #0 continues it with A's key: no new session_id, no new key; what
//   the server queued for #0 after the release reaches B once, M43, whose PTS A's getDifference passed, too (W2), the
//   repeat of Q41, which A received, doesn't (P1); a resize and a change of use_pfs of A in the overlap never open #0
//   again, and B's #0 is intact (W25).
// R8 (W8), a cancel after the release: A's new #0 continues S_0 and gets what was queued for it; a cancel during the
//   release (held by the test-only hold point) opens no new #0, before S_0 is published.
// R3 (report RC2, step 3), the relay of pushes: its clean point waits for a push held in a gap (W1); the copies of
//   pushes, which A received after the start, are kept in the journal and taken by B at its start and sent to it later
//   (W14); B copies its own pushes too (K2) and erases the relay after the close of A.
// R9 (4.8 rows 5 and 6), B fails before its authorization and A closes before B': B kept its update state at the cut
//   state, and the journal is kept for B', which takes B's own copies.
// R9b (4.8 row 7), B and B' fail: A takes over their copies and delivers them.
// R10 (hold point H2, I4 (a)), the clean point waits for a push held between Td and UpdatesManager.
// R11 (I6, P8), a container with an old seq, which a getDifference passed, is processed once up to the limit, the seq
//   of a getDifference after the continuation, and dropped above it; a repeat of a received one is always dropped.
// R12 (I6, P8), B continues S_1 and S_2 at its resize and repeats no getDifference, and a callback query routed in a
//   container with a seq to both sessions reaches the bot once; R12b, S_2 is continued, while the getDifference forced
//   by S_1 runs (the order of B1 of the final verification); R12c, S_2 is continued after it ended.
// R13 (N1), a cancel after the release of #0, while the fake DC holds a getDifference of A: A takes back S_0 and runs
//   no extra getDifference after the answer, so a callback query in a container with the next seq on A's own S_1
//   reaches the bot once, and so does one, whose container A's next getDifference passes.
// R14, an update older than all updates, which a main session remembers, is acknowledged at once and skipped, alone and in
//   a container with new ones, and isn't sent again; a flood of them; an old packet, a session without
//   xcontinue_main_sessions and one for files still fail.
//
// The scenarios W1-W40 of report RC2, 6.6, each in every order of its held events (all_orders.h; "orders" runs all).
//
// Usage: continuation_test <work dir> <telegram_api.tl> <mtproto_api.tl>
//     [--only=C0,C1,C7,C5,C9b,C13,C14,C15,C16,C17,W23,C10,C11,C12,R0,R8,R3,R9,R9b,R9c,R9d,R10,R11,R12,R12b,R12c,R13,R14,orders,W1,...]
// Every check must pass: "baseline" checks hold with and without the option, "today" checks hold without it, and
// "continuation" checks with it.

#include "fake_dc.h"

#include "td/telegram/Client.h"
#include "td/telegram/ClientActor.h"
#include "td/telegram/net/NetQueryStats.h"
#include "td/telegram/td_api.h"
#include "td/telegram/TdCallback.h"

#include "td/actor/actor.h"
#include "td/actor/ConcurrentScheduler.h"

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

#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

// the nanoseconds, by which the day run (day_run.h) moved the system clock of the process, which td::Clocks::system() reads
// with this clock_gettime; 0 in every other scenario
std::atomic<td::int64> system_clock_shift{0};

extern "C" int clock_gettime(clockid_t clock_id, timespec *time) noexcept {
  auto result = static_cast<int>(syscall(SYS_clock_gettime, clock_id, time));
  if (result == 0 && clock_id == CLOCK_REALTIME) {
    auto value = static_cast<td::int64>(time->tv_nsec) + system_clock_shift.load(std::memory_order_relaxed);
    time->tv_sec += value / 1000000000;
    time->tv_nsec = value % 1000000000;
  }
  return result;
}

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

// the session_ids of the lines "<prefix><session_id> ...<key_prefix><key_id> ... main DC2" logged since the time
std::set<uint64> logged_sessions(const char *prefix, const char *key_prefix, uint64 key_id, double since,
                                 double until = 1e100) {
  std::lock_guard<std::mutex> guard(log_mutex);
  std::set<uint64> result;
  for (auto &line : log_lines) {
    if (line.time >= since && line.time <= until && line.text.find(prefix) != string::npos &&
        line.text.find("main DC2") != string::npos && (key_id == 0 || parse_after(line.text, key_prefix) == key_id)) {
      result.insert(parse_after(line.text, prefix));
    }
  }
  result.erase(0);
  return result;
}
// the session_ids, which TDLib generated for main sessions with the temporary key since the time: "Generate new
// session_id <session_id> for temp auth key <key_id> for main DC2" (Session.cpp)
std::set<uint64> generated_sessions(uint64 key_id, double since, double until = 1e100) {
  return logged_sessions("Generate new session_id ", "for temp auth key ", key_id, since, until);
}
// td-patch 0008: "Continue session_id <session_id> of temp auth key <key_id> for main DC2 handed over ..."
std::set<uint64> continued_sessions(uint64 key_id, double since) {
  return logged_sessions("Continue session_id ", "of temp auth key ", key_id, since);
}
// td-patch 0008: "Hand over session_id <session_id> of temp auth key <key_id> for main DC2 with seq_no <n>"
std::set<uint64> handed_over_sessions(uint64 key_id, double since) {
  return logged_sessions("Hand over session_id ", "of temp auth key ", key_id, since);
}
// the main sessions opened with the key since the time: new or continued
std::set<uint64> opened_sessions(uint64 key_id, double since) {
  auto result = generated_sessions(key_id, since);
  for (auto session_id : continued_sessions(key_id, since)) {
    result.insert(session_id);
  }
  return result;
}
// the lines, which contain the part and were logged since the time
vector<string> log_with(const string &part, double since = 0) {
  std::lock_guard<std::mutex> guard(log_mutex);
  vector<string> result;
  for (auto &line : log_lines) {
    if (line.time >= since && line.text.find(part) != string::npos) {
      result.push_back(line.text);
    }
  }
  return result;
}
// td-patch 0008, level 1: the lines "Close <new|continued> main session_id <session_id> ..."
vector<string> close_lines(uint64 session_id, double since) {
  vector<string> result;
  for (auto &line : log_with("main session_id " + td::to_string(session_id) + " of auth key", since)) {
    if (line.find("Close ") != string::npos) {
      result.push_back(line);
    }
  }
  return result;
}
// the number of log lines so far, and the index of the first line since the index, which contains all parts, or -1
size_t log_size() {
  std::lock_guard<std::mutex> guard(log_mutex);
  return log_lines.size();
}
int64 log_index(const vector<string> &parts, size_t from = 0) {
  std::lock_guard<std::mutex> guard(log_mutex);
  for (size_t i = from; i < log_lines.size(); i++) {
    bool ok = true;
    for (auto &part : parts) {
      ok &= log_lines[i].text.find(part) != string::npos;
    }
    if (ok) {
      return static_cast<int64>(i);
    }
  }
  return -1;
}
// the lines of the TDLib instance of the client (its log tag "[#<client>]"), logged in the context of the actor (if
// not empty), which contain the part, since the time
vector<string> instance_lines(int client, const string &actor, const string &part, double since) {
  string tag = "[#" + td::to_string(client) + "]";
  string actor_tag = "[!" + actor + "]";
  std::lock_guard<std::mutex> guard(log_mutex);
  vector<string> result;
  for (auto &line : log_lines) {
    if (line.time >= since && line.text.find(tag) != string::npos &&
        (actor.empty() || line.text.find(actor_tag) != string::npos) && line.text.find(part) != string::npos) {
      result.push_back(line.text);
    }
  }
  return result;
}

// the indexes of the lines of the TDLib instance of the client, which contain all parts, from the index on
vector<int64> instance_line_indexes(int client, const vector<string> &parts, size_t from) {
  string tag = "[#" + td::to_string(client) + "]";
  std::lock_guard<std::mutex> guard(log_mutex);
  vector<int64> result;
  for (size_t i = from; i < log_lines.size(); i++) {
    bool ok = log_lines[i].text.find(tag) != string::npos;
    for (auto &part : parts) {
      ok &= log_lines[i].text.find(part) != string::npos;
    }
    if (ok) {
      result.push_back(static_cast<int64>(i));
    }
  }
  return result;
}
// the text of the log line from the part on, or "no line"
string log_text(int64 index, const string &part) {
  std::lock_guard<std::mutex> guard(log_mutex);
  if (index < 0 || static_cast<size_t>(index) >= log_lines.size()) {
    return "no line";
  }
  auto text = log_lines[static_cast<size_t>(index)].text;
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  auto pos = text.find(part);
  return pos == string::npos ? text : text.substr(pos);
}

// the number just before the suffix in the text, -1 if there is none
int64 number_before(const string &text, const string &suffix) {
  auto pos = text.find(suffix);
  if (pos == string::npos || pos == 0) {
    return -1;
  }
  auto begin = pos;
  while (begin > 0 && (std::isdigit(static_cast<unsigned char>(text[begin - 1])) || text[begin - 1] == '.')) {
    begin--;
  }
  return begin == pos ? -1 : static_cast<int64>(std::strtod(text.c_str() + begin, nullptr));
}

// ---------------------------------------------------------------- TDLib driver
struct Received {
  double time;
  int client;
  int64 id;
};

// The instances of a td::ClientManager run in different groups of schedulers (MultiImplPool), but the Bot API server
// runs all its TDLib instances in one ConcurrentScheduler, whose actors can send to each other; the relay of pushes
// of td-patch 0008 sends the copies of one instance to the actor of another one, so the scenario R3 runs its instances
// as td::ClientActor in one ConcurrentScheduler of the test (actor mode), as the server does.
class Driver {
 public:
  Driver() = default;
  explicit Driver(bool use_actors) : use_actors_(use_actors) {
    if (use_actors_) {
      scheduler_ = td::make_unique<td::ConcurrentScheduler>(SCHEDULER_COUNT - 1, 0);
      scheduler_->start();
      net_query_stats_ = std::make_shared<td::NetQueryStats>();
    }
  }
  Driver(const Driver &) = delete;
  Driver &operator=(const Driver &) = delete;
  ~Driver() {
    if (use_actors_) {
      {
        auto guard = scheduler_->get_main_guard();
        actors_.clear();
        wakers_.clear();
      }
      auto end = now() + 5;
      while (now() < end && scheduler_->run_main(0.01)) {
      }
      scheduler_->finish();
    }
  }

  int create() {
    if (!use_actors_) {
      return client_manager_.create_client_id();
    }
    int client = next_actor_client_++;
    auto guard = scheduler_->get_main_guard();
    td::ClientActor::Options options;
    options.net_query_stats = net_query_stats_;
    actors_[client] = td::create_actor<ClientHolder>("ClientHolder", client,
                                                      td::make_unique<ActorCallback>(this, client), std::move(options));
    return client;
  }

  uint64 send(int client, td_api::object_ptr<td_api::Function> f) {
    auto request_id = next_request_id_++;
    if (use_actors_) {
      auto guard = scheduler_->get_main_guard();
      td::send_closure(actors_[client], &ClientHolder::request, request_id, std::move(f));
      return request_id;
    }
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

  bool has_response(uint64 request_id) const {
    return responses_.count(request_id) != 0;
  }
  // the number of log lines, when the response was received
  size_t response_log_index(uint64 request_id) const {
    auto it = response_log_indexes_.find(request_id);
    return it == response_log_indexes_.end() ? 0 : it->second;
  }
  // waits for the response of a request sent with send()
  td_api::object_ptr<td_api::Object> wait_response(uint64 request_id, double timeout) {
    auto end = now() + timeout;
    while (!has_response(request_id) && now() < end) {
      pump(0.005);
    }
    auto it = responses_.find(request_id);
    if (it == responses_.end()) {
      return nullptr;
    }
    auto result = std::move(it->second);
    responses_.erase(it);
    return result;
  }

  void pump(double seconds) {
    auto end = now() + seconds;
    do {
      if (use_actors_) {
        // the callbacks of the instances run on the main scheduler, so in this thread
        scheduler_->run_main(0.002);
        continue;
      }
      auto response = client_manager_.receive(0.002);
      if (response.object == nullptr) {
        continue;
      }
      handle(response.client_id, response.request_id, std::move(response.object));
    } while (now() < end);
  }

  void handle(int client, uint64 request_id, td_api::object_ptr<td_api::Object> object) {
    auto id = object->get_id();
    if (request_id == 0 && on_update) {
      on_update(client, *object);
    }
    if (request_id != 0) {
      response_log_indexes_[request_id] = log_size();
      responses_[request_id] = std::move(object);
    } else if (id == td_api::updateAuthorizationState::ID) {
      auto &update = static_cast<td_api::updateAuthorizationState &>(*object);
      auth_state_[client] = update.authorization_state_->get_id();
    } else if (id == td_api::updateOption::ID) {
      auto &update = static_cast<td_api::updateOption &>(*object);
      if (update.value_->get_id() == td_api::optionValueBoolean::ID) {
        options_[client][update.name_].push_back(
            {now(), static_cast<td_api::optionValueBoolean &>(*update.value_).value_ ? 1 : 0});
      }
    } else if (id == td_api::updateNewCallbackQuery::ID) {
      callback_queries_.push_back({now(), client, static_cast<td_api::updateNewCallbackQuery &>(*object).id_});
    } else if (id == td_api::updateNewMessage::ID) {
      auto &update = static_cast<td_api::updateNewMessage &>(*object);
      new_messages_.push_back({now(), client, update.message_->id_});
    } else if (id == td_api::updateNewChosenInlineResult::ID) {
      others_[client]["i" + static_cast<td_api::updateNewChosenInlineResult &>(*object).result_id_]++;
    } else if (id == td_api::updatePoll::ID) {
      others_[client]["p" + td::to_string(static_cast<td_api::updatePoll &>(*object).poll_->id_)]++;
    } else if (id == td_api::updateChatMember::ID) {
      others_[client]["s" + td::to_string(static_cast<td_api::updateChatMember &>(*object).chat_id_)]++;
    } else if (id == td_api::updateMessageEdited::ID) {
      others_[client]["e" + td::to_string(static_cast<td_api::updateMessageEdited &>(*object).message_id_ >> 20)]++;
    }
  }

  bool wait_auth_state(int client, int32 state_id, double timeout) {
    auto end = now() + timeout;
    while (auth_state_[client] != state_id && now() < end) {
      pump(0.01);
    }
    return auth_state_[client] == state_id;
  }

  // the number of updates of the boolean option to true after the time
  size_t option_true_count(int client, const string &name, double since) {
    size_t result = 0;
    for (auto &update : options_[client][name]) {
      result += update.first >= since && update.second == 1;
    }
    return result;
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

  // the other updates of the client by a key: "i<result>" updateNewChosenInlineResult, "p<poll>" updatePoll,
  // "s<chat>" updateChatMember, "e<server message>" updateMessageEdited
  size_t other_count(int client, const string &key) {
    return others_[client][key];
  }
  // the last authorization state of the client
  int32 auth_state(int client) {
    return auth_state_[client];
  }
  // runs f in the main scheduler of the actor mode, from where it can send to the actors of the instances (the hold
  // points of handover/0090-test-only-hold-hooks.patch resume their events so)
  void in_main(const std::function<void()> &f) {
    CHECK(use_actors_);
    auto guard = scheduler_->get_main_guard();
    f();
  }
  // the order of the updates, which the client received: ('m', server message identifier) or ('q', query identifier)
  vector<std::pair<char, int64>> received(int client) const {
    vector<std::pair<double, std::pair<char, int64>>> all;
    for (auto &r : new_messages_) {
      if (r.client == client) {
        all.push_back({r.time, {'m', r.id >> 20}});
      }
    }
    for (auto &r : callback_queries_) {
      if (r.client == client) {
        all.push_back({r.time, {'q', r.id}});
      }
    }
    std::stable_sort(all.begin(), all.end(),
                     [](const auto &x, const auto &y) { return x.first < y.first; });
    vector<std::pair<char, int64>> result;
    for (auto &x : all) {
      result.push_back(x.second);
    }
    return result;
  }

  // called for every update of the instances before it is handled (day_run.h)
  std::function<void(int, const td_api::Object &)> on_update;

  // the actor mode: every scheduler wakes up and handles its events and timeouts, which are due by its clock, and then
  // the main scheduler its own; the clock of the test can move only between two calls (day_run.h)
  void run_all_schedulers() {
    CHECK(use_actors_);
    if (wakers_.empty()) {
      auto guard = scheduler_->get_main_guard();
      for (int i = 0; i < SCHEDULER_COUNT; i++) {
        wakers_.push_back(td::create_actor_on_scheduler<Waker>("Waker", i, &awake_count_));
      }
    }
    awake_count_ = 0;
    {
      auto guard = scheduler_->get_main_guard();
      for (auto &waker : wakers_) {
        td::send_closure(waker, &Waker::wake, wakers_[0].get());
      }
    }
    while (awake_count_ < SCHEDULER_COUNT) {
      scheduler_->run_main(0.01);
    }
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
  // the owner of a td::ClientActor, whose context has the log tag of the client, as td::ClientManager gives it
  class ClientHolder final : public td::Actor {
   public:
    ClientHolder(int client, td::unique_ptr<td::TdCallback> callback, td::ClientActor::Options options)
        : client_(client), callback_(std::move(callback)), options_(std::move(options)) {
    }
    void request(uint64 id, td_api::object_ptr<td_api::Function> f) {
      td::send_closure(actor_, &td::ClientActor::request, id, std::move(f));
    }

   private:
    int client_;
    td::unique_ptr<td::TdCallback> callback_;
    td::ClientActor::Options options_;
    td::ActorOwn<td::ClientActor> actor_;

    void start_up() final {
      auto context = std::make_shared<td::ActorContext>();
      set_context(context);
      set_tag(td::to_string(client_));
      actor_ = td::create_actor<td::ClientActor>("ClientActor", std::move(callback_), std::move(options_));
    }
  };

  // answers from its scheduler to the main one
  class Waker final : public td::Actor {
   public:
    explicit Waker(int *awake_count) : awake_count_(awake_count) {
    }
    void wake(td::ActorId<Waker> main_waker) {
      td::send_closure(main_waker, &Waker::on_awake);
    }
    void on_awake() {
      ++*awake_count_;
    }

   private:
    int *awake_count_;  // used only in the main scheduler
  };

  class ActorCallback final : public td::TdCallback {
   public:
    ActorCallback(Driver *driver, int client) : driver_(driver), client_(client) {
    }
    void on_result(std::uint64_t id, td_api::object_ptr<td_api::Object> result) final {
      driver_->handle(client_, id, std::move(result));
    }
    void on_error(std::uint64_t id, td_api::object_ptr<td_api::error> error) final {
      driver_->handle(client_, id, std::move(error));
    }

   private:
    Driver *driver_;
    int client_;
  };

  static constexpr int SCHEDULER_COUNT = 5;  // the main one and 4 threads
  bool use_actors_ = false;
  td::unique_ptr<td::ConcurrentScheduler> scheduler_;
  vector<td::ActorOwn<Waker>> wakers_;
  int awake_count_ = 0;
  std::shared_ptr<td::NetQueryStats> net_query_stats_;
  std::map<int, td::ActorOwn<ClientHolder>> actors_;
  int next_actor_client_ = 1;
  td::ClientManager client_manager_;
  uint64 next_request_id_ = 1;
  std::map<uint64, td_api::object_ptr<td_api::Object>> responses_;
  std::map<uint64, size_t> response_log_indexes_;
  std::map<int, int32> auth_state_;
  std::map<int, std::map<string, vector<std::pair<double, int>>>> options_;
  vector<Received> callback_queries_;
  vector<Received> new_messages_;
  std::map<int, std::map<string, size_t>> others_;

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
int continuation_passed = 0;
int continuation_failed = 0;
// a check of today's behaviour without the option xcontinue_main_sessions
void today(bool ok, const string &text) {
  ok ? today_passed++ : today_failed++;
  std::printf("  [today]    %s  %s\n", ok ? "PASS" : "FAIL", text.c_str());
}
// a check of session continuation with the option
void fix(bool ok, const string &text) {
  ok ? continuation_passed++ : continuation_failed++;
  std::printf("  [continue] %s  %s\n", ok ? "PASS" : "FAIL", text.c_str());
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

// the saved temporary keys of the fake bot; another bot (bot > 0) has other ones
TmpKey tmp_key(int slot, int bot = 0) {
  return {"SessionProxy:2:main#" + td::to_string(slot), TMP_KEY_BASE + static_cast<uint64>(slot + 0x100 * bot),
          string(256, static_cast<char>('A' + slot + 8 * bot))};
}
vector<TmpKey> tmp_keys(int count, int bot = 0) {
  vector<TmpKey> result;
  for (int i = 0; i < count; i++) {
    result.push_back(tmp_key(i, bot));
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
    bool only_repair = false;  // omitted, but the answer to the next repair of its PTS or of a previous one has it
    uint64 key_id = 0;       // real_key_rules: the update is assigned to the session of the key
    bool is_handed = false;  // real_key_rules: the answer to a repair had the update
    bool is_passed = false;  // real_key_rules: a getDifference passed the update without returning it
  };
  vector<LoggedMessage> pts_log;  // new messages of the user in the private chat with the bot, by PTS
  int32 state_pts = 100;
  int32 state_seq = 1;  // the seq of the state in the answers of getState and getDifference
  vector<Difference> differences;
  std::map<string, vector<double>> answered;  // query name -> the times of its arrivals
  bool fail_first_bind = false;               // C11: the first bindTempAuthKey is answered and fails its session
  string hold_name;                           // C13: queries with the name are never answered by handle()
  string hold_tag;                            // if not empty, only the queries with the tag are held
  std::set<uint64> hold_sessions;             // if not empty, only the queries of these sessions are held
  vector<WireMessage> held;
  // all_orders.h: answers the query instead of handle(), if it returns true; called under the mutex
  std::function<bool(FakeDc &, const WireMessage &)> extra;

  // The rules of the real server about temporary keys and updates (VERIFICATION.md, "The renewal of the temporary keys"):
  // a bound key lives with its session, whether a client reads it or not, until an auth.dropTempAuthKeys without the key
  // arrives, which forgets both; the server assigns an update to the session of any living key (assign_message);
  // getDifference passes an update assigned to the session of a living key without returning it, and never returns
  // an update up to the PTS, from which an earlier getDifference of any instance started; a repair of one PTS (a
  // getDifference with pts_limit) returns the first update after its PTS with the PTS of this update in the state, also
  // one assigned to the session of a living key, and a later getDifference passes it (the day run has the same rules)
  bool real_key_rules = false;
  std::set<uint64> bound_keys;
  std::map<uint64, std::pair<uint64, double>> last_binds;  // session_id -> the key bound last in it, the time
  int32 requested_pts = 0;                                 // the largest PTS, from which a getDifference started
  struct Drop {
    double time;  // of the arrival
    std::set<uint64> except;
    std::set<uint64> dropped;
  };
  vector<Drop> handled_drops;
  bool keeps_requesting_key = false;  // the key, with which auth.dropTempAuthKeys came, is never dropped (day_run.h)
  int fail_drops = 0;       // the next auth.dropTempAuthKeys, whose number is this, fail and drop nothing
  uint64 fail_drop_after_bind = 0;  // the first auth.dropTempAuthKeys after the next bind in the session fails
  int failed_drop_count = 0;
  bool hold_drops = false;  // auth.dropTempAuthKeys is on its way, until the test releases it (release_drops)
  vector<WireMessage> held_drops;

  void set_real_key_rules(const vector<uint64> &keys) {
    std::lock_guard<std::mutex> guard(mutex);
    real_key_rules = true;
    bound_keys.insert(keys.begin(), keys.end());
  }
  bool has_key(uint64 key_id) {
    std::lock_guard<std::mutex> guard(mutex);
    return bound_keys.count(key_id) != 0;
  }
  // the key bound last in the session and its time, or the given key, if none was bound since the start
  std::pair<uint64, double> last_bind(uint64 session_id, uint64 key_id) {
    std::lock_guard<std::mutex> guard(mutex);
    auto it = last_binds.find(session_id);
    return it == last_binds.end() ? std::make_pair(key_id, 0.0) : it->second;
  }
  void assign_message(int32 message_id, uint64 key_id) {
    std::lock_guard<std::mutex> guard(mutex);
    for (auto &logged : pts_log) {
      if (logged.message_id == message_id) {
        logged.key_id = key_id;
      }
    }
  }
  bool is_passed(int32 message_id) {
    std::lock_guard<std::mutex> guard(mutex);
    for (auto &logged : pts_log) {
      if (logged.message_id == message_id) {
        return logged.is_passed;
      }
    }
    return false;
  }
  // whether the server handled an auth.dropTempAuthKeys, which arrived since the time
  bool handled_drop_since(double since) {
    std::lock_guard<std::mutex> guard(mutex);
    return std::any_of(handled_drops.begin(), handled_drops.end(),
                       [since](const Drop &drop) { return drop.time >= since; });
  }
  size_t held_drop_count(double since) {
    std::lock_guard<std::mutex> guard(mutex);
    return static_cast<size_t>(std::count_if(held_drops.begin(), held_drops.end(),
                                             [since](const WireMessage &m) { return m.time >= since; }));
  }
  // handles the held requests; before > 0: only those, which arrived before the time, and holds the following ones
  void release_drops(double before = 0) {
    vector<WireMessage> held;
    {
      std::lock_guard<std::mutex> guard(mutex);
      hold_drops = before > 0;
      auto is_released = [before](const WireMessage &m) { return before <= 0 || m.time < before; };
      std::copy_if(held_drops.begin(), held_drops.end(), std::back_inserter(held), is_released);
      held_drops.erase(std::remove_if(held_drops.begin(), held_drops.end(), is_released), held_drops.end());
    }
    for (auto &m : held) {
      handle(*dc, m, false);
    }
  }

  // can_hold = false: the answer to a held query, while new ones with the name are still held (R13)
  void handle(FakeDc &fake_dc, const WireMessage &m, bool can_hold = true) {
    if (m.key != "temp" && m.key != "main") {
      return;
    }
    std::lock_guard<std::mutex> guard(mutex);
    answered[m.name].push_back(m.time);
    if (m.name == "auth.bindTempAuthKey") {
      bound_keys.insert(m.key_id);
      last_binds[m.session_id] = {m.key_id, m.time};
      if (m.session_id == fail_drop_after_bind) {
        fail_drop_after_bind = 0;
        fail_drops = 1;
      }
    }
    if (m.name == "auth.dropTempAuthKeys" && real_key_rules) {
      if (can_hold && hold_drops) {
        held_drops.push_back(m);
        return;
      }
      if (fail_drops > 0) {
        fail_drops--;
        failed_drop_count++;
        fake_dc.send_result_to_session(m.session_id, m.msg_id, tl_rpc_error(400, "FAKE_DC_FAILURE"), m.key_id);
        return;
      }
      Drop drop{m.time, {}, {}};
      for (auto key_id : m.long_args) {
        drop.except.insert(static_cast<uint64>(key_id));
      }
      for (auto key_id : bound_keys) {
        if (drop.except.count(key_id) == 0 && !(keeps_requesting_key && key_id == m.key_id)) {
          drop.dropped.insert(key_id);
        }
      }
      for (auto key_id : drop.dropped) {
        bound_keys.erase(key_id);
        fake_dc.forget_key(key_id);
      }
      handled_drops.push_back(std::move(drop));
    }
    string answer;
    if (can_hold && !hold_name.empty() && m.name == hold_name && (hold_tag.empty() || m.tag == hold_tag) &&
        (hold_sessions.empty() || hold_sessions.count(m.session_id))) {
      held.push_back(m);
      return;
    } else if (extra && extra(fake_dc, m)) {
      return;
    } else if (m.name == "auth.bindTempAuthKey" && fail_first_bind) {
      // the answer and bad_msg_notification 17 (msg_id too high) in one container: the session fails after the bind
      fail_first_bind = false;
      fake_dc.send_result_and_bad_msg_to_session(m.session_id, m.msg_id, tl_bool_true(), 17);
      return;
    } else if (m.name == "auth.bindTempAuthKey" || m.name == "auth.dropTempAuthKeys" ||
               m.name == "bots.setBotCommands") {
      answer = tl_bool_true();
    } else if (m.name == "help.getConfig") {
      answer = tl_config(N, date);
    } else if (m.name == "updates.getState") {
      answer = tl_updates_state(state_pts, 50, date, state_seq);
    } else if (m.name == "updates.getDifference" && m.tag == "pts_limit" && !real_key_rules) {
      // a repair of one PTS (UpdatesManager::repair_pts_gap), as the Telegram server answers it: the first update after
      // the PTS, which the server didn't hand over yet, with the PTS of this update in the state; while a message is
      // left for a repair, the other ones are handed over
      auto from_pts = m.int_args.empty() ? 0 : m.int_args[0];
      auto it = std::find_if(pts_log.begin(), pts_log.end(),
                             [&](const LoggedMessage &logged) { return logged.pts > from_pts && logged.only_repair; });
      if (it == pts_log.end()) {
        it = std::find_if(pts_log.begin(), pts_log.end(),
                          [&](const LoggedMessage &logged) { return logged.pts > from_pts && !logged.omit; });
      }
      if (it == pts_log.end()) {
        answer = tl_difference_empty(date, state_seq);
      } else {
        it->only_repair = false;
        answer = tl_difference_slice({message(it->message_id)}, {tl_user(USER_ID)},
                                     tl_updates_state(it->pts, 50, date, state_seq));
      }
    } else if (m.name == "updates.getDifference" && m.tag == "pts_limit") {
      requested_pts = std::max(requested_pts, m.int_args.empty() ? 0 : m.int_args[0]);
      auto it = std::find_if(pts_log.begin(), pts_log.end(),
                             [&](const LoggedMessage &logged) { return logged.pts > requested_pts && !logged.omit; });
      if (it == pts_log.end()) {
        answer = tl_difference_empty(date, state_seq);
      } else {
        it->is_handed = true;
        answer = tl_difference_slice({message(it->message_id)}, {tl_user(USER_ID)},
                                     tl_updates_state(it->pts, 50, date, state_seq));
      }
    } else if (m.name == "updates.getDifference") {
      Difference difference{m.time, m.key_id, m.session_id, m.int_args.empty() ? 0 : m.int_args[0], {}, state_pts};
      vector<string> messages;
      auto start_pts = real_key_rules ? std::max(difference.pts, requested_pts) : difference.pts;
      requested_pts = std::max(requested_pts, difference.pts);
      for (auto &logged : pts_log) {
        if (real_key_rules && logged.pts > start_pts && (logged.is_handed || bound_keys.count(logged.key_id) != 0)) {
          logged.is_passed = true;
        } else if (logged.pts > start_pts && !logged.omit) {
          messages.push_back(message(logged.message_id));
          difference.returned.push_back(logged.message_id);
        }
      }
      answer = state_pts > difference.pts
                   ? tl_difference(messages, {tl_user(USER_ID)}, tl_updates_state(state_pts, 50, date, state_seq))
                   : tl_difference_empty(date, state_seq);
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
    fake_dc.send_result_to_session(m.session_id, m.msg_id, answer, m.key_id);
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
  // the only copy of the next message is in the answer to a repair
  void new_message_for_repair(int32 message_id) {
    std::lock_guard<std::mutex> guard(mutex);
    pts_log.push_back({message_id, ++state_pts, true});
    pts_log.back().only_repair = true;
  }
  // seq > 0: in a container of updates with the seq
  string callback_query(int64 query_id, int32 seq = 0) const {
    return tl_updates({tl_update_bot_callback_query(query_id, USER_ID, 5, "q" + td::to_string(query_id))}, date,
                      {tl_user(USER_ID)}, seq);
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
  // the client queries of the session since the time, in the order of their arrival
  vector<WireMessage> queries(uint64 key_id, uint64 session_id, double since) {
    vector<WireMessage> result;
    for (auto &m : dc->messages()) {
      if (m.is_query && m.key_id == key_id && m.session_id == session_id && m.time >= since) {
        result.push_back(m);
      }
    }
    return result;
  }
  // the except lists of auth.dropTempAuthKeys since the time
  vector<vector<int64>> drops(double since) {
    vector<vector<int64>> result;
    for (auto &m : dc->messages()) {
      if (m.name == "auth.dropTempAuthKeys" && m.time >= since) {
        result.push_back(m.long_args);
      }
    }
    return result;
  }
};

// a fake DC with the keys of the fake bot
td::unique_ptr<Server> create_server(const TestRsaKey &rsa, int64 fingerprint, int bot = 0) {
  auto server = td::make_unique<Server>();
  std::map<uint64, std::pair<string, string>> key_map;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    key_map[main_key_id(dc_id, bot)] = {"main", main_key(dc_id, bot)};
  }
  for (auto &key : tmp_keys(N, bot)) {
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
  char kind;  // 'b': boolean true, 'i': integer value, 'e': empty
  int64 value = 1;
};

td_api::object_ptr<td_api::setOption> set_option(const Opt &opt) {
  td_api::object_ptr<td_api::OptionValue> value;
  if (opt.kind == 'b') {
    value = td_api::make_object<td_api::optionValueBoolean>(true);
  } else if (opt.kind == 'f') {
    value = td_api::make_object<td_api::optionValueBoolean>(false);
  } else if (opt.kind == 'i') {
    value = td_api::make_object<td_api::optionValueInteger>(opt.value);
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

// the x-options every instance sets before setTdlibParameters, as the server does at every start (0003 rule), with
// xcontinue_main_sessions of td-patch 0008
vector<Opt> start_options(bool is_successor, bool continue_sessions) {
  return {{"xreserved_main_session_count", 'i'},
          {"xsingle_main_session", is_successor ? 'b' : 'e'},
          {"xkeep_temp_auth_keys", is_successor ? 'b' : 'e'},
          {"xinvoke_without_updates", 'e'},
          {"xprepare_successor_key", 'e'},
          {"xsuccessor_key_ready", 'e'},
          {"xfirst_main_session", 'e'},
          {"xcontinue_main_sessions", continue_sessions ? 'b' : 'e'}};
}

// with_db: a new fake database of the bot; otherwise the database in dir is used as it is
td::unique_ptr<Instance> open_instance(Driver &driver, Server &server, const string &dir, bool with_db,
                                       const vector<Opt> &options, int bot = 0) {
  auto instance = td::make_unique<Instance>();
  instance->dir = dir;
  if (with_db) {
    create_fake_db(dir, N, tmp_keys(N, bot), server.port, bot);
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

// ---------------------------------------------------------------- scenarios of td-patch 0008
// Every scenario runs its own bot, with its own permanent key, so that the sessions, which an earlier scenario handed
// over in the last 10 seconds, can't be continued by a later one.

uint64 first_of(const std::set<uint64> &values) {
  return values.empty() ? 0 : *values.begin();
}
string str(uint64 x) {
  return td::to_string(x);
}

// an instance with its three main sessions S_0-S_2 on the keys #0-#2 of the bot
struct Running {
  td::unique_ptr<Instance> instance;
  uint64 s[3] = {0, 0, 0};
  bool ok = false;
};

Running start_three(Driver &driver, Server &server, const string &dir, bool with_db, const vector<Opt> &options,
                    int bot = 0) {
  Running result;
  result.instance = open_instance(driver, server, dir, with_db, options, bot);
  auto start = result.instance->start;
  auto opened = [&] {
    for (int i = 0; i < 3; i++) {
      if (opened_sessions(tmp_key(i, bot).id, start).size() != 1) {
        return false;
      }
    }
    return true;
  };
  result.ok = result.instance->ready && driver.wait(opened, 10);
  driver.pump(1.0);  // the start-up queries finish
  for (int i = 0; i < 3; i++) {
    result.s[i] = first_of(opened_sessions(tmp_key(i, bot).id, start));
    result.ok &= result.s[i] != 0;
  }
  return result;
}

// td-patch 0004: A prepares the key of its successor in a separate session, which binds it
struct Prepared {
  double ready = 0;
  uint64 key_id = 0;      // K_s
  uint64 session_id = 0;  // S_s, the session, which bound K_s
};

Prepared prepare(Driver &driver, Server &server, Instance &a) {
  Prepared result;
  auto since = now();
  driver.call(a.client, set_option({"xprepare_successor_key", 'b'}));
  result.ready = driver.wait_option_true(a.client, "xsuccessor_key_ready", since, 15);
  driver.pump(0.3);
  for (auto &m : server.dc->messages()) {
    if (m.name == "auth.bindTempAuthKey" && m.time >= since && result.session_id == 0) {
      result.key_id = m.key_id;
      result.session_id = m.session_id;
    }
  }
  return result;
}

// the instance answers bots.setBotCommands on each of its main sessions: queries sent at once spread over them
void send_queries(Driver &driver, Instance &instance, int count) {
  for (int i = 0; i < count; i++) {
    auto commands = vector<td_api::object_ptr<td_api::botCommand>>();
    commands.push_back(td_api::make_object<td_api::botCommand>("c" + td::to_string(i), "command", false));
    driver.send(instance.client, td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands)));
  }
  driver.pump(1.0);
}

void check_no_duplicate(Server &server, const char *scenario) {
  auto duplicates = server.events("duplicate");
  string list;
  for (auto &event : duplicates) {
    list += " " + hex(event.session_id);
  }
  baseline(duplicates.empty(), string("C10 ") + scenario + ": no session had two live connections at once (" +
                                   td::to_string(duplicates.size()) + " cases" + list + ")");
}

void print_events(Server &server) {
  std::map<string, size_t> event_counts;
  for (auto &event : server.dc->session_events()) {
    event_counts[event.kind]++;
  }
  string summary;
  for (auto &it : event_counts) {
    summary += (summary.empty() ? "" : ", ") + it.first + " " + td::to_string(it.second);
  }
  std::printf("  session events of the fake DC: %s\n", summary.c_str());
}

size_t session_errors(double since) {
  return count_log({"BUG! CALL FOR A DEVELOPER"}, since) + count_log({"Session failed"}, since) +
         count_log({"Receive too old"}, since) + count_log({"MessageId is too"}, since);
}

// C1 with the option, C7 without it: a hot handover with the successor key of td-patch 0004
void run_handover(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir,
                  bool continue_sessions) {
  const int bot = continue_sessions ? 0 : 1;
  const uint64 K0 = tmp_key(0, bot).id;
  const uint64 K1 = tmp_key(1, bot).id;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  auto label = continue_sessions ? string("C1") : string("C7");
  string dir_a = work_dir + "/" + label + "-a";
  string dir_b = work_dir + "/" + label + "-b";
  auto log_since = now();
  if (continue_sessions) {
    std::printf("C1 with xcontinue_main_sessions: B continues the main sessions of A and gets what the server kept\n");
  } else {
    std::printf("C7 without xcontinue_main_sessions: today's behaviour, unchanged by td-patch 0008\n");
  }
  auto a_run = start_three(driver, *server, dir_a, true, start_options(false, continue_sessions), bot);
  auto &a = *a_run.instance;
  td::unique_ptr<Instance> b;
  // the callback queries and new messages received by A or B
  auto queries = [&](int64 query_id) {
    return driver.callback_query_count(a.client, query_id) +
           (b == nullptr ? 0 : driver.callback_query_count(b->client, query_id));
  };
  auto messages = [&](int32 message_id) {
    return driver.new_message_count(a.client, message_id) +
           (b == nullptr ? 0 : driver.new_message_count(b->client, message_id));
  };
  auto S0 = a_run.s[0];
  auto S1 = a_run.s[1];
  auto S2 = a_run.s[2];
  std::set<uint64> a_sessions{S0, S1, S2};
  baseline(a_run.ok, "A runs main sessions S_0-S_2 on its saved keys K_0-K_2: " + ids(a_sessions));
  send_queries(driver, a, 9);  // A gets answers on each session, so its keys don't need initConnection anymore

  // C2: A's msg_ids on S_2 run 20 seconds ahead of the clock of the server: a push 20 s from the future moves the
  // time difference of A's session S_2, then the server's clock is back and the pong to A's next ping resets it
  dc.set_time_offset(K2, 20);
  dc.push_to_session(K2, S2, server->callback_query(1020));
  bool future = driver.wait([&] { return driver.callback_query_count(a.client, 1020) == 1; }, 5);
  dc.set_time_offset(K2, 0);

  std::printf("%s the model: A goes offline, Q1 and M1 are queued for S_1, A reconnects S_1 and gets both\n",
              label.c_str());
  auto t_off1 = now();
  bool off1 = set_network(driver, a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
  auto q1 = dc.push_to_session(K1, S1, server->callback_query(1001));
  auto m1 = dc.push_to_session(K1, S1, server->new_message(11, false));
  bool queued1 = q1 != 0 && m1 != 0 && server->queued(S1, t_off1, {q1, m1}) == 2;
  bool on1 = set_network(driver, a, true);
  bool got1 = driver.wait(
      [&] { return driver.callback_query_count(a.client, 1001) == 1 && driver.new_message_count(a.client, 11) == 1; },
      10);
  driver.pump(1.0);
  baseline(future && off1 && queued1 && on1 && got1 && server->events("new_session", S1, t_off1).empty(),
           "A got a push from 20 s in the future on S_2, went offline, Q1 and M1 were queued for S_1, and A got both "
           "once after it reconnected S_1 without new_session_created");
  auto a_ahead = static_cast<double>(server->session(K2, S2).last_msg_id >> 32) - td::Clocks::system();
  baseline(a_ahead > 15, "A's msg_ids on S_2 run " + td::to_string(static_cast<int>(a_ahead)) +
                             " s ahead of the server's clock after A's time difference was reset");

  std::printf("%s the hot handover\n", label.c_str());
  auto prepared = prepare(driver, *server, a);
  auto Ks = prepared.key_id;
  auto Ss = prepared.session_id;
  baseline(prepared.ready != 0 && Ks != 0 && Ss != 0 && !server->any_live({Ss}),
           "A prepared the key K_s of its successor in the session S_s " + hex(Ss) + ", which is closed");
  if (continue_sessions) {
    fix(handed_over_sessions(Ks, log_since) == std::set<uint64>{Ss}, "C4: A handed over S_s with K_s");
  } else {
    today(log_with("Hand over session_id", log_since).empty(), "C7: no session is handed over");
  }
  auto q4 = dc.push_to_session(Ks, Ss, server->callback_query(1004));
  baseline(q4 != 0 && server->queued(Ss, prepared.ready, {q4}) == 1, "a callback query Q4 is queued for S_s");

  cut(driver, a, dir_b);
  // C8: B's copy of the database has another key K_1x of the session #1, as if A had renewed its key after the copy
  const uint64 K1X = tmp_key(0x11, bot).id;
  const string key1x(256, 'X');
  dc.add_key(K1X, "temp", key1x);
  with_pmc(dir_b, [&](auto &pmc, auto &config) {
    td::mtproto::AuthKey auth_key(K1X, string(key1x));
    auth_key.set_auth_flag(true);
    auth_key.set_created_at(td::Time::now() - 100);
    auth_key.set_expires_at(td::Time::now() + 80000);
    pmc.set("tmp_authSessionProxy:2:main#1", td::serialize(auth_key));
  });
  auto t_b = now();
  b = open_instance(driver, *server, dir_b, false, start_options(true, continue_sessions), bot);
  driver.pump(1.5);  // B's first getDifference
  baseline(b->ready && server->answered_since("auth.bindTempAuthKey", t_b) == 0,
           "B started from the copy with the prepared key and bound no key");
  if (continue_sessions) {
    fix(queries(1004) == 1 && driver.callback_query_count(b->client, 1004) == 1,
        "C4, W7: B received Q4, which the server re-sent in the continued S_s during B's first getDifference, once: "
        "the next instance of a hot handover postpones such updates instead of dropping them (td-patch 0005)");
  } else {
    today(queries(1004) == 0, "C7: Q4 stays in the abandoned S_s");
  }
  auto q4b = dc.push_to_session(Ks, Ss, server->callback_query(1014));
  driver.wait([&] { return driver.callback_query_count(b->client, 1014) > 0; }, 3);
  if (continue_sessions) {
    auto attach = server->events("attach", Ss, t_b);
    fix(continued_sessions(Ks, t_b) == std::set<uint64>{Ss} && generated_sessions(Ks, t_b).empty(),
        "C4: B's main session continues S_s of the key K_s, which A prepared");
    fix(server->events("new_session", Ss, t_b).empty() && attach.size() == 1 && attach[0].value >= 2 &&
            log_with("was created anew", t_b).empty(),
        "C4: S_s came back on B's connection without new_session_created, and the fake DC re-sent its " +
            td::to_string(attach.empty() ? 0 : attach[0].value) +
            " unacknowledged messages there with Q4 and the new_session_created of A, which B ignored");
    fix(q4b != 0 && driver.callback_query_count(b->client, 1014) == 1 && queries(1014) == 1,
        "C4: B received Q4b, which was pushed to S_s later, once");
  } else {
    today(continued_sessions(Ks, t_b).empty() && generated_sessions(Ks, t_b).size() == 1,
          "C7: B's main session opened a new session_id on K_s");
    today(q4b != 0 && queries(1014) == 0 && server->queued(Ss, t_b, {q4b}) == 1,
          "C7: Q4b, pushed to S_s later, is lost in the abandoned session");
  }

  // C3: A receives Q0 and M0 on S_1 and goes offline before it acknowledges them
  auto q0 = dc.push_to_session(K1, S1, server->callback_query(1000));
  auto m0 = dc.push_to_session(K1, S1, server->new_message(10, false));
  bool got0 = driver.wait(
      [&] { return driver.callback_query_count(a.client, 1000) == 1 && driver.new_message_count(a.client, 10) == 1; },
      5);
  auto t_off2 = now();
  bool off2 = set_network(driver, a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
  auto unacked1 = server->session(K1, S1).unacked;
  baseline(got0 && off2 && std::count(unacked1.begin(), unacked1.end(), q0) == 1 &&
               std::count(unacked1.begin(), unacked1.end(), m0) == 1,
           "C3: A received Q0 and M0 on S_1 and went offline before it acknowledged them");
  auto q2 = dc.push_to_session(K2, S2, server->callback_query(2002));
  auto q2s = dc.push_to_session(K2, S2, server->callback_query(2003, 1));
  auto m2 = dc.push_to_session(K2, S2, server->new_message(12, true));
  auto m3 = dc.push_to_session(K2, S2, server->new_message(13, false));
  auto q7 = dc.push_to_session(K0, S0, server->callback_query(7007));
  auto m7 = dc.push_to_session(K0, S0, server->new_message(17, false));
  driver.pump(2.0);  // the messages wait in the queues
  baseline(server->queued(S2, t_off2, {q2, q2s, m2, m3}) == 4 && server->queued(S0, t_off2, {q7, m7}) == 2,
           "Q2, Q2s (in a container with seq 1), M2 (omitted by getDifference) and M3 were queued for S_2, Q7 and "
           "M7 for S_0");

  auto t_close = now();
  bool a_closed = close_instance(driver, a);
  auto a_last2 = server->session(K2, S2).last_msg_id;
  auto a_seq2 = server->session(K2, S2).last_seq_no;
  baseline(a_closed, "A closed with the network off");
  if (continue_sessions) {
    fix(handed_over_sessions(K1, t_close) == std::set<uint64>{S1} &&
            handed_over_sessions(K2, t_close) == std::set<uint64>{S2},
        "A handed over S_1 and S_2 after it had closed their connections");
    fix(handed_over_sessions(K0, t_close).empty(),
        "A didn't hand over S_0: B's main session #0 runs, so nothing would continue it");
  } else {
    today(log_with("Hand over session_id", t_close).empty(), "C7: A handed over no session");
  }
  // level 1: a line for each main session of A closed with the instance
  auto lines1 = close_lines(S1, t_close);
  baseline(lines1.size() == 1 && close_lines(S0, t_close).size() == 1 && close_lines(S2, t_close).size() == 1 &&
               lines1[0].find("Close new main session_id " + str(S1) + " ") != string::npos &&
               lines1[0].find(" with the instance: received ") != string::npos &&
               number_before(lines1[0], " unacknowledged at the last close of a connection") >= 2,
           "level 1: a line for each of A's 3 main sessions closed with the instance; S_1's tells about the " +
               td::to_string(lines1.empty() ? -1 : number_before(lines1[0], " unacknowledged")) +
               " unacknowledged messages at its last connection close (Q0, M0)");
  if (!lines1.empty()) {
    std::printf("  %s\n", lines1[0].c_str());
  }

  // W5: M5 is queued for S_2, and B's PTS passes it before B grows: B receives M6 with the next PTS on its main session,
  // and its getDifference, which fills the gap, omits M5; the forced getDifference after the growth starts after M5,
  // and the server re-sends M5 in the continued S_2, so its PTS is up to the start of the last getDifference (the loss
  // of the former td-patch 0005, L2 of the report)
  auto b0 = continue_sessions ? Ss : first_of(generated_sessions(Ks, t_b));
  auto t_m5 = now();
  auto m5 = dc.push_to_session(K2, S2, server->new_message(15, true));
  auto m6 = dc.push_to_session(Ks, b0, server->new_message(16, false));
  bool passed5 = driver.wait([&] { return driver.new_message_count(b->client, 16) == 1; }, 10);
  driver.pump(1.0);
  auto differences5 = server->differences_since(t_m5);
  baseline(m5 != 0 && m6 != 0 && passed5 && server->queued(S2, t_m5, {m5}) == 1 && !differences5.empty() &&
               messages(15) == 0,
           "W5: M5 was queued for S_2; B received M6 on its main session after a getDifference, which omitted M5");

  // C6: B's auth.dropTempAuthKeys, before B uses the keys of A
  auto t_keep = now();
  driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
  bool dropped = driver.wait([&] { return !server->drops(t_keep).empty(); }, 8);
  vector<int64> except = dropped ? server->drops(t_keep)[0] : vector<int64>();
  auto excepts = [&](uint64 key) {
    return std::find(except.begin(), except.end(), static_cast<int64>(key)) != except.end();
  };
  string except_text = "{";
  for (auto key : except) {
    except_text += (except_text.size() > 1 ? "," : "") + hex(static_cast<uint64>(key));
  }
  except_text += "}";
  baseline(dropped && excepts(Ks) && !excepts(K0),
           "C6: B's first auth.dropTempAuthKeys after A's close, before B grows, keeps K_s and drops K_0 of the "
           "session #0, which nothing continues: except " +
               except_text);
  if (continue_sessions) {
    fix(excepts(K1) && excepts(K2), "C6: it keeps K_1 and K_2 of the handed over sessions, before B uses them");
  } else {
    today(!excepts(K1) && !excepts(K2), "C7: it drops K_1 and K_2, which B uses after it grows");
  }

  auto t_resize = now();
  driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
  bool grown = driver.wait(
      [&] {
        return !opened_sessions(continue_sessions ? K1 : K1X, t_resize).empty() &&
               !opened_sessions(K2, t_resize).empty();
      },
      10);
  driver.pump(1.0);
  send_queries(driver, *b, 9);  // the first query on each session after the resize
  driver.pump(2.0);
  auto b1 = opened_sessions(K1, t_resize);
  auto b2 = opened_sessions(K2, t_resize);
  if (continue_sessions) {
    fix(grown && continued_sessions(K1, t_resize) == std::set<uint64>{S1} &&
            continued_sessions(K2, t_resize) == std::set<uint64>{S2} && generated_sessions(K1, t_resize).empty() &&
            generated_sessions(K2, t_resize).empty(),
        "B grew to 3 main sessions and continued S_1 and S_2");
    fix(log_with("Continue session_id " + str(S1) + " of temp auth key " + str(K1), t_resize).size() == 1 &&
            log_with("instead of temp auth key " + str(K1X), t_resize).size() == 1,
        "C8: B's session #1 adopted A's key K_1 instead of K_1x of its copy of the database");
    auto queries1 = server->queries(K1, S1, t_resize);
    bool init = !queries1.empty() && std::find(queries1[0].chain.begin(), queries1[0].chain.end(), "initConnection") !=
                                         queries1[0].chain.end();
    fix(init, "C8: B's first query on the adopted key initializes the connection again (" +
                  (queries1.empty() ? string("no query") : queries1[0].name) + ")");
    fix(server->events("new_session", S1, t_resize).empty() && server->events("new_session", S2, t_resize).empty(),
        "C2: no new_session_created for S_1 and S_2");
    auto attach1 = server->events("attach", S1, t_resize);
    auto attach2 = server->events("attach", S2, t_resize);
    fix(attach1.size() == 1 && attach2.size() == 1 && attach2[0].value >= 4,
        "C2: S_1 and S_2 came back on B's connections, and the fake DC re-sent their unacknowledged messages, " +
            td::to_string(attach2.empty() ? 0 : attach2[0].value) + " of S_2");
    fix(!attach2.empty() && attach2[0].msg_id > a_last2,
        "C2: B's first msg_id on S_2 " + hex(attach2.empty() ? 0 : attach2[0].msg_id) + " is above A's last " +
            hex(a_last2) + ", which ran 20 s ahead of the clock");
    fix(server->session(K2, S2).last_seq_no >= a_seq2, "C2: B's seq_no on S_2 " +
                                                           td::to_string(server->session(K2, S2).last_seq_no) +
                                                           " is at least A's last " + td::to_string(a_seq2));
    fix(driver.callback_query_count(b->client, 2002) == 1 && queries(2002) == 1,
        "C1: B received Q2, which was queued for S_2, once");
    fix(driver.new_message_count(b->client, 12) == 1 && messages(12) == 1,
        "C1: B received M2, which getDifference omitted, once");
    fix(driver.callback_query_count(a.client, 1000) == 1 && driver.callback_query_count(b->client, 1000) == 0,
        "C3, P1: B didn't receive Q0 again: A received it, but didn't acknowledge it, so the server re-sent it in S_1, "
        "whose continuation drops the msg_id, which A received (the duplicate checkers of A's session, td-patch 0008)");
    fix(messages(10) == 2 && driver.new_message_count(b->client, 10) == 1,
        "C3: B received M0 once, from its getDifference, as A did from its push: the instances deliver what they "
        "receive, the server removes duplicates of the instances");
    fix(driver.new_message_count(b->client, 15) == 1 &&
            log_with("Deliver skipped updateNewMessage with server message 15 in a private chat", t_resize).size() == 1,
        "W5: B received M5, which the server re-sent in the continued S_2 with a PTS up to the start of the last "
        "getDifference, once: td-patch 0005 decides it by its identity");
    fix(queries(2003) == 1 && driver.callback_query_count(b->client, 2003) == 1 &&
            log_with("updates without a sequence of a container with seq 1-1, which a getDifference passed, ", t_resize)
                    .size() == 1,
        "W6: B received Q2s of the container with the old seq 1, which the server re-sent in the continued S_2, once: "
        "td-patch 0008 processes the updates without a sequence of an old container, which the instance never received");
  } else {
    b1 = opened_sessions(K1X, t_resize);  // the key of B's copy of the database
    today(grown && b1.size() == 1 && b2.size() == 1 && b1.count(S1) == 0 && b2.count(S2) == 0 &&
              continued_sessions(K1X, t_resize).empty() && continued_sessions(K2, t_resize).empty(),
          "C7: B grew to 3 main sessions with new session_ids " + ids(b1) + " on K_1x and " + ids(b2) + " on K_2");
    today(server->events("new_session", first_of(b1), t_resize).size() == 1 &&
              server->events("new_session", first_of(b2), t_resize).size() == 1,
          "C7: the fake DC answered both new sessions with new_session_created");
    today(queries(2002) == 0, "C7: Q2 is lost");
    today(messages(12) == 0, "C7: M2 is lost in the omit mode");
    today(driver.callback_query_count(b->client, 1000) == 0, "C7: B didn't receive Q0, which A processed");
    today(messages(15) == 0, "C7: M5 is lost in the abandoned S_2");
    today(queries(2003) == 0, "C7: Q2s is lost in the abandoned S_2");
  }
  baseline(driver.new_message_count(b->client, 13) == 1 && messages(13) == 1, "M3 reached B once");
  baseline(driver.new_message_count(b->client, 17) == 1,
           "M7, queued for S_0, which nothing continues, reached B through getDifference after the growth");
  baseline(queries(7007) == 0,
           "Q7, queued for S_0, is lost: without xrelease_first_main_session nothing continues the session #0");
  baseline(server->events("bad_msg").empty(),
           "the fake DC accepted every msg_id and seq_no: " + td::to_string(server->events("bad_msg").size()) +
               " bad_msg_notification");
  check_no_duplicate(*server, label.c_str());
  baseline(session_errors(log_since) == 0, "TDLib logged no session error");

  auto t_b_close = now();
  close_instance(driver, *b);
  auto lines1b = close_lines(S1, t_b_close);
  if (continue_sessions) {
    auto repeated = lines1b.empty() ? -1 : number_before(lines1b[0], " repeated");
    fix(lines1b.size() == 1 && lines1b[0].find("Close continued main session_id " + str(S1)) != string::npos &&
            repeated >= 2 && close_lines(S2, t_b_close).size() == 1 && close_lines(Ss, t_b_close).size() == 1,
        "level 1: B's lines about the continued S_s, S_1 and S_2; S_1 dropped " + td::to_string(repeated) +
            " repeated updates, at least Q0 and M0, which A received");
    if (!lines1b.empty()) {
      std::printf("  %s\n", lines1b[0].c_str());
    }
    fix(log_with("Hand over session_id", log_since).size() == log_with("Continue session_id", log_since).size() + 3,
        "'Hand over' lines: 3 of A (S_s, S_1, S_2) and 3 of B's close, 'Continue' lines: 3");
  } else {
    today(log_with("Continue session_id", log_since).empty() && log_with("Hand over session_id", log_since).empty(),
          "C7: no 'Hand over' and no 'Continue' line");
  }
  print_events(*server);
  dc.stop();
}

// C5 and C9: the server forgot S_1, and a strict server refuses S_2
void run_forgotten_and_refused(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 2;
  const uint64 K1 = tmp_key(1, bot).id;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("C5 the server forgot S_1; C9 a strict server answers every message of S_2 with bad_msg 32\n");
  auto a_run = start_three(driver, *server, work_dir + "/c5-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  auto S1 = a_run.s[1];
  auto S2 = a_run.s[2];
  std::set<uint64> a_sessions{a_run.s[0], S1, S2};
  auto prepared = prepare(driver, *server, a);
  cut(driver, a, work_dir + "/c5-b");
  auto b = open_instance(driver, *server, work_dir + "/c5-b", false, start_options(true, true), bot);
  driver.pump(1.0);
  bool off = set_network(driver, a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
  auto q5 = dc.push_to_session(K1, S1, server->callback_query(5005));
  auto m5 = dc.push_to_session(K1, S1, server->new_message(15, false));
  auto t_close = now();
  close_instance(driver, a);
  baseline(a_run.ok && prepared.ready != 0 && b->ready && off && q5 != 0 && m5 != 0 &&
               handed_over_sessions(K1, t_close).size() == 1 && handed_over_sessions(K2, t_close).size() == 1,
           "A handed over S_1 and S_2 after Q5 and M5 were queued for S_1");
  auto forgotten = dc.forget_session(K1, S1);
  dc.reject_session(K2, S2, 32);
  auto t_resize = now();
  driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
  driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
  string anew = "Continued session_id " + str(S1) + " was created anew by the server";
  string give_up = "Give up continued session_id " + str(S2) + " after 3 refused messages";
  bool created_anew = driver.wait([&] { return !log_with(anew, t_resize).empty(); }, 10);
  bool gave_up = driver.wait([&] { return !log_with(give_up, t_resize).empty(); }, 40);
  auto t_give_up = now();
  bool renewed = driver.wait([&] { return !generated_sessions(K2, t_resize).empty(); }, 10);
  auto new2 = first_of(generated_sessions(K2, t_resize));
  // TDLib delays the next connection after connection errors
  renewed &= driver.wait([&] { return !server->events("new_session", new2, t_resize).empty(); }, 30);
  driver.pump(1.0);
  fix(forgotten >= 2 && continued_sessions(K1, t_resize) == std::set<uint64>{S1} && created_anew &&
          log_with(anew, t_resize).size() == 1 && server->events("new_session", S1, t_resize).size() == 1,
      "C5: B continued S_1, which the server had forgotten with Q5 and M5, got new_session_created and logged '" +
          anew + "'");
  fix(driver.new_message_count(b->client, 15) == 1,
      "C5: B received M5 once through getDifference after new_session_created");
  fix(driver.callback_query_count(0, 5005) == 0, "C5: Q5 is lost with the forgotten session (documented limit)");
  fix(gave_up && log_with("Give up continued session_id", t_resize).size() == 1 &&
          server->events("bad_msg", S2, t_resize).size() >= 3,
      "C9: B continued S_2, the server refused it with bad_msg_notification 32 " +
          td::to_string(server->events("bad_msg", S2, t_resize).size()) + " times, and B logged '" + give_up + "'");
  fix(renewed && new2 != 0 && new2 != S2 && server->events("new_session", new2, t_resize).size() == 1,
      "C9: then B's session #2 opened a new session_id " + hex(new2) + ", which got new_session_created");
  auto m6 = dc.push_to_session(K2, new2, server->new_message(16, false));
  bool got6 = driver.wait([&] { return driver.new_message_count(b->client, 16) == 1; }, 10);
  fix(m6 != 0 && got6, "C9: the new session works: B received M6 pushed to it");
  auto lines2 = close_lines(S2, t_resize);
  fix(lines2.size() == 1 && lines2[0].find("Close continued main session_id " + str(S2)) != string::npos &&
          lines2[0].find(" after failure: ") != string::npos,
      "level 1: B logged the line about the continued S_2, which failed");
  fix(handed_over_sessions(K2, t_give_up).empty(), "C11: the failed S_2 wasn't handed over");
  check_no_duplicate(*server, "C5");
  dc.reject_session(K2, S2, 0);
  close_instance(driver, *b);
  print_events(*server);
  dc.stop();
}

}  // namespace
namespace td {
void test_shift_handed_over_clock(double seconds);  // handover/0090-test-only-hold-hooks.patch (Session.cpp)
}  // namespace td
namespace {

// the number of the records in the table of the sessions, which closed instances of all bots handed over
int handed_over_record_count() {
  auto from = log_size();
  td::test_shift_handed_over_clock(0);
  std::lock_guard<std::mutex> guard(log_mutex);
  for (size_t i = from; i < log_lines.size(); i++) {
    auto &text = log_lines[i].text;
    auto end = text.find(" records", 0);
    auto begin = text.find("because of a test hook: ");
    if (begin != string::npos && end != string::npos) {
      begin += std::strlen("because of a test hook: ");
      return td::to_integer<int>(text.substr(begin, end - begin));
    }
  }
  return -1;
}

// C9b: a strict server refuses the continued S_2 at once with bad_msg_notification 17, so that its Session fails, and
// its replacement with the same name is created: the table gives the session to one Session only, so the replacement
// opens a new session_id; the records of S_1 and S_2 are erased, when B continues them, and the ones of other bots stay
void run_refused_at_once(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 9;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("C9b a strict server refuses the continued S_2 at once with bad_msg_notification 17\n");
  auto a_run = start_three(driver, *server, work_dir + "/c9b-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  auto S2 = a_run.s[2];
  auto prepared = prepare(driver, *server, a);
  cut(driver, a, work_dir + "/c9b-b");
  auto b = open_instance(driver, *server, work_dir + "/c9b-b", false, start_options(true, true), bot);
  driver.pump(1.0);
  auto t_close = now();
  close_instance(driver, a);
  baseline(a_run.ok && prepared.ready != 0 && b->ready && handed_over_sessions(K2, t_close) == std::set<uint64>{S2},
           "A handed over S_2");
  dc.reject_session(K2, S2, 17);
  auto record_count = handed_over_record_count();
  auto t_resize = now();
  driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
  driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
  bool failed = driver.wait([&] { return !log_with("MessageId is too high", t_resize).empty(); }, 10);
  bool renewed = driver.wait([&] { return !generated_sessions(K2, t_resize).empty(); }, 10);
  auto new2 = first_of(generated_sessions(K2, t_resize));
  renewed &= driver.wait([&] { return !server->events("new_session", new2, t_resize).empty(); }, 10);
  driver.pump(1.0);
  fix(failed && continued_sessions(K2, t_resize) == std::set<uint64>{S2} &&
          log_with("Continue session_id " + str(S2), t_resize).size() == 1 &&
          server->events("bad_msg", S2, t_resize).size() >= 1,
      "C9b: B continued S_2 once, and the server refused it with bad_msg_notification 17 " +
          td::to_string(server->events("bad_msg", S2, t_resize).size()) + " times");
  fix(renewed && new2 != 0 && new2 != S2 && generated_sessions(K2, t_resize).size() == 1 &&
          log_with("Don't continue session_id " + str(S2), t_resize).empty(),
      "C9b: the replacement of the failed session opened a new session_id " + hex(new2) +
          " without considering S_2 again: the table gives a session to one Session only");
  fix(handed_over_sessions(K2, t_resize).empty(), "C11: the failed continued S_2 wasn't handed over");
  auto left_record_count = handed_over_record_count();
  fix(record_count > 1 && left_record_count == record_count - 2,
      "C9b: only the records of S_1 and S_2 were erased, when B continued them: " + td::to_string(record_count) +
          " records before, " + td::to_string(left_record_count) + " after");
  auto m9 = dc.push_to_session(K2, new2, server->new_message(19, false));
  bool got9 = driver.wait([&] { return driver.new_message_count(b->client, 19) == 1; }, 10);
  fix(m9 != 0 && got9, "C9b: the new session works: B received M9 pushed to it");
  check_no_duplicate(*server, "C9b");
  dc.reject_session(K2, S2, 0);
  close_instance(driver, *b);
  dc.stop();
}

// C13: the server sends again a big answer to a query of the closed Session in the continued session; B acknowledges it
// and keeps the session, instead of closing the connection for "Too many dropped packets" on every connection
void run_big_answer(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 10;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("C13 the server sends a big answer to a query of A again in a continued session\n");
  auto a_run = start_three(driver, *server, work_dir + "/c13-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  auto prepared = prepare(driver, *server, a);
  cut(driver, a, work_dir + "/c13-b");
  auto b = open_instance(driver, *server, work_dir + "/c13-b", false, start_options(true, true), bot);
  driver.pump(1.0);
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name = "bots.setBotCommands";
  }
  send_queries(driver, a, 6);  // the queries spread over A's main sessions and are never answered
  auto t_close = now();
  close_instance(driver, a);
  vector<WireMessage> held;
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name.clear();
    held = server->held;
  }
  // a big answer to each held query of S_1 and S_2, queued for the session, which has no connection now
  std::set<uint64> answered_sessions;
  std::set<uint64> keys;
  size_t answer_count = 0;
  const string big_answer = Tl().i32(0x1cb5c415).i32(0).raw(string(300 * 1024, '\0')).s;  // more than 256 KiB
  auto t_answer = now();
  for (auto &m : held) {
    for (int i = 1; i <= 2; i++) {
      if (m.key_id == tmp_key(i, bot).id && m.session_id == a_run.s[i] &&
          handed_over_sessions(m.key_id, t_close).count(m.session_id) != 0 &&
          dc.send_result_to_session(m.session_id, m.msg_id, big_answer)) {
        answered_sessions.insert(m.session_id);
        keys.insert(m.key_id);
        answer_count++;
      }
    }
  }
  std::set<uint64> queued_answers;
  for (auto session_id : answered_sessions) {
    for (auto &event : server->events("queue", session_id, t_answer)) {
      queued_answers.insert(event.msg_id);
    }
  }
  baseline(a_run.ok && prepared.ready != 0 && b->ready && !answered_sessions.empty() &&
               queued_answers.size() == answer_count,
           "A handed over its sessions with " + td::to_string(held.size()) +
               " unanswered queries; a 300 KiB answer is " +
               "queued for each one of S_1 and S_2: " + td::to_string(answer_count) + " in " + ids(answered_sessions));
  auto t_resize = now();
  driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
  driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
  auto acknowledged = [&] {
    for (auto session_id : answered_sessions) {
      for (auto key_id : keys) {
        for (auto msg_id : server->session(key_id, session_id).unacked) {
          if (queued_answers.count(msg_id) != 0) {
            return false;
          }
        }
      }
    }
    return true;
  };
  bool acked = driver.wait(acknowledged, 15);
  driver.pump(2.0);
  std::set<uint64> continued;
  for (auto key_id : keys) {
    for (auto session_id : continued_sessions(key_id, t_resize)) {
      continued.insert(session_id);
    }
  }
  size_t attaches = 0;
  for (auto session_id : answered_sessions) {
    attaches += server->events("attach", session_id, t_resize).size();
  }
  fix(continued == answered_sessions && acked && attaches == answered_sessions.size(),
      "C13: B continued " + ids(continued) + ", received the big answers once and acknowledged them (" +
          td::to_string(attaches) + " connections of the sessions)");
  fix(log_with("Too many dropped packets", t_resize).empty() && log_with("Give up continued", t_resize).empty() &&
          session_errors(t_resize) == 0,
      "C13: no \"Too many dropped packets\", no \"Give up continued session_id\" and no session error");
  auto S = first_of(answered_sessions);
  auto K = S == a_run.s[1] ? tmp_key(1, bot).id : tmp_key(2, bot).id;
  auto m13 = dc.push_to_session(K, S, server->new_message(23, false));
  bool got13 = driver.wait([&] { return driver.new_message_count(b->client, 23) == 1; }, 10);
  fix(m13 != 0 && got13, "C13: the continued session works: B received M13 pushed to it");
  check_no_duplicate(*server, "C13");
  close_instance(driver, *b);
  dc.stop();
}

// ---------------------------------------------------------------- the main session #0 at the cut (report RC2, step 2)
// The hold point of handover/0090-test-only-hold-hooks.patch: while the option is set, the release of #0 waits before
// the session is told to close; clearing the option is the event, which lets it go on
void hold_release(Driver &driver, Instance &instance, bool is_held) {
  driver.call(instance.client, set_option({"xtest_hold_first_main_session_release", is_held ? 'b' : 'e'}));
}

td_api::object_ptr<td_api::setOption> set_integer_option(const string &name, int64 value) {
  return td_api::make_object<td_api::setOption>(name, td_api::make_object<td_api::optionValueInteger>(value));
}

bool is_ok(const td_api::object_ptr<td_api::Object> &result) {
  return result != nullptr && result->get_id() == td_api::ok::ID;
}
string describe(const td_api::object_ptr<td_api::Object> &result) {
  if (result == nullptr) {
    return "no answer";
  }
  if (result->get_id() == td_api::error::ID) {
    return "error " + static_cast<const td_api::error &>(*result).message_;
  }
  return result->get_id() == td_api::ok::ID ? "ok" : "an answer";
}

// a request, which the instance sends to the main DC and which the fake DC answers with an error at once
uint64 send_barrier_query(Driver &driver, Instance &instance) {
  return driver.send(instance.client, td_api::make_object<td_api::getCommands>(nullptr, string()));
}

// the pause of the server: xfirst_main_session, then the fact xfirst_main_session_idle; returns its time or 0
double exclude_first_session(Driver &driver, Instance &instance) {
  auto since = now();
  if (!is_ok(driver.call(instance.client, set_option({"xfirst_main_session", 'b'})))) {
    return 0;
  }
  return driver.wait_option_true(instance.client, "xfirst_main_session_idle", since, 10);
}

// the end of the cut: the database is saved and copied for the next instance
void copy_database(Driver &driver, Instance &from, const string &to_dir) {
  driver.call(from.client, td_api::make_object<td_api::setDatabaseEncryptionKey>(string()));
  td::rmrf(to_dir).ignore();
  td::mkpath(to_dir + "/").ensure();
  td::write_file(to_dir + "/td.binlog", td::read_file_str(from.dir + "/td.binlog").move_as_ok()).ensure();
}

// W23 (report RC2, P6 and 4.12 p. 3): the table keeps handed over sessions by events, not by time. The test moves the
// clock of the table by 11 seconds, past the former limit of 10 seconds (test_shift_handed_over_clock of handover/0090:
// an event of the test, not a wait), and makes another bot run the code, which dropped old sessions of the table: its
// watchdog syncs its keys, and it closes and hands over sessions.
// Then B continues the released S_0 of A without a new key, and its watchdog keeps K_1 and K_2 of the sessions, which
// it continues later; B closes before it grows, as a failed successor, and B', the second attempt, continues S_0 from
// B and S_1 and S_2 from A (W23b). Level 2: an update, which can't be parsed, in the line about the session.

void run_w23(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 3;
  const uint64 K0 = tmp_key(0, bot).id;
  const uint64 K1 = tmp_key(1, bot).id;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("W23 the clock of the table of handed over sessions moves 11 seconds; level 2: an update, which can't "
              "be parsed\n");
  auto a_run = start_three(driver, *server, work_dir + "/w23-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  // level 2: an update, which can't be parsed, makes the instance of a bot recreate its sessions (Td::on_update)
  auto t_junk = now();
  dc.push_to_session(K0, a_run.s[0], Tl().i32(0x0badf00d).i32(0).s);
  bool recreated = driver.wait([&] { return !generated_sessions(K2, t_junk).empty(); }, 10);
  driver.pump(1.0);
  auto lines0 = close_lines(a_run.s[0], t_junk);
  baseline(recreated && log_with("Failed to fetch update", t_junk).size() == 1 && lines0.size() == 1 &&
               lines0[0].find(" after an unparsed update: ") != string::npos &&
               number_before(lines0[0], " unparsed,") == 1 && close_lines(a_run.s[1], t_junk).empty(),
           "level 2: the line about S_0, which an update, that couldn't be parsed, closed, counts 1 unparsed update");
  if (!lines0.empty()) {
    std::printf("  %s\n", lines0[0].c_str());
  }
  send_queries(driver, a, 9);
  auto S0 = first_of(generated_sessions(K0, t_junk));
  auto S1 = first_of(generated_sessions(K1, t_junk));
  auto S2 = first_of(generated_sessions(K2, t_junk));
  bool idle = exclude_first_session(driver, a) != 0;
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));
  auto t_rel = now();
  auto released = driver.call(a.client, set_option({"xrelease_first_main_session", 'b'}));
  copy_database(driver, a, work_dir + "/w23-b");
  auto t_close = now();
  close_instance(driver, a);
  baseline(idle && is_ok(released) && handed_over_sessions(K0, t_rel) == std::set<uint64>{S0} &&
               handed_over_sessions(K1, t_close) == std::set<uint64>{S1} &&
               handed_over_sessions(K2, t_close) == std::set<uint64>{S2},
           "A released S_0 at the cut and handed over S_1 and S_2 at its close");

  // the clock of the table moves past the former limit of 10 seconds, and another bot runs the code, which dropped
  // sessions after 10 s
  struct ClockShift {
    ~ClockShift() {
      td::test_shift_handed_over_clock(0);
    }
  } clock_shift;
  td::test_shift_handed_over_clock(11);
  const int bot_x = 13;
  auto server_x = create_server(rsa, fingerprint, bot_x);
  auto t_x = now();
  auto x_run = start_three(driver, *server_x, work_dir + "/w23-x", true, start_options(false, true), bot_x);
  bool x_synced = driver.wait([&] { return !server_x->drops(t_x).empty(); }, 10);
  auto t_x_close = now();
  close_instance(driver, *x_run.instance);
  baseline(x_run.ok && x_synced && handed_over_sessions(tmp_key(1, bot_x).id, t_x_close).size() == 1,
           "W23: during the hold another bot synced its temporary keys and handed over its sessions, which dropped "
           "sessions of the table older than 10 s before");
  server_x->dc->stop();

  auto t_b = now();
  auto b = open_instance(driver, *server, work_dir + "/w23-b", false, start_options(true, true), bot);
  bool continued0 = driver.wait([&] { return continued_sessions(K0, t_b) == std::set<uint64>{S0}; }, 10);
  driver.pump(1.0);
  fix(b->ready && continued0 && generated_sessions(K0, t_b).empty() && log_with("Don't continue", t_b).empty() &&
          server->answered_since("auth.bindTempAuthKey", t_b) == 0,
      "W23: B continued S_0, released before the clock of the table moved 11 s: no 'Don't continue', no new key");
  // the watchdog of B keeps the keys of the sessions, which it continues later
  auto t_keep = now();
  driver.call(b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
  bool dropped = driver.wait([&] { return !server->drops(t_keep).empty(); }, 8);
  vector<int64> except = dropped ? server->drops(t_keep)[0] : vector<int64>();
  auto excepts = [&](uint64 key) {
    return std::find(except.begin(), except.end(), static_cast<int64>(key)) != except.end();
  };
  fix(dropped && excepts(K0) && excepts(K1) && excepts(K2),
      "W23: B's auth.dropTempAuthKeys keeps K_0, and K_1 and K_2 of the sessions handed over before the clock of the "
      "table moved");

  // W23b: the second attempt: B closes before it grows, B' continues S_0 from B and S_1 and S_2 from A
  auto t_b_close = now();
  close_instance(driver, *b);
  baseline(handed_over_sessions(K0, t_b_close) == std::set<uint64>{S0}, "B handed over S_0 at its close");
  auto t_b2 = now();
  auto b2 = open_instance(driver, *server, work_dir + "/w23-b", false, start_options(true, true), bot);
  driver.wait([&] { return continued_sessions(K0, t_b2) == std::set<uint64>{S0}; }, 10);
  auto t_resize = now();
  driver.call(b2->client, set_option({"xsingle_main_session", 'e'}));
  bool grown = driver.wait(
      [&] {
        return continued_sessions(K1, t_resize) == std::set<uint64>{S1} &&
               continued_sessions(K2, t_resize) == std::set<uint64>{S2};
      },
      10);
  driver.pump(1.0);
  fix(b2->ready && grown && continued_sessions(K0, t_b2) == std::set<uint64>{S0} &&
          generated_sessions(K0, t_b2).empty() && generated_sessions(K1, t_resize).empty() &&
          generated_sessions(K2, t_resize).empty() && log_with("Don't continue", t_b).empty() &&
          server->answered_since("auth.bindTempAuthKey", t_b) == 0,
      "W23b: B' continued S_0 and, after it grew, S_1 and S_2 handed over before the clock of the table moved: no "
      "new session, no new key");
  baseline(server->events("new_session", S0, t_b).empty() && server->events("new_session", S1, t_b).empty() &&
               server->events("new_session", S2, t_b).empty() && session_errors(t_b) == 0,
           "no new_session_created for S_0-S_2; no session error");
  check_no_duplicate(*server, "W23");
  close_instance(driver, *b2);
  dc.stop();
}

// C10: the successor grows while the old instance is alive and offline, which reconnects its sessions later
void run_early(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 4;
  const uint64 K1 = tmp_key(1, bot).id;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("C10 the successor grows while the old instance is alive and offline; then the old one reconnects\n");
  // C10a
  auto a_run = start_three(driver, *server, work_dir + "/c10-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  std::set<uint64> a_sessions{a_run.s[0], a_run.s[1], a_run.s[2]};
  auto prepared = prepare(driver, *server, a);
  cut(driver, a, work_dir + "/c10-b");
  auto b = open_instance(driver, *server, work_dir + "/c10-b", false, start_options(true, true), bot);
  driver.pump(1.0);
  bool off = set_network(driver, a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
  auto t_resize = now();
  driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
  bool grown =
      driver.wait([&] { return !opened_sessions(K1, t_resize).empty() && !opened_sessions(K2, t_resize).empty(); }, 10);
  driver.pump(1.0);
  auto b1 = generated_sessions(K1, t_resize);
  auto b2 = generated_sessions(K2, t_resize);
  fix(prepared.ready != 0 && off && grown && continued_sessions(K1, t_resize).empty() &&
          continued_sessions(K2, t_resize).empty() && b1.size() == 1 && b2.size() == 1 && b1.count(a_run.s[1]) == 0 &&
          b2.count(a_run.s[2]) == 0,
      "B grew while A was alive: no session of A was handed over, so B opened new session_ids");
  auto t_on = now();
  bool on = set_network(driver, a, true);
  bool reattached = driver.wait(
      [&] {
        return !server->events("attach", a_run.s[1], t_on).empty() &&
               !server->events("attach", a_run.s[2], t_on).empty();
      },
      10);
  driver.pump(1.0);
  baseline(on && reattached, "A came back online and reconnected S_1 and S_2");
  auto t_close = now();
  close_instance(driver, a);
  fix(log_with("Hand over session_id", t_close).empty(),
      "A handed over nothing at its close: B's sessions with the same names run");
  check_no_duplicate(*server, "C10");
  close_instance(driver, *b);
  dc.stop();

  // C10b: A closes with its network on, and B grows as soon as A handed over S_1, while A still closes
  const int bot2 = 8;
  const uint64 L1 = tmp_key(1, bot2).id;
  auto server2 = create_server(rsa, fingerprint, bot2);
  std::printf("C10b A closes with its network on, and B grows at once after A handed over S_1\n");
  auto a2_run = start_three(driver, *server2, work_dir + "/c10b-a", true, start_options(false, true), bot2);
  auto &a2 = *a2_run.instance;
  auto prepared2 = prepare(driver, *server2, a2);
  cut(driver, a2, work_dir + "/c10b-b");
  auto bb = open_instance(driver, *server2, work_dir + "/c10b-b", false, start_options(true, true), bot2);
  driver.pump(1.0);
  auto t_close2 = now();
  a2.closed = true;
  driver.send(a2.client, td_api::make_object<td_api::close>());
  string hand_over1 = "Hand over session_id " + str(a2_run.s[1]);
  bool handed_over1 = driver.wait([&] { return !log_with(hand_over1, t_close2).empty(); }, 10);
  auto t_resize2 = now();
  driver.send(bb->client, set_option({"xsingle_main_session", 'e'}));
  bool a2_closed = driver.wait_auth_state(a2.client, td_api::authorizationStateClosed::ID, 15);
  bool grown2 = driver.wait([&] { return !opened_sessions(L1, t_resize2).empty(); }, 10);
  driver.pump(1.0);
  baseline(prepared2.ready != 0 && bb->ready && handed_over1 && a2_closed && grown2,
           "A closed with its network on, and B grew as soon as A had handed over S_1");
  fix(continued_sessions(L1, t_resize2) == std::set<uint64>{a2_run.s[1]} &&
          server2->events("attach", a2_run.s[1], t_close2).size() == 1,
      "C10b: B continued S_1, which A had closed before it handed it over");
  check_no_duplicate(*server2, "C10b");
  close_instance(driver, *bb);
  server2->dc->stop();
}

// C11: the session, which prepares the key of the successor, fails after the bind
void run_failed(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 5;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("C11 the session preparing the key of the successor fails after the bind; it isn't handed over\n");
  auto a_run = start_three(driver, *server, work_dir + "/c11-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  server->fail_first_bind = true;
  auto t_prep = now();
  auto prepared = prepare(driver, *server, a);
  auto Ks = prepared.key_id;
  auto Sf = prepared.session_id;
  baseline(prepared.ready != 0 && Ks != 0 && Sf != 0 && log_with("MessageId is too high", t_prep).size() >= 1,
           "the session " + hex(Sf) + ", which bound K_s, failed with bad_msg_notification 17, and the key is ready");
  fix(log_with("Hand over session_id " + str(Sf), t_prep).empty(), "C11: the failed session wasn't handed over");
  auto lines = close_lines(Sf, t_prep);
  fix(lines.size() == 1 && lines[0].find(" after failure: ") != string::npos,
      "level 1: the line about the failed session");
  cut(driver, a, work_dir + "/c11-b");
  auto t_b = now();
  auto b = open_instance(driver, *server, work_dir + "/c11-b", false, start_options(true, true), bot);
  driver.pump(1.0);
  fix(b->ready && continued_sessions(Ks, t_b).empty() && generated_sessions(Ks, t_b).size() == 1 &&
          generated_sessions(Ks, t_b).count(Sf) == 0,
      "C11: B's main session opened a new session_id on K_s instead of continuing the failed session");
  check_no_duplicate(*server, "C11");
  close_instance(driver, a);
  close_instance(driver, *b);
  dc.stop();
}

// C12: two bots in one process, closed and started again, continue their own sessions only
void run_two_bots(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot_x = 6;
  const int bot_y = 7;
  auto server = create_server(rsa, fingerprint, bot_x);
  auto &dc = *server->dc;
  std::printf("C12 two bots in one process with the same names of sessions\n");
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    dc.add_key(main_key_id(dc_id, bot_y), "main", main_key(dc_id, bot_y));
  }
  for (auto &key : tmp_keys(N, bot_y)) {
    dc.add_key(key.id, "temp", key.key);
  }
  string dir_x = work_dir + "/c12-x";
  string dir_y = work_dir + "/c12-y";
  auto x = start_three(driver, *server, dir_x, true, start_options(false, true), bot_x);
  auto y = start_three(driver, *server, dir_y, true, start_options(false, true), bot_y);
  std::set<uint64> x_sessions{x.s[0], x.s[1], x.s[2]};
  std::set<uint64> y_sessions{y.s[0], y.s[1], y.s[2]};
  auto t_close = now();
  close_instance(driver, *x.instance);
  close_instance(driver, *y.instance);
  std::set<uint64> handed_over;  // of both bots
  for (auto session_id : handed_over_sessions(0, t_close)) {
    handed_over.insert(session_id);
  }
  std::set<uint64> all = x_sessions;
  all.insert(y_sessions.begin(), y_sessions.end());
  baseline(x.ok && y.ok && all.size() == 6 && handed_over == all,
           "bots X and Y ran 3 main sessions each and handed over all 6 at their close: X " + ids(x_sessions) + ", Y " +
               ids(y_sessions));
  auto t_start = now();
  auto y2 = start_three(driver, *server, dir_y, false, start_options(false, true), bot_y);
  auto x2 = start_three(driver, *server, dir_x, false, start_options(false, true), bot_x);
  std::set<uint64> x_continued;
  std::set<uint64> y_continued;
  for (int i = 0; i < 3; i++) {
    for (auto session_id : continued_sessions(tmp_key(i, bot_x).id, t_start)) {
      x_continued.insert(session_id);
    }
    for (auto session_id : continued_sessions(tmp_key(i, bot_y).id, t_start)) {
      y_continued.insert(session_id);
    }
  }
  fix(y2.ok && x2.ok && y_continued == y_sessions && x_continued == x_sessions,
      "C12: the new instance of Y continued Y's sessions " + ids(y_continued) + ", that of X X's " + ids(x_continued));
  bool attached = true;
  for (auto session_id : all) {
    attached &= server->events("attach", session_id, t_start).size() == 1 &&
                server->events("new_session", session_id, t_start).empty();
  }
  fix(attached, "C12: each of the 6 sessions came back once, without new_session_created");
  check_no_duplicate(*server, "C12");
  close_instance(driver, *x2.instance);
  close_instance(driver, *y2.instance);
  dc.stop();
}

// R0: A's main session #0 is handed over at the cut by facts and continued by B's #0: W11 (a query in flight on #0 at
// the start of the pause), W22 (the release answers after the session is published), W2 (a message parked on #0,
// whose PTS A's getDifference passed, reaches B), W25 (resize and use_pfs of A in the overlap)
void run_first_session(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 11;
  const uint64 K0 = tmp_key(0, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/r0-a";
  string dir_b = work_dir + "/r0-b";
  std::printf("R0 the main session #0 of A is released at the cut by facts, and B's #0 continues it\n");
  auto a_run = start_three(driver, *server, dir_a, true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  td::unique_ptr<Instance> b;
  auto S0 = a_run.s[0];
  auto S1 = a_run.s[1];
  std::set<uint64> a_sessions{a_run.s[0], a_run.s[1], a_run.s[2]};
  const string a_main0 = "SessionProxy:2:main#0";
  baseline(a_run.ok, "A runs main sessions S_0-S_2 on its saved keys: " + ids(a_sessions));
  send_queries(driver, a, 9);

  // W11: a query in flight on #0 at the start of the pause; the fact "#0 is idle" comes only after its answer
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name = "bots.setBotCommands";
    server->held.clear();
  }
  auto held_count = [&] {
    std::lock_guard<std::mutex> guard(server->mutex);
    return server->held.size();
  };
  for (int i = 0; i < 3; i++) {  // the sessions have no queries, so the three queries go to the three sessions
    auto commands = vector<td_api::object_ptr<td_api::botCommand>>();
    commands.push_back(td_api::make_object<td_api::botCommand>("h" + td::to_string(i), "held", false));
    driver.send(a.client, td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands)));
  }
  bool held3 = driver.wait([&] { return held_count() == 3; }, 10);
  std::set<uint64> held_sessions;
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    for (auto &m : server->held) {
      held_sessions.insert(m.session_id);
    }
  }
  baseline(held3 && held_sessions == a_sessions,
           "W11: a query is in flight on each of S_0-S_2 (the fake DC holds their answers): " + ids(held_sessions));
  auto t_ex = now();
  bool excluded = is_ok(driver.call(a.client, set_option({"xfirst_main_session", 'b'})));
  bool logged_ex = driver.wait(
      [&] { return !instance_lines(a.client, "", "Send no new queries to the first main session", t_ex).empty(); }, 10);
  // a query sent after the option can go only to S_1 or S_2; its answer comes after an idle fact reported before it
  auto barrier = send_barrier_query(driver, a);
  bool barrier_answered = driver.wait_response(barrier, 10) != nullptr;
  fix(excluded && logged_ex && barrier_answered &&
          driver.option_true_count(a.client, "xfirst_main_session_idle", t_ex) == 0,
      "W11: xfirst_main_session_idle isn't reported while the query on S_0 is in flight");
  fix(server->queries(K0, S0, t_ex).empty(), "W11: no new query went to S_0 after xfirst_main_session");
  // an event barrier: TDLib sends every update, which it sent before, before the answer to getOption
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  bool idle_before_answer = driver.option_true_count(a.client, "xfirst_main_session_idle", t_ex) != 0;
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name.clear();
    for (auto &m : server->held) {
      dc.send_result_to_session(m.session_id, m.msg_id, tl_bool_true());
    }
    server->held.clear();
  }
  auto t_idle = driver.wait_option_true(a.client, "xfirst_main_session_idle", t_ex, 10);
  fix(!idle_before_answer && t_idle != 0,
      "W11: xfirst_main_session_idle is reported only after the query on S_0 was answered, the fact which ends the "
      "pause");

  // W2: M43 (omitted by getDifference) has the PTS p, M44 the PTS p + 1: A receives M44 on S_1, fills the gap at p with
  // getDifference, which doesn't return M43, so A's PTS passes M43, which the server parks on S_0 after the release
  auto m43_push = server->new_message(43, true);
  auto m44 = dc.push_to_session(tmp_key(1, bot).id, S1, server->new_message(44, false));
  bool got44 = driver.wait([&] { return driver.new_message_count(a.client, 44) == 1; }, 10);
  driver.pump(0.5);
  baseline(m44 != 0 && got44 && driver.new_message_count(a.client, 43) == 0,
           "W2: A received M44 after a getDifference, which passed M43 without it");
  // A receives Q41 on S_0 and goes offline before it acknowledges it (the network-off of the cut)
  auto q41 = dc.push_to_session(K0, S0, server->callback_query(1041));
  bool got41 = driver.wait([&] { return driver.callback_query_count(a.client, 1041) == 1; }, 5);
  bool off = set_network(driver, a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
  auto unacked0 = server->session(K0, S0).unacked;
  baseline(got41 && off && std::count(unacked0.begin(), unacked0.end(), q41) == 1,
           "A received Q41 on S_0 and went offline before it acknowledged it");
  // the retire of the cut
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));

  // W22: the answer to xrelease_first_main_session comes after S_0 is closed and published
  hold_release(driver, a, true);
  auto t_rel = now();
  auto release = driver.send(a.client, set_option({"xrelease_first_main_session", 'b'}));
  bool held_release = driver.wait(
      [&] { return !instance_lines(a.client, "", "Hold the release of the first main session", t_rel).empty(); }, 10);
  // TDLib answers requests in order: an early answer to the release would come before the answer to getOption
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  fix(held_release && !driver.has_response(release) && handed_over_sessions(K0, t_rel).empty(),
      "W22, P5: while S_0 isn't published, the release isn't answered");
  hold_release(driver, a, false);
  auto released = driver.wait_response(release, 10);
  auto published = log_index({"Hand over session_id " + str(S0) + " of temp auth key " + str(K0),
                              "released by the running instance"});
  fix(is_ok(released) && published >= 0 && static_cast<size_t>(published) < driver.response_log_index(release),
      "W22: the release is answered (" + describe(released) +
          ") after the line 'Hand over session_id S_0 ..., released by the running instance'");
  auto lines0 = close_lines(S0, t_rel);
  fix(lines0.size() == 1 && lines0[0].find(" released by the running instance: received ") != string::npos,
      "level 1: the line about S_0 closed by the release");
  auto q40 = dc.push_to_session(K0, S0, server->callback_query(1040));
  auto m40 = dc.push_to_session(K0, S0, server->new_message(40, false));
  auto m43 = dc.push_to_session(K0, S0, m43_push);
  baseline(server->queued(S0, t_rel, {q40, m40, m43}) == 3, "Q40, M40 and M43 were queued for S_0 in the table");

  copy_database(driver, a, dir_b);
  // the commit: A's network is enabled again, A never connects S_0 again
  auto t_b = now();
  set_network(driver, a, true);
  b = open_instance(driver, *server, dir_b, false, start_options(true, true), bot);
  bool got_b = driver.wait(
      [&] {
        return driver.callback_query_count(b->client, 1040) == 1 && driver.new_message_count(b->client, 40) == 1 &&
               driver.new_message_count(b->client, 43) == 1;
      },
      10);
  driver.pump(1.0);
  fix(b->ready && continued_sessions(K0, t_b) == std::set<uint64>{S0} && generated_sessions(K0, t_b).empty() &&
          instance_lines(b->client, "", "Generate new session_id", t_b).empty(),
      "W22: B's main session #0 continued S_0 with A's key K_0: B logged no 'Generate new session_id'");
  fix(server->answered_since("auth.bindTempAuthKey", t_b) == 0, "W22: B bound no new key");
  auto attach0 = server->events("attach", S0, t_b);
  fix(server->events("new_session", S0, t_b).empty() && attach0.size() == 1 && attach0[0].value >= 4,
      "S_0 came back on B's connection without new_session_created, and the fake DC re-sent its " +
          td::to_string(attach0.empty() ? 0 : attach0[0].value) + " unacknowledged and queued messages there");
  fix(got_b && driver.callback_query_count(a.client, 1040) == 0 && driver.new_message_count(a.client, 40) == 0,
      "Q40 and M40, queued for S_0 after the release, reached B once");
  fix(driver.new_message_count(b->client, 43) == 1 && driver.new_message_count(a.client, 43) == 0,
      "W2: B received M43, which was parked on S_0 and whose PTS is up to the state of the cut, once: no rule "
      "'PTS up to the start' for the successor");
  fix(driver.callback_query_count(a.client, 1041) == 1 && driver.callback_query_count(b->client, 1041) == 0,
      "P1 on S_0: B didn't receive Q41 again, which A received, but didn't acknowledge: the continued S_0 drops it "
      "by its msg_id");

  // W25: A changes the number of its main sessions and use_pfs in the overlap; it never opens #0 again
  auto t_25 = now();
  driver.call(a.client, set_option({"xreserved_main_session_count", 'e'}));
  bool resized = driver.wait(
      [&] { return !instance_lines(a.client, "SessionProxy:2:main#3", "", t_25).empty(); }, 10);
  auto main_key_a = str(main_key_id(2, bot));
  auto t_pfs = now();
  driver.call(a.client, set_integer_option("xtest_session_count", 1));  // test-only 0006: use_pfs is off, 1 session
  bool pfs_off = driver.wait(
      [&] { return !instance_lines(a.client, "", "for auth key " + main_key_a + " for main DC2", t_pfs).empty(); }, 10);
  driver.wait_response(send_barrier_query(driver, a), 10);
  driver.pump(0.5);
  auto pfs_off_sessions = instance_lines(a.client, "", "for auth key " + main_key_a + " for main DC2", t_pfs).size();
  auto t_pfs2 = now();
  driver.call(a.client, set_option({"xtest_session_count", 'e'}));
  bool pfs_on = driver.wait(
      [&] { return !instance_lines(a.client, "SessionProxy:2:main#1", "", t_pfs2).empty(); }, 10);
  driver.wait_response(send_barrier_query(driver, a), 10);
  driver.pump(0.5);
  fix(resized && pfs_off && pfs_on && pfs_off_sessions == 1 && instance_lines(a.client, a_main0, "", t_rel).empty(),
      "W25, P10: A opened #3 after a resize, " + td::to_string(pfs_off_sessions) +
          " main session without use_pfs and #1-#3 with it again, but never #0 after its release");
  auto q42 = dc.push_to_session(K0, S0, server->callback_query(1042));
  bool got42 = driver.wait([&] { return driver.callback_query_count(b->client, 1042) == 1; }, 10);
  driver.pump(0.5);
  fix(q42 != 0 && got42 && driver.callback_query_count(a.client, 1042) == 0 &&
          server->events("attach", S0, t_b).size() == 1,
      "W25: B's continued S_0 is intact: Q42 pushed to it reached B once");
  check_no_duplicate(*server, "R0");
  baseline(server->events("bad_msg").empty(), "the fake DC accepted every msg_id and seq_no");
  close_instance(driver, a);
  close_instance(driver, *b);
  print_events(*server);
  dc.stop();
}

// R8 (W8): a cancel after the release: A's new #0 continues S_0, also when the cancel comes while the release is in
// flight
void run_release_cancel(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 12;
  const uint64 K0 = tmp_key(0, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("R8 a cancel after the release of #0: A's new #0 continues S_0\n");
  auto a_run = start_three(driver, *server, work_dir + "/r8-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  auto S0 = a_run.s[0];
  const string a_main0 = "SessionProxy:2:main#0";
  baseline(a_run.ok, "A runs main sessions S_0-S_2");
  send_queries(driver, a, 9);

  // a cancel while the release is in flight: no new #0 before S_0 is published
  bool idle1 = exclude_first_session(driver, a) != 0;
  auto q50 = dc.push_to_session(K0, S0, server->callback_query(1050));
  bool got50 = driver.wait([&] { return driver.callback_query_count(a.client, 1050) == 1; }, 5);
  hold_release(driver, a, true);
  auto t_rel = now();
  auto release = driver.send(a.client, set_option({"xrelease_first_main_session", 'b'}));
  bool held_release = driver.wait(
      [&] { return !instance_lines(a.client, "", "Hold the release of the first main session", t_rel).empty(); }, 10);
  driver.call(a.client, set_option({"xfirst_main_session", 'e'}));
  bool included = driver.wait(
      [&] { return !instance_lines(a.client, "", "Send queries to the first main session again", t_rel).empty(); }, 10);
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  fix(idle1 && q50 != 0 && got50 && held_release && included && instance_lines(a.client, a_main0, "", t_rel).empty(),
      "W8: a cancel during the release opened no new #0, while S_0 wasn't published");
  auto t_unhold = now();
  hold_release(driver, a, false);
  auto released = driver.wait_response(release, 10);
  bool continued = driver.wait([&] { return continued_sessions(K0, t_unhold) == std::set<uint64>{S0}; }, 10);
  driver.pump(1.0);
  fix(is_ok(released) && continued && generated_sessions(K0, t_unhold).empty() &&
          instance_lines(a.client, a_main0, "Continue session_id " + str(S0), t_unhold).size() == 1,
      "W8: the release was answered (" + describe(released) + "), and A's new #0 continued S_0");
  fix(driver.callback_query_count(a.client, 1050) == 1, "W8: A didn't receive Q50 again in its continued S_0");

  // a cancel after the release was answered: what the server queued for S_0 meanwhile reaches A's new #0
  bool idle2 = exclude_first_session(driver, a) != 0;
  auto t_rel2 = now();
  auto released2 = driver.call(a.client, set_option({"xrelease_first_main_session", 'b'}));
  auto q52 = dc.push_to_session(K0, S0, server->callback_query(1052));
  auto m52 = dc.push_to_session(K0, S0, server->new_message(52, false));
  bool queued52 = server->queued(S0, t_rel2, {q52, m52}) == 2;
  auto t_cancel = now();
  driver.call(a.client, set_option({"xfirst_main_session", 'e'}));
  bool got52 = driver.wait(
      [&] { return driver.callback_query_count(a.client, 1052) == 1 && driver.new_message_count(a.client, 52) == 1; },
      10);
  driver.pump(1.0);
  fix(idle2 && is_ok(released2) && queued52 && got52 && continued_sessions(K0, t_cancel) == std::set<uint64>{S0} &&
          generated_sessions(K0, t_cancel).empty() && server->events("new_session", S0, t_cancel).empty(),
      "W8: after a cancel A's new #0 continued S_0 and received Q52 and M52, queued while S_0 was released, once");
  check_no_duplicate(*server, "R8");
  close_instance(driver, a);
  print_events(*server);
  dc.stop();
}

}  // namespace

// the old instance with the relay of pushes and its cut, then the next instance from the copy of its database: the
// steps of the server in the scenarios of stage 5 (report RC2, 4.8)
struct Handover {
  td::unique_ptr<Instance> a;
  uint64 s[3] = {0, 0, 0};
  bool ok = false;
};

Handover start_relay_and_cut(Driver &driver, Server &server, const string &dir_a, const string &dir_b, int64 relay_id,
                             int bot) {
  Handover result;
  auto options_a = start_options(false, true);
  options_a.push_back({"xupdate_relay_id", 'i', relay_id});
  auto a_run = start_three(driver, server, dir_a, true, options_a, bot);
  result.a = std::move(a_run.instance);
  for (int i = 0; i < 3; i++) {
    result.s[i] = a_run.s[i];
  }
  auto &a = *result.a;
  std::set<uint64> a_sessions{result.s[0], result.s[1], result.s[2]};
  bool clean = is_ok(driver.call(a.client, set_option({"xrelay_updates", 'b'})));
  bool idle = exclude_first_session(driver, a) != 0;
  bool off = set_network(driver, a, false) && driver.wait([&] { return !server.any_live(a_sessions); }, 5);
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));
  bool released = is_ok(driver.call(a.client, set_option({"xrelease_first_main_session", 'b'})));
  copy_database(driver, a, dir_b);
  set_network(driver, a, true);
  result.ok = a_run.ok && clean && idle && off && released;
  return result;
}

td::unique_ptr<Instance> open_next_instance(Driver &driver, Server &server, const string &dir, int64 relay_id,
                                            int bot) {
  auto options = start_options(true, true);
  options.push_back({"xupdate_relay_id", 'i', relay_id});
  return open_instance(driver, server, dir, false, options, bot);
}

// R9 (report RC2, 4.8 rows 5 and 6, review findings E1 and E2): the next instance B fails before it is authorized,
// after it received M71 and Q72 on the continued S_0, and the old instance A is closed before the second attempt B'
// starts. B kept its saved update state at the cut state, so B' starts from it too; the journal of the relay is kept
// for B', which takes B's own copies of M71 and Q72 and delivers them, although its S_0 drops their repeats by
// msg_id.
void run_successor_failures(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 14;
  const int64 RELAY_ID = 7000014;
  const uint64 K0 = tmp_key(0, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/r9-a";
  string dir_b = work_dir + "/r9-b";
  std::printf("R9 the next instance fails before its authorization, the old one closes, the second attempt starts\n");
  auto h = start_relay_and_cut(driver, *server, dir_a, dir_b, RELAY_ID, bot);
  baseline(h.ok, "A started the relay, excluded and released #0, and its database was copied");
  auto &a = *h.a;
  auto S0 = h.s[0];
  auto t_b = now();
  auto b = open_next_instance(driver, *server, dir_b, RELAY_ID, bot);
  bool continued0 = driver.wait([&] { return continued_sessions(K0, t_b).count(S0) == 1; }, 10);
  auto m71 = dc.push_to_session(K0, S0, server->new_message(71, false));
  auto q72 = dc.push_to_session(K0, S0, server->callback_query(1072));
  bool got = driver.wait(
      [&] { return driver.new_message_count(b->client, 71) == 1 && driver.callback_query_count(b->client, 1072) == 1; },
      10);
  driver.pump(0.3);
  baseline(b->ready && continued0 && m71 != 0 && q72 != 0 && got,
           "B continued S_0 and received M71 and Q72 there, but isn't authorized: its Client never delivered them");
  auto keep_b = instance_lines(b->client, "", "Keep the saved update state with PTS ", t_b);
  fix(keep_b.size() == 1, "E1: B keeps its saved update state at the cut state until it is authorized: " +
                              (keep_b.empty() ? string("no line") : keep_b[0].substr(keep_b[0].find("Keep"))));
  bool b_closed = close_instance(driver, *b);
  auto t_a = now();
  bool a_closed = close_instance(driver, a);
  auto close_lines_a = instance_lines(a.client, "", "Erase the relay of updates of the bot at the close", t_a);
  fix(b_closed && a_closed && close_lines_a.empty(),
      "E2: the journal is kept at the close of A, because the failed B can have a second attempt");
  auto t_b2 = now();
  auto b2 = open_next_instance(driver, *server, dir_b, RELAY_ID, bot);
  bool got2 = driver.wait(
      [&] {
        return driver.new_message_count(b2->client, 71) == 1 && driver.callback_query_count(b2->client, 1072) == 1;
      },
      10);
  driver.pump(0.3);
  auto subscribed = instance_lines(b2->client, "", "Subscribe to the relay of updates of the bot: take ", t_b2);
  auto taken =
      subscribed.empty() ? 0 : parse_after(subscribed[0], "Subscribe to the relay of updates of the bot: take ");
  fix(b2->ready && taken >= 2,
      "E2: the second attempt took the copies of B after the close of A: " +
          (subscribed.empty() ? string("no line") : subscribed[0].substr(subscribed[0].find("take"))));
  fix(got2 && driver.new_message_count(b2->client, 71) == 1 && driver.callback_query_count(b2->client, 1072) == 1,
      "4.8 row 6: the second attempt delivered M71 and Q72, which the failed B received, once");
  auto keep_b2 = instance_lines(b2->client, "", "Keep the saved update state with PTS ", t_b2);
  auto pts = [](const vector<string> &lines) {
    return lines.empty() ? 0 : parse_after(lines[0], "Keep the saved update state with PTS ");
  };
  fix(!keep_b.empty() && pts(keep_b2) == pts(keep_b) && pts(keep_b) != 0,
      "E1: the second attempt starts from the cut state, PTS " + td::to_string(pts(keep_b)) + " and " +
          td::to_string(pts(keep_b2)) + ", not from the state of B after M71");
  // the authorization of the Client ends the cap and the journal of the instance
  auto t_auth = now();
  bool authorized = is_ok(driver.call(b2->client, set_option({"xsuccessor_authorized", 'b'})));
  auto saved = instance_lines(b2->client, "", "Save the update state with PTS ", t_auth);
  auto stopped = instance_lines(b2->client, "", "Stop copying the own pushes and erase the journal", t_auth);
  fix(authorized && saved.size() == 1 && stopped.size() == 1,
      "E1, S5: at its authorization B' saves its update state and stops its journal");
  // after the authorization B' publishes no copy of its own pushes anymore: Q75 on S_0 isn't counted at its close
  auto q75 = dc.push_to_session(K0, S0, server->callback_query(1075));
  bool got75 = driver.wait([&] { return driver.callback_query_count(b2->client, 1075) == 1; }, 10);
  driver.pump(0.3);
  close_instance(driver, *b2);
  auto relay_close = instance_lines(b2->client, "", "Close the relay of updates of the instance: ", t_auth);
  fix(q75 != 0 && got75 && relay_close.size() == 1 &&
          relay_close[0].find("instance: 0 copies of its pushes published") != string::npos,
      "S5: after its authorization B' copies no own push (Q75): " +
          (relay_close.empty() ? string("no line") : relay_close[0].substr(relay_close[0].find("Close the relay"))));
  check_no_duplicate(*server, "R9");
  print_events(*server);
  dc.stop();
}

// R9c and R9d (report RC2, 4.8 row 6, review finding E2): the old instance A is closed first, then the next instance B
// fails before its authorization. In R9c it fails before the server told it, that no second attempt comes, as when it
// fails before the server handled the close of A: the journal is kept, and the second attempt B', which gets
// xsuccessor_last_attempt at its start as from the server, takes the copies of M76 and Q77, which B received, and
// delivers them once; at the failure of B' the journal is erased. In R9d the server tells B, that it is the last
// attempt, after the close of A, as at the server's on_predecessor_closed: the journal is erased at the failure of B.
void run_failure_after_close(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir,
                             bool is_told_late) {
  const char *name = is_told_late ? "R9d" : "R9c";
  const int bot = is_told_late ? 19 : 18;
  const int64 RELAY_ID = 7000000 + bot;
  const uint64 K0 = tmp_key(0, bot).id;
  const int32 message_id = is_told_late ? 78 : 76;
  const int64 query_id = is_told_late ? 1079 : 1077;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/" + td::to_lower(td::Slice(name)) + "-a";
  string dir_b = work_dir + "/" + td::to_lower(td::Slice(name)) + "-b";
  std::printf("%s the old instance closes, then the next one fails before its authorization%s\n", name,
              is_told_late ? ", told that it is the last attempt" : "");
  auto h = start_relay_and_cut(driver, *server, dir_a, dir_b, RELAY_ID, bot);
  baseline(h.ok, "A started the relay, excluded and released #0, and its database was copied");
  auto &a = *h.a;
  auto S0 = h.s[0];
  auto t_b = now();
  auto b = open_next_instance(driver, *server, dir_b, RELAY_ID, bot);
  bool continued0 = driver.wait([&] { return continued_sessions(K0, t_b).count(S0) == 1; }, 10);
  auto m = dc.push_to_session(K0, S0, server->new_message(message_id, false));
  auto q = dc.push_to_session(K0, S0, server->callback_query(query_id));
  bool got = driver.wait(
      [&] {
        return driver.new_message_count(b->client, message_id) == 1 &&
               driver.callback_query_count(b->client, query_id) == 1;
      },
      10);
  driver.pump(0.3);
  baseline(b->ready && continued0 && m != 0 && q != 0 && got,
           "B continued S_0 and received the message and the query there, but isn't authorized");
  auto t_a = now();
  bool a_closed = close_instance(driver, a);
  const string ERASE = "Erase the relay of updates of the bot at the close";
  const string LAST = "No other next instance of the bot is created, if this one fails";
  bool told = true;
  if (is_told_late) {
    told = is_ok(driver.call(b->client, set_option({"xsuccessor_last_attempt", 'b'})));
  }
  bool b_closed = close_instance(driver, *b);
  auto erased_a = instance_lines(a.client, "", ERASE, t_a);
  auto erased_b = instance_lines(b->client, "", ERASE, t_a);
  auto last_b = instance_lines(b->client, "", LAST, t_b);
  if (is_told_late) {
    fix(a_closed && told && b_closed && erased_a.empty() && last_b.size() == 1 && erased_b.size() == 1,
        "E2: B, which the server told after the close of A, that it is the last attempt, erases the journal at its "
        "failure");
    check_no_duplicate(*server, name);
    print_events(*server);
    dc.stop();
    return;
  }
  fix(a_closed && b_closed && erased_a.empty() && last_b.empty() && erased_b.empty(),
      "E2: the journal is kept at the failure of B after the close of A, because the server can still create a "
      "second attempt");
  auto t_b2 = now();
  auto options = start_options(true, true);
  options.push_back({"xupdate_relay_id", 'i', RELAY_ID});
  options.push_back({"xsuccessor_last_attempt", 'b'});
  auto b2 = open_instance(driver, *server, dir_b, false, options, bot);
  bool got2 = driver.wait(
      [&] {
        return driver.new_message_count(b2->client, message_id) == 1 &&
               driver.callback_query_count(b2->client, query_id) == 1;
      },
      10);
  driver.pump(0.3);
  auto subscribed = instance_lines(b2->client, "", "Subscribe to the relay of updates of the bot: take ", t_b2);
  auto taken =
      subscribed.empty() ? 0 : parse_after(subscribed[0], "Subscribe to the relay of updates of the bot: take ");
  fix(b2->ready && taken >= 2 && got2,
      "E2: the second attempt took the copies of B after the close of A and delivered the message and the query once: " +
          (subscribed.empty() ? string("no line") : subscribed[0].substr(subscribed[0].find("take"))));
  bool b2_closed = close_instance(driver, *b2);
  auto last_b2 = instance_lines(b2->client, "", LAST, t_b2);
  auto erased_b2 = instance_lines(b2->client, "", ERASE, t_b2);
  fix(b2_closed && last_b2.size() == 1 && erased_b2.size() == 1,
      "E2: the second attempt, which the server created as the last one, erases the journal at its failure");
  check_no_duplicate(*server, name);
  print_events(*server);
  dc.stop();
}

// R9b (report RC2, 4.8 row 7, review finding T1): the next instance fails twice, after each attempt received a callback
// query on the continued S_0 (Q73, Q74); the old instance A takes over the copies, which they published, delivers both
// queries once and stops the relay; the answer comes at its clean point
void run_takeover(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 15;
  const int64 RELAY_ID = 7000015;
  const uint64 K0 = tmp_key(0, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/r9b-a";
  string dir_b = work_dir + "/r9b-b";
  std::printf("R9b the next instance fails twice: the old one takes over the copies of the relay\n");
  auto h = start_relay_and_cut(driver, *server, dir_a, dir_b, RELAY_ID, bot);
  baseline(h.ok, "A started the relay, excluded and released #0, and its database was copied");
  auto &a = *h.a;
  auto S0 = h.s[0];
  bool got = true;
  for (int attempt = 0; attempt < 2; attempt++) {
    auto t_b = now();
    auto b = open_next_instance(driver, *server, dir_b, RELAY_ID, bot);
    bool continued0 = driver.wait([&] { return continued_sessions(K0, t_b).count(S0) == 1; }, 10);
    auto query_id = 1073 + attempt;
    auto q = dc.push_to_session(K0, S0, server->callback_query(query_id));
    got &= b->ready && continued0 && q != 0 &&
           driver.wait([&] { return driver.callback_query_count(b->client, query_id) == 1; }, 10);
    driver.pump(0.3);
    close_instance(driver, *b);
  }
  baseline(got, "B and B' continued S_0, received Q73 and Q74 there, and failed before their authorization");
  bool before = driver.callback_query_count(a.client, 1073) == 0 && driver.callback_query_count(a.client, 1074) == 0;
  auto t_take = now();
  auto answer = driver.call(a.client, td_api::make_object<td_api::setOption>(
                                          "xrelay_updates", td_api::make_object<td_api::optionValueBoolean>(false)));
  bool delivered = driver.wait(
      [&] {
        return driver.callback_query_count(a.client, 1073) == 1 && driver.callback_query_count(a.client, 1074) == 1;
      },
      10);
  auto take = instance_lines(a.client, "", "Take ", t_take);
  fix(before && is_ok(answer) && delivered && take.size() == 1 && take[0].find("Take 2 copies") != string::npos,
      "T1: A took over the 2 copies of the failed attempts and delivered Q73 and Q74 once (" + describe(answer) +
          "): " + (take.empty() ? string("no line") : take[0].substr(take[0].find("Take"))));
  auto again = driver.call(a.client, td_api::make_object<td_api::setOption>(
                                         "xrelay_updates", td_api::make_object<td_api::optionValueBoolean>(false)));
  driver.pump(0.3);
  fix(is_ok(again) && instance_lines(a.client, "", "Take ", t_take).size() == 1 &&
          driver.callback_query_count(a.client, 1073) == 1,
      "T1: a second request is only a check of the clean point: nothing is taken again");
  close_instance(driver, a);
  check_no_duplicate(*server, "R9b");
  print_events(*server);
  dc.stop();
}

// R10 (report RC2, 6.6 hold point H2, I4 (a), review finding E3): the push M80, which A parsed before the relay was
// turned on, is held between Td and UpdatesManager by the test-only hold point; the relay markers come behind it, so
// the clean point isn't reached, until it is passed on and handled; the mutation TM22 (markers ignored) answers at once
void run_markers(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 16;
  const int64 RELAY_ID = 7000016;
  const uint64 K1 = tmp_key(1, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("R10 the clean point waits for a push held between Td and UpdatesManager (H2)\n");
  auto options_a = start_options(false, true);
  options_a.push_back({"xupdate_relay_id", 'i', RELAY_ID});
  auto a_run = start_three(driver, *server, work_dir + "/r10-a", true, options_a, bot);
  auto &a = *a_run.instance;
  auto S1 = a_run.s[1];
  baseline(a_run.ok, "A runs main sessions S_0-S_2");
  auto t_hold = now();
  driver.call(a.client, set_option({"xtest_hold_updates", 'b'}));
  auto m80 = dc.push_to_session(K1, S1, server->new_message(80, false));
  bool held =
      driver.wait([&] { return !instance_lines(a.client, "", "Hold an update because of", t_hold).empty(); }, 10);
  baseline(m80 != 0 && held && driver.new_message_count(a.client, 80) == 0,
           "H2: Td holds M80, which A's Session parsed before the relay");
  auto relay = driver.send(a.client, set_option({"xrelay_updates", 'b'}));
  bool markers = driver.wait(
      [&] { return !instance_lines(a.client, "", "Relay updates of the bot; wait for ", t_hold).empty(); }, 10);
  // TDLib answers requests in order: an early answer to xrelay_updates would come before the answer to getOption
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  fix(markers && !driver.has_response(relay) && instance_lines(a.client, "", "Reach the clean point", t_hold).empty(),
      "I4 (a), TM22: xrelay_updates isn't answered, while M80 and the relay markers behind it are held");
  driver.call(a.client, set_option({"xtest_hold_updates", 'e'}));
  auto clean = driver.wait_response(relay, 15);
  fix(is_ok(clean) && driver.new_message_count(a.client, 80) == 1 &&
          !instance_lines(a.client, "", "Reach the clean point", t_hold).empty(),
      "I4 (a): the answer (" + describe(clean) + ") comes after M80 was passed on and handled");

  // 4.12 p. 2, the strict clean point: A holds nothing, but its getDifference after updatesTooLong runs, held by the
  // fake DC; the check of the clean point is answered only after the getDifference ended
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name = "updates.getDifference";
    server->held.clear();
  }
  auto t_gd = now();
  auto too_long = dc.push_to_session(K1, S1, tl_updates_too_long());
  bool gd_held = driver.wait(
      [&] {
        std::lock_guard<std::mutex> guard(server->mutex);
        return server->held.size() == 1;
      },
      15);
  baseline(too_long != 0 && gd_held,
           "A runs getDifference after updatesTooLong, held by the fake DC, and holds nothing");
  auto check = driver.send(a.client, set_option({"xrelay_updates", 'b'}));
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  fix(!driver.has_response(check) && instance_lines(a.client, "", "Reach the clean point", t_gd).empty(),
      "4.12 p. 2: the clean point isn't reached, while A's getDifference runs");
  vector<WireMessage> held_gd;
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name.clear();
    held_gd = std::move(server->held);
    server->held.clear();
  }
  for (auto &m : held_gd) {
    server->handle(dc, m);
  }
  auto clean_gd = driver.wait_response(check, 15);
  auto reached = instance_lines(a.client, "", "Reach the clean point", t_gd);
  fix(is_ok(clean_gd) && !reached.empty() && reached[0].find("a running getDifference") != string::npos,
      "4.12 p. 2: the answer (" + describe(clean_gd) + ") comes after the getDifference: " +
          (reached.empty() ? string("no line") : reached[0].substr(reached[0].find("Reach"))));
  driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  close_instance(driver, a);
  check_no_duplicate(*server, "R10");
  dc.stop();
}

// R11 (I6, P8, review findings E5 and S7): the updates without a sequence of a container with an old seq, which a
// getDifference passed, are processed once, because the instance never received them, up to the limit: the seq of a
// getDifference, which started after the continuation and ended without the relay (here for a PTS gap); a repeat of a
// received container is dropped, and in normal work, above the limit, also a container, which a getDifference passed,
// as by vanilla TDLib
void run_old_seq_limit(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 17;
  const int64 RELAY_ID = 7000017;
  const uint64 K0 = tmp_key(0, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/r11-a";
  string dir_b = work_dir + "/r11-b";
  std::printf("R11 the limit of I6 for continued sessions\n");
  auto h = start_relay_and_cut(driver, *server, dir_a, dir_b, RELAY_ID, bot);
  baseline(h.ok, "A started the relay, excluded and released #0, and its database was copied");
  auto S0 = h.s[0];
  auto t_b = now();
  auto b = open_next_instance(driver, *server, dir_b, RELAY_ID, bot);
  bool continued0 = driver.wait([&] { return continued_sessions(K0, t_b).count(S0) == 1; }, 10);
  // B's first getDifference ends with the relay on, so it doesn't set the limit; M89 and M90 are created only after its
  // result, which otherwise can return them with M91 at once, so that no gap and no later getDifference follow (a fact,
  // not a delay: found under ThreadSanitizer, where the first getDifference was answered after M91 was created)
  bool synchronized = driver.wait(
      [&] { return !instance_lines(b->client, "", "Receive the result of getDifference #1:", t_b).empty(); }, 10);
  bool is_open = instance_lines(b->client, "", "Drop the containers with an old seq above ", t_b).empty();
  bool stopped = is_ok(driver.call(b->client, set_option({"xrelay_updates", 'e'})));
  // a PTS gap after the continuation: B's getDifference returns M89 and M90 and the seq of the server, 1; a gap of one
  // PTS is repaired without the state of the server
  server->new_message(89, false);  // logged for getDifference, never pushed
  server->new_message(90, false);
  auto m91 = dc.push_to_session(K0, S0, server->new_message(91, false));
  bool limited = driver.wait(
      [&] {
        return driver.new_message_count(b->client, 91) == 1 &&
               !instance_lines(b->client, "", "Drop the containers with an old seq above 1", t_b).empty();
      },
      10);
  baseline(b->ready && continued0 && synchronized && is_open && stopped && m91 != 0 && limited,
           "B continued S_0, stopped the relay, filled a PTS gap by getDifference after it and logged the limit of I6: "
           "seq 1");
  auto q92 = dc.push_to_session(K0, S0, server->callback_query(1092, 2));  // in sequence
  auto q93 = dc.push_to_session(K0, S0, server->callback_query(1093, 2));  // the received seq 2 again
  auto q94 = dc.push_to_session(K0, S0, server->callback_query(1094, 1));  // the seq 1, which a getDifference passed
  auto q95 = dc.push_to_session(K0, S0, server->callback_query(1095, 1));  // the seq 1, received now, again
  auto q96 = dc.push_to_session(K0, S0, server->callback_query(1096, 3));  // in sequence: B handled the ones before
  bool got = driver.wait([&] { return driver.callback_query_count(b->client, 1096) == 1; }, 10);
  fix(q92 != 0 && q93 != 0 && q94 != 0 && q95 != 0 && q96 != 0 && got &&
          driver.callback_query_count(b->client, 1092) == 1 && driver.callback_query_count(b->client, 1094) == 1 &&
          driver.callback_query_count(b->client, 1093) == 0 && driver.callback_query_count(b->client, 1095) == 0,
      "I6: Q92 in sequence and Q94 with the seq 1, which a getDifference passed, were processed, Q93 and Q95 with a "
      "received seq were dropped (P8)");
  // normal work: a getDifference passes the seq 4, whose container comes after it
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->state_seq = 4;
  }
  auto from = log_size();
  auto too_long = dc.push_to_session(K0, S0, tl_updates_too_long());
  bool passed = driver.wait(
      [&] { return !instance_line_indexes(b->client, {"Receive the result of getDifference #"}, from).empty(); }, 10);
  auto q97 = dc.push_to_session(K0, S0, server->callback_query(1097, 4));  // above the limit
  auto q98 = dc.push_to_session(K0, S0, server->callback_query(1098, 5));  // in sequence
  bool got98 = driver.wait([&] { return driver.callback_query_count(b->client, 1098) == 1; }, 10);
  fix(too_long != 0 && passed && q97 != 0 && q98 != 0 && got98 && driver.callback_query_count(b->client, 1097) == 0,
      "I6: in normal work, above the limit, Q97, whose seq a getDifference passed, is dropped as by vanilla TDLib");
  close_instance(driver, *b);
  close_instance(driver, *h.a);
  dc.stop();
}

// R12, R12b and R12c (I6, P8, B1 of the final verification of RC2, F4 of its round 3): B continues S_1 and S_2 of the
// closed A after its resize, and every continued session forces a getDifference, but none is repeated, also if a
// session was continued during it, when its seq can't be the limit of I6 (facts in the order of the log lines, no
// time):
//   R12, B grows from one main session to three at once, as after the close of A in the server: the continuations and
//     the getDifference forced by S_1 reach Td in either order (the order is printed);
//   R12b, the order of B1: B grows to two main sessions (the test-only xtest_session_count of handover/0006), S_1
//     forces a getDifference, which the fake DC holds, and B grows to three, so S_2 is continued while it runs: no
//     getDifference follows, and the limit isn't known;
//   R12c, B grows to two main sessions, the getDifference forced by S_1 ends and sets the limit, and B grows to three:
//     S_2, continued after it, forces one of its own.
// Then a callback query, which the server routes in a container with the next seq to S_1 and S_2 (R4), reaches the bot
// once, whether the limit is known or not: the copy of S_2 has a received seq (P8; TM6, TM56)
void run_resize_old_seq_limit(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir,
                              const string &scenario) {
  const int bot = scenario == "R12" ? 18 : scenario == "R12b" ? 19 : 20;
  const int64 RELAY_ID = 7000000 + bot;
  const uint64 K0 = tmp_key(0, bot).id;
  const uint64 K1 = tmp_key(1, bot).id;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/" + scenario + "-a";
  string dir_b = work_dir + "/" + scenario + "-b";
  std::printf("%s the limit of I6 after the continuations of S_1 and S_2 at the resize of B%s\n", scenario.c_str(),
              scenario == "R12"    ? ""
              : scenario == "R12b" ? ": S_2 continued, while the getDifference forced by S_1 runs"
                                   : ": S_2 continued after the getDifference forced by S_1 ended");
  auto h = start_relay_and_cut(driver, *server, dir_a, dir_b, RELAY_ID, bot);
  baseline(h.ok, "A started the relay, excluded and released #0, and its database was copied");
  auto S0 = h.s[0];
  auto S1 = h.s[1];
  auto S2 = h.s[2];
  auto t_b = now();
  auto b = open_next_instance(driver, *server, dir_b, RELAY_ID, bot);
  bool continued0 = driver.wait([&] { return continued_sessions(K0, t_b).count(S0) == 1; }, 10);
  // the fact, that no getDifference of B runs before the resize
  bool synchronized = driver.wait(
      [&] { return !instance_lines(b->client, "", "Receive the result of getDifference #1:", t_b).empty(); }, 10);
  // A closes and hands S_1 and S_2 over; B stops the relay and grows, as the server does after the close of A
  bool a_closed = close_instance(driver, *h.a);
  bool stopped = is_ok(driver.call(b->client, set_option({"xrelay_updates", 'e'})));
  baseline(b->ready && continued0 && synchronized && a_closed && stopped,
           "B continued S_0, and its first getDifference ended; A closed; B stopped the relay");

  // the lines of B since the resize: the continuations, the getDifferences and the limits
  auto from = log_size();
  auto continuation = [&](uint64 session_id, uint64 key_id) {
    auto lines = instance_line_indexes(
        b->client, {"Continue session_id " + str(session_id) + " ", " " + str(key_id) + " "}, from);
    return lines.size() == 1 ? lines[0] : -1;
  };
  auto first_after = [&](const string &part, int64 index) {
    auto lines = instance_line_indexes(b->client, {part}, index < 0 ? log_size() : static_cast<size_t>(index));
    return lines.empty() ? -1 : lines[0];
  };
  auto held_count = [&] {
    std::lock_guard<std::mutex> guard(server->mutex);
    return server->held.size();
  };
  if (scenario == "R12") {
    driver.call(b->client, set_option({"xsingle_main_session", 'e'}));  // 3 main sessions: 4 allowed, 1 reserved
  } else {
    if (scenario == "R12b") {
      std::lock_guard<std::mutex> guard(server->mutex);
      server->hold_name = "updates.getDifference";
      server->held.clear();
    }
    driver.call(b->client, set_integer_option("xtest_session_count", 3));  // test-only 0006: 2 main sessions
    driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
    int64 l1 = -1;
    bool first = driver.wait(
        [&] {
          auto c1 = continuation(S1, K1);
          if (c1 < 0) {
            return false;
          }
          if (scenario == "R12b") {
            return held_count() == 1;
          }
          l1 = first_after("Drop the containers with an old seq above ", c1);
          return l1 >= 0;
        },
        10);
    baseline(first && continuation(S2, K2) < 0,
             scenario == "R12b" ? "B grew to two main sessions and continued S_1, and the fake DC holds the "
                                  "getDifference forced by it"
                                : "B grew to two main sessions and continued S_1, and the getDifference forced by it "
                                  "set the limit: " +
                                      log_text(l1, "Drop the containers"));
    driver.call(b->client, set_integer_option("xtest_session_count", 4));  // 3 main sessions
    if (scenario == "R12b") {
      bool continued2 = driver.wait([&] { return continuation(S2, K2) >= 0; }, 10);
      vector<WireMessage> held;
      {
        std::lock_guard<std::mutex> guard(server->mutex);
        server->hold_name.clear();
        held = std::move(server->held);
        server->held.clear();
      }
      baseline(continued2 && held.size() == 1,
               "B grew to three main sessions and continued S_2, while the forced getDifference was held");
      for (auto &m : held) {
        server->handle(dc, m);
      }
    }
  }
  int64 c1 = -1;
  int64 c2 = -1;
  size_t runs = 0;
  auto results = [&] {
    return instance_line_indexes(b->client, {"Receive the result of getDifference #"}, from).size();
  };
  // every getDifference is forced by a continuation: one, during which the other session was continued, or two
  bool ended = driver.wait(
      [&] {
        c1 = continuation(S1, K1);
        c2 = continuation(S2, K2);
        runs = instance_line_indexes(b->client, {"Run getDifference #"}, from).size();
        return c1 >= 0 && c2 >= 0 && runs > 0 && results() == runs;
      },
      10);
  auto forced = first_after("Run getDifference #", c1);
  std::printf("  the order of the lines of B: the continuation of S_1, %s, the continuation of S_2\n",
              forced >= 0 && forced < c2 ? "the start of a getDifference" : "no start of a getDifference");
  if (scenario == "R12b") {
    baseline(forced > c1 && forced < c2, "B1: the getDifference forced by S_1 started before S_2 was continued: " +
                                             log_text(forced, "Run getDifference"));
  }

  // R4: a callback query in a container with the next seq is routed to S_1 and S_2; the next one after it on S_2 is
  // the fact, that B handled the copy of S_2 before, and that it handled the end of the last getDifference
  const int64 query_id = 1200 + 10 * (bot - 18);
  auto q1 = dc.push_to_session(K1, S1, server->callback_query(query_id, 2));  // in sequence
  bool got1 = driver.wait([&] { return driver.callback_query_count(b->client, query_id) == 1; }, 10);
  auto q2 = dc.push_to_session(K2, S2, server->callback_query(query_id, 2));  // the received seq 2
  auto q3 = dc.push_to_session(K2, S2, server->callback_query(query_id + 1, 3));  // in sequence
  bool got3 = driver.wait([&] { return driver.callback_query_count(b->client, query_id + 1) == 1; }, 10);
  runs = instance_line_indexes(b->client, {"Run getDifference #"}, from).size();
  auto forced_runs = instance_line_indexes(b->client, {"Run getDifference #", "from updatesTooLong"}, from).size();
  fix(ended && runs == forced_runs && runs == results() &&
          (scenario == "R12b" ? runs == 1 : scenario == "R12c" ? runs == 2 : runs <= 2),
      "F4: B runs only the getDifferences forced by the continuations and repeats none of them: " +
          td::to_string(runs));
  fix(q1 != 0 && q2 != 0 && q3 != 0 && got1 && got3 && driver.callback_query_count(b->client, query_id) == 1,
      "P8: Q" + td::to_string(query_id) +
          ", routed to S_1 in sequence and to S_2 with the received seq, reached the bot once (" +
          td::to_string(driver.callback_query_count(b->client, query_id)) + " times)");
  check_no_duplicate(*server, scenario.c_str());
  close_instance(driver, *b);
  dc.stop();
}

// R13 (N1 of the final verification of RC2): a cancel after the release of #0, while a getDifference of A runs, which
// the fake DC holds across the cancel; A's new #0 takes back its released S_0 meanwhile, a continuation. After the
// answer A runs no extra getDifference for the limit of I6, and a callback query Q, which the server sends in a
// container with the next seq to A's own session S_1 after the answer, reaches the bot once. Then A's next
// getDifference (updatesTooLong), which sets the limit, passes the seq of a container on its way in S_1: the query of
// it reaches the bot once too, although S_1 continues nothing (TM57). Every step waits for a fact: a held query, a log
// line, a delivery.
void run_take_back_get_difference(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 21;
  const uint64 K0 = tmp_key(0, bot).id;
  const uint64 K1 = tmp_key(1, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  std::printf("R13 a cancel after the release of #0, while A's getDifference is held: no extra getDifference of A\n");
  auto a_run = start_three(driver, *server, work_dir + "/r13-a", true, start_options(false, true), bot);
  auto &a = *a_run.instance;
  auto S0 = a_run.s[0];
  auto S1 = a_run.s[1];
  baseline(a_run.ok, "A runs main sessions S_0-S_2");
  auto held_count = [&] {
    std::lock_guard<std::mutex> guard(server->mutex);
    return server->held.size();
  };
  // answers the held getDifference calls, while new ones are still held
  auto answer_held = [&] {
    vector<WireMessage> held;
    {
      std::lock_guard<std::mutex> guard(server->mutex);
      held = std::move(server->held);
      server->held.clear();
    }
    for (auto &m : held) {
      server->handle(dc, m, false);
    }
    return held.size();
  };

  // the pause and the release of #0, as the server does at the cut (R8)
  bool idle = exclude_first_session(driver, a) != 0;
  auto released = driver.call(a.client, set_option({"xrelease_first_main_session", 'b'}));
  baseline(idle && is_ok(released), "A excluded and released S_0 (" + describe(released) + ")");

  // updatesTooLong on S_1 starts a getDifference of A, which the fake DC holds; the cancel: A's new #0 continues S_0
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name = "updates.getDifference";
    server->held.clear();
  }
  auto from = log_size();
  auto too_long = dc.push_to_session(K1, S1, tl_updates_too_long());
  bool held = driver.wait([&] { return held_count() == 1; }, 10);
  auto t_cancel = now();
  driver.call(a.client, set_option({"xfirst_main_session", 'e'}));
  bool continued = driver.wait([&] { return continued_sessions(K0, t_cancel) == std::set<uint64>{S0}; }, 10);
  auto run = instance_line_indexes(a.client, {"Run getDifference #", "from updatesTooLong"}, from);
  baseline(too_long != 0 && held && continued && run.size() == 1,
           "A's getDifference after updatesTooLong is held, while A's new #0 took back S_0: " +
               log_text(run.empty() ? -1 : run[0], "Run getDifference"));

  // the answer, then the fact, that A handled it: an extra getDifference would start in the same event
  auto from_answer = log_size();
  auto answered = answer_held();
  bool handled = driver.wait(
      [&] {
        return !instance_line_indexes(a.client, {"Receive the result of getDifference #"}, from_answer).empty();
      },
      10);
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  auto extra = instance_line_indexes(a.client, {"Run getDifference #"}, from_answer);
  fix(answered == 1 && handled && extra.empty(),
      "N1: after the getDifference, during which A took back its released S_0, A runs no extra getDifference" +
          (extra.empty() ? string() : ": " + log_text(extra[0], "Run getDifference")));

  // Q in a container with the next seq to S_1; the server's seq is Q's from now on; Q2 with the seq after it on S_1 is
  // the fact, that A handled what S_1 sent before
  const int64 query_id = 1300;
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->state_seq = 2;
  }
  auto q = dc.push_to_session(K1, S1, server->callback_query(query_id, 2));
  auto answered_extra = answer_held();
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->state_seq = 3;
  }
  auto q2 = dc.push_to_session(K1, S1, server->callback_query(query_id + 1, 3));
  bool got2 = driver.wait([&] { return driver.callback_query_count(a.client, query_id + 1) == 1; }, 10);
  fix(q != 0 && q2 != 0 && got2 && driver.callback_query_count(a.client, query_id) == 1,
      "N1: Q" + td::to_string(query_id) + ", sent in a container with the next seq to A's own session S_1 after the "
      "answer, reached the bot once (" + td::to_string(driver.callback_query_count(a.client, query_id)) +
          " times; " + td::to_string(answered_extra) + " extra getDifference answered after it)");

  // the next getDifference of A, held: Q3 is sent to S_1 meanwhile, and the answer has its seq
  auto from_next = log_size();
  auto next_too_long = dc.push_to_session(K1, S1, tl_updates_too_long());
  bool next_held = driver.wait([&] { return held_count() == 1; }, 10);
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name.clear();
    server->state_seq = 4;
  }
  auto q3 = dc.push_to_session(K1, S1, server->callback_query(query_id + 2, 4));
  answer_held();
  bool limited = driver.wait(
      [&] {
        return !instance_line_indexes(a.client, {"Drop the containers with an old seq above 4 as usual"}, from_next)
                    .empty();
      },
      10);
  auto q4 = dc.push_to_session(K1, S1, server->callback_query(query_id + 3, 5));
  bool got4 = driver.wait([&] { return driver.callback_query_count(a.client, query_id + 3) == 1; }, 10);
  fix(next_too_long != 0 && next_held && q3 != 0 && limited && q4 != 0 && got4 &&
          driver.callback_query_count(a.client, query_id + 2) == 1,
      "I6: Q" + td::to_string(query_id + 2) + ", whose seq A's next getDifference passed, while its container was on its "
      "way in A's own session S_1, reached the bot once (" +
          td::to_string(driver.callback_query_count(a.client, query_id + 2)) + " times)");
  check_no_duplicate(*server, "R13");
  close_instance(driver, a);
  dc.stop();
}

// R3 (report RC2, step 3), the relay of pushes and its clean point. A starts the relay with xrelay_updates, as the
// server does in the pause, while it holds M62 in a gap and its getDifference is held by the fake DC: the request is
// answered only after the gap is filled and A delivered M61 and M62, the clean point (W1, I4); the relay markers come
// through every SessionMultiProxy of the main DC. M60, which A handled before the relay, is never copied. M63, pushed
// before the cut, and M65, pushed after the commit, while B doesn't exist yet, are kept in the journal; B, started as
// the next instance with the same relay identifier, takes them at its start, after its state is loaded, and delivers
// them once (W14); M66, pushed to A after the subscription, reaches B at once. The pushes of B's continued S_0 are
// copied by B too, for its own second attempt (K2). B stops the relay after A closed and erases it.
void run_relay(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir) {
  const int bot = 13;
  const int64 RELAY_ID = 7000013;
  const uint64 K0 = tmp_key(0, bot).id;
  const uint64 K1 = tmp_key(1, bot).id;
  const uint64 K2 = tmp_key(2, bot).id;
  auto server = create_server(rsa, fingerprint, bot);
  auto &dc = *server->dc;
  string dir_a = work_dir + "/r3-a";
  string dir_b = work_dir + "/r3-b";
  std::printf("R3 the relay of pushes: the clean point by facts, the journal, the subscription of the next instance\n");
  auto options_a = start_options(false, true);
  options_a.push_back({"xupdate_relay_id", 'i', RELAY_ID});
  auto a_run = start_three(driver, *server, dir_a, true, options_a, bot);
  auto &a = *a_run.instance;
  auto S0 = a_run.s[0];
  auto S1 = a_run.s[1];
  auto S2 = a_run.s[2];
  std::set<uint64> a_sessions{S0, S1, S2};
  baseline(a_run.ok, "A runs main sessions S_0-S_2 on its saved keys: " + ids(a_sessions));
  send_queries(driver, a, 9);

  // before the relay: M60 is handled by A only
  auto m60 = dc.push_to_session(K1, S1, server->new_message(60, false));
  bool got60 = driver.wait([&] { return driver.new_message_count(a.client, 60) == 1; }, 10);
  baseline(m60 != 0 && got60, "A received M60 before the relay");

  // W1: M62 (PTS p + 2) is pushed without M61 (p + 1), and A's getDifference, which fills the gap, is held
  auto held_count = [&] {
    std::lock_guard<std::mutex> guard(server->mutex);
    return server->held.size();
  };
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name = "updates.getDifference";
    server->held.clear();
  }
  server->new_message(61, false);  // logged for getDifference, never pushed
  auto m62 = dc.push_to_session(K1, S1, server->new_message(62, false));
  bool gd_held = driver.wait([&] { return held_count() == 1; }, 15);
  baseline(m62 != 0 && gd_held && driver.new_message_count(a.client, 62) == 0,
           "W1: A holds M62 in a gap, and its getDifference is held by the fake DC");
  auto t_relay = now();
  auto relay = driver.send(a.client, set_option({"xrelay_updates", 'b'}));
  bool markers = driver.wait(
      [&] { return !instance_lines(a.client, "", "Relay updates of the bot; wait for ", t_relay).empty(); }, 10);
  // TDLib answers requests in order: an early answer to xrelay_updates would come before the answer to getOption
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  auto marker_lines = instance_lines(a.client, "", "Relay updates of the bot; wait for ", t_relay);
  fix(markers && !driver.has_response(relay) && instance_lines(a.client, "", "Reach the clean point", t_relay).empty(),
      "W1, I4: xrelay_updates isn't answered while A holds M62 and its getDifference runs (" +
          (marker_lines.empty() ? string("no marker line") : marker_lines[0].substr(marker_lines[0].find("wait for"))) +
          ")");
  vector<WireMessage> held;
  {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name.clear();
    held = std::move(server->held);
    server->held.clear();
  }
  for (auto &m : held) {
    server->handle(dc, m);
  }
  auto clean = driver.wait_response(relay, 15);
  // the updates of an instance and the answers to its requests come in their order
  bool delivered_before = driver.new_message_count(a.client, 61) == 1 && driver.new_message_count(a.client, 62) == 1;
  fix(is_ok(clean) && delivered_before && !instance_lines(a.client, "", "Reach the clean point", t_relay).empty(),
      "W1: the answer (" + describe(clean) + ") comes at the clean point, after A delivered M61 and M62");

  // M63 after the relay started: A handles it, and the relay keeps a copy
  auto m63 = dc.push_to_session(K2, S2, server->new_message(63, false));
  bool got63 = driver.wait([&] { return driver.new_message_count(a.client, 63) == 1; }, 10);
  baseline(m63 != 0 && got63, "A received M63 after the start of the relay");

  // the cut of the server: #0 excluded and idle, network off, retire, release of #0, the copy of the database
  bool idle = exclude_first_session(driver, a) != 0;
  bool off = set_network(driver, a, false) && driver.wait([&] { return !server->any_live(a_sessions); }, 5);
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));
  bool released = is_ok(driver.call(a.client, set_option({"xrelease_first_main_session", 'b'})));
  copy_database(driver, a, dir_b);
  baseline(idle && off && released, "the cut: #0 idle, A offline, #0 released, the database copied");
  // the commit: A's network is on again; M65 is pushed to A, while B doesn't exist yet
  set_network(driver, a, true);
  auto m65 = dc.push_to_session(K1, S1, server->new_message(65, false));
  bool got65 = driver.wait([&] { return driver.new_message_count(a.client, 65) == 1; }, 10);
  baseline(m65 != 0 && got65, "A received M65 after the commit, before B started");

  // B, the next instance with the relay identifier, takes the journal after its state is loaded
  auto t_b = now();
  auto options_b = start_options(true, true);
  options_b.push_back({"xupdate_relay_id", 'i', RELAY_ID});
  auto b = open_instance(driver, *server, dir_b, false, options_b, bot);
  bool got_b = driver.wait(
      [&] { return driver.new_message_count(b->client, 63) == 1 && driver.new_message_count(b->client, 65) == 1; },
      10);
  driver.pump(0.5);
  auto subscribed = instance_lines(b->client, "", "Subscribe to the relay of updates of the bot: take ", t_b);
  fix(b->ready && subscribed.size() == 1 && subscribed[0].find("take 2 copies") != string::npos,
      "W14: B subscribed at its start and took the 2 copies of the journal: " +
          (subscribed.empty() ? string("no line") : subscribed[0].substr(subscribed[0].find("take"))));
  fix(got_b && driver.new_message_count(b->client, 63) == 1 && driver.new_message_count(b->client, 65) == 1,
      "the copies of M63 and M65 reached B once: B decides them by identity, and the guard of the server skips the "
      "copies, which A delivered");
  fix(driver.new_message_count(b->client, 60) == 0 && driver.new_message_count(b->client, 61) == 0 &&
          driver.new_message_count(b->client, 62) == 0,
      "M60-M62, which A handled before the relay or got from getDifference, weren't copied");
  // M66 after the subscription reaches B at once through the relay
  auto m66 = dc.push_to_session(K2, S2, server->new_message(66, false));
  bool got66 = driver.wait(
      [&] { return driver.new_message_count(a.client, 66) == 1 && driver.new_message_count(b->client, 66) == 1; }, 10);
  fix(m66 != 0 && got66, "W14: M66, pushed to A after the subscription, reached A and its copy reached B once");
  // K2: B copies the pushes of its continued S_0 for its own second attempt; it never gets its own copies back
  auto q67 = dc.push_to_session(K0, S0, server->callback_query(1067));
  bool got67 = driver.wait([&] { return driver.callback_query_count(b->client, 1067) == 1; }, 10);
  driver.pump(0.3);
  fix(q67 != 0 && got67 && driver.callback_query_count(b->client, 1067) == 1 &&
          driver.callback_query_count(a.client, 1067) == 0,
      "K2: Q67, pushed to B's continued S_0, reached B once, although B copies its own pushes");

  // A closes; B stops the relay and grows, as the server does after the close of A
  bool a_closed = close_instance(driver, a);
  auto t_stop = now();
  bool stopped = is_ok(driver.call(b->client, set_option({"xrelay_updates", 'e'})));
  auto stop_lines = instance_lines(b->client, "", "Stop the relay of updates of the bot: ", t_stop);
  fix(a_closed && stopped && stop_lines.size() == 1 && stop_lines[0].find(" 2 taken from the journal") != string::npos,
      "B stopped the relay and erased the journal: " +
          (stop_lines.empty() ? string("no line") : stop_lines[0].substr(stop_lines[0].find("Stop"))));
  // K2: the journal got the copies of A (M63, M65, M66) and the copy of Q67, which B published itself
  auto published = stop_lines.empty() ? 0 : parse_after(stop_lines[0], "Stop the relay of updates of the bot: ");
  fix(published >= 4, "K2: the journal counted " + td::to_string(published) +
                          " copies: those of A and the copy of B's own Q67, for its second attempt");
  driver.call(b->client, set_option({"xsingle_main_session", 'e'}));
  auto m68 = dc.push_to_session(K1, S1, server->new_message(68, false));
  bool got68 = driver.wait([&] { return driver.new_message_count(b->client, 68) == 1; }, 15);
  fix(m68 != 0 && got68, "B continued S_1 after the close of A and received M68 there");
  check_no_duplicate(*server, "R3");
  baseline(server->events("bad_msg").empty(), "the fake DC accepted every msg_id and seq_no");
  close_instance(driver, *b);
  print_events(*server);
  dc.stop();
}

#include "all_orders.h"
#include "closed_connections.h"
#include "day_run.h"

// R14 (td-patch 0008), an update older than all updates, which a main session remembers: it is acknowledged at once and
// skipped, the rest of its container is processed, and the session goes on (all_orders.h, W40: in every phase of a
// handover)
void run_old_updates(Driver &driver, Context context) {
  std::printf("R14 updates, which are too old for the session\n");
  auto run_is_ok = [](Run &run) {
    return run.ok() ? string() : " " + run.failure;
  };
  const string SKIP = "Skip too old pushed updates of 1: ";
  {
    Bot bot(driver, context, "r14");
    auto &dc = *bot.dc;
    bool is_started = bot.start_a();
    auto &a = *bot.a;
    auto K = bot.K[1];
    auto S = bot.S[1];
    vector<uint64> never_delivered;  // created by the server before the next updates, but never sent
    for (int i = 0; i < 3; i++) {
      never_delivered.push_back(dc.create_msg_id(K));
    }
    OldUpdates old;
    auto pts = bot.server->state_pts + 1;
    baseline(is_started && create_old_updates(bot, 1, 500, old),
             "A received a message, a callback query and an inline result in S_1, and then 2100 newer updates");

    // the server sends them again on a new connection, but not on the next one
    auto since = now();
    auto from = log_size();
    auto skipped = [&] {
      return lines_since(from, a.client, {SKIP});
    };
    auto attached = [&](size_t count) {
      return driver.wait([&] { return bot.server->events("attach", S, since).size() == count; }, 15);
    };
    bool is_sent = dc.close_connection(K, S) && attached(1) && bot.server->events("attach", S, since)[0].value >= 3;
    bool is_acked = driver.wait([&] { return old.are_acked(bot); }, 15);
    fix(is_sent && is_acked && skipped().size() == 3, "sent again, they are acknowledged at once and skipped");
    bool is_again = dc.close_connection(K, S) && attached(2) &&
                    dc.push_to_session(K, S, bot.server->callback_query(501)) != 0 &&
                    driver.wait([&] { return driver.callback_query_count(a.client, 501) == 1; }, 15);
    fix(is_again && skipped().size() == 3, "the server doesn't send them again on the next connection");
    auto lines = skipped();
    auto has_line = [&](const string &text, uint64 msg_id) {
      return std::any_of(lines.begin(), lines.end(), [&](const string &line) {
        return line.find(SKIP + text + " created at " + td::to_string(msg_id >> 32) + ", ") != string::npos;
      });
    };
    fix(has_line("updateNewMessage with server message 500 and PTS " + td::to_string(pts), old.msg_ids[0]) &&
            has_line("updateBotCallbackQuery", old.msg_ids[1]) && has_line("updateBotInlineSend", old.msg_ids[2]),
        "every one is logged with its type, the time of its creation and its PTS");
    fix(!lines.empty() && std::none_of(lines.begin(), lines.end(),
                                       [](const string &line) {
                                         return line.find(td::to_string(USER_ID)) != string::npos ||
                                                line.find("query") != string::npos || line.find("text") != string::npos;
                                       }),
        "but without its content and the user");

    // old and new updates in one container
    const char *const FORMS[] = {"a container", "a container of gzipped updates", "a gzipped container"};
    for (int form = 0; form < 3; form++) {
      int32 id = 510 + form;
      from = log_size();
      auto sent_ids = old.msg_ids;
      sent_ids.push_back(never_delivered[form]);
      for (auto msg_id : sent_ids) {
        dc.find_acks(msg_id);
      }
      bool gzip = form == 1;
      auto never = bot.server->callback_query(590 + form);
      is_sent = dc.send_container(K, S,
                                  {{old.msg_ids[0], old.bodies[0], gzip},
                                   {0, bot.server->callback_query(id), gzip},
                                   {old.msg_ids[1], old.bodies[1], gzip},
                                   {0, bot.server->new_message(id, false), gzip},
                                   {never_delivered[form], never, gzip},
                                   {0, inline_result(*bot.server, id), gzip},
                                   {old.msg_ids[2], old.bodies[2], gzip}},
                                  form == 2);
      bot.wait_delivered({{'m', id}, {'q', id}});
      wait_other(bot, {"ir" + td::to_string(id)});
      is_acked = driver.wait(
          [&] { return std::all_of(sent_ids.begin(), sent_ids.end(), [&](uint64 x) { return dc.is_acked(x); }); }, 15);
      Run run(driver, {});
      bot.once(run, 'm', id);
      bot.once(run, 'q', id);
      once_other(run, bot, "ir" + td::to_string(id));
      fix(is_sent && run.ok(),
          string("old and new updates in ") + FORMS[form] + ": the new ones are delivered once" + run_is_ok(run));
      fix(is_acked && skipped().size() == 4 && driver.callback_query_count(a.client, 590 + form) == 0,
          "  the old ones are acknowledged, logged and skipped, also one, which was never delivered");
    }
    Run run(driver, {});
    bot.once(run, 'm', 500);
    bot.once(run, 'q', 500);
    once_other(run, bot, "ir500");
    fix(run.ok(), "the message, the callback query and the inline result weren't delivered again" + run_is_ok(run));

    // many old updates at once
    const int COUNT = 600;
    vector<uint64> flood;
    for (int i = 0; i < COUNT; i++) {
      flood.push_back(dc.push_to_session(K, S, bot.server->callback_query(2000 + i), true));
    }
    auto flood_is_acked = [&] {
      return std::all_of(flood.begin(), flood.end(), [&](uint64 msg_id) { return dc.is_acked(msg_id); });
    };
    auto flood_count = [&](size_t count) {
      return driver.wait(
          [&] {
            size_t result = 0;
            for (int i = 0; i < COUNT; i++) {
              result += driver.callback_query_count(a.client, 2000 + i) == 1;
            }
            return result == count;
          },
          20);
    };
    bool is_flood_received = flood_count(COUNT) && send_newer_updates(bot, a, K, S, 2999) &&
                             driver.wait([&] { return flood_is_acked(); }, 15);
    for (auto msg_id : flood) {
      dc.find_acks(msg_id);
    }
    since = now();
    from = log_size();
    is_sent = dc.close_connection(K, S) && attached(1) && bot.server->events("attach", S, since)[0].value >= COUNT;
    is_acked = driver.wait([&] { return flood_is_acked(); }, 15);
    size_t ack_count = 0;
    for (auto &event : bot.server->events("ack", S, since)) {
      ack_count += event.value > 0;
    }
    bool is_delivered = dc.push_to_session(K, S, bot.server->callback_query(2998)) != 0 &&
                        driver.wait([&] { return driver.callback_query_count(a.client, 2998) == 1; }, 15);
    fix(is_flood_received && is_sent && is_acked && ack_count == 1 && flood_count(COUNT) && is_delivered,
        td::to_string(COUNT) + " old updates at once are skipped with one msgs_ack (" + td::to_string(ack_count) +
            "), and the next update is delivered");
    size_t logged = skipped().size();
    fix(logged >= 20 && logged < static_cast<size_t>(COUNT) &&
            lines_since(from, a.client, {"Receive very old update"}).empty(),
        "at most 20 lines a second are logged about them: " + td::to_string(logged));
    fix(bot.server->events("new_session", 0, a.start).size() == 3 &&
            lines_since(bot.log_start, a.client, {"Session failed"}).empty(),
        "A opened no session instead of S_1");
    is_acked = close_instance(driver, a);
    auto closes = lines_since(from, a.client, {"Close new main session_id " + str(S) + " ", " with the instance: "});
    fix(is_acked && closes.size() == 1 &&
            closes[0].find(" " + td::to_string(3 + 3 * 4 + COUNT) + " too old") != string::npos,
        "the line about the close of S_1 has the number of all of them");
  }
  {
    // the packet itself is old: nothing changed, the replay protection fails the session
    Bot bot(driver, context, "r14-packet");
    auto &dc = *bot.dc;
    bool is_started = bot.start_a();
    auto &a = *bot.a;
    auto K = bot.K[1];
    auto S = bot.S[1];
    auto old_packet = dc.create_msg_id(K);
    auto packet = dc.create_msg_id(K);
    auto from = log_size();
    bool is_replayed = dc.send_packet(K, S, packet, bot.server->callback_query(600)) &&
                       dc.send_packet(K, S, packet, bot.server->callback_query(601)) &&
                       dc.push_to_session(K, S, bot.server->callback_query(602)) != 0 &&
                       driver.wait([&] { return driver.callback_query_count(a.client, 602) == 1; }, 15);
    baseline(is_started && is_replayed && driver.callback_query_count(a.client, 600) == 1 &&
                 driver.callback_query_count(a.client, 601) == 0 &&
                 lines_since(from, a.client, {"Session failed"}).empty(),
             "a packet with the msg_id of a received one is ignored, and the session goes on");
    bool is_old = send_newer_updates(bot, a, K, S, 603, true) &&
                  dc.send_packet(K, S, old_packet, bot.server->callback_query(604)) &&
                  driver.wait([&] { return opened_sessions(K, a.start).size() == 2; }, 15);
    baseline(is_old && lines_since(from, a.client, {"Receive too old packet: "}).size() == 1 &&
                 lines_since(from, a.client, {SKIP}).empty() && driver.callback_query_count(a.client, 604) == 0,
             "an old packet still fails the session, and its update isn't delivered");
    close_instance(driver, a);
  }
  // sessions, which can't be continued, behave as in vanilla TDLib
  auto fails = [&](Bot &bot, uint64 K, uint64 S, int64 query_id) {
    auto &dc = *bot.dc;
    auto old_msg_id = dc.create_msg_id(K);
    auto from = log_size();
    return send_newer_updates(bot, *bot.a, K, S, query_id) &&
           dc.send_container(K, S, {{old_msg_id, bot.server->callback_query(query_id + 1)}}) &&
           driver.wait([&] { return !lines_since(from, bot.a->client, {"Receive too old update from "}).empty(); },
                       15) &&
           driver.wait(
               [&] {
                 return bot.server->events("new_session", 0, bot.a->start).size() >= 1 &&
                        !bot.server->session(K, S).is_live;
               },
               15) &&
           lines_since(from, bot.a->client, {SKIP}).empty() &&
           driver.callback_query_count(bot.a->client, query_id + 1) == 0;
  };
  {
    Bot bot(driver, context, "r14-vanilla");
    bot.continue_sessions = false;
    baseline(bot.start_a() && fails(bot, bot.K[1], bot.S[1], 700) &&
                 driver.wait([&] { return opened_sessions(bot.K[1], bot.a->start).size() == 2; }, 15),
             "without xcontinue_main_sessions, also in an instance of a user, an old update fails the session, and "
             "TDLib opens another one");
    close_instance(driver, *bot.a);
  }
  {
    Bot bot(driver, context, "r14-media");
    bool is_started = bot.start_a();
    auto path = bot.dir + "-file";
    td::write_file(path, string(1000, 'x')).ensure();
    WireMessage part;
    std::atomic<bool> has_part{false};
    {
      std::lock_guard<std::mutex> guard(bot.server->mutex);
      bot.server->extra = [&](FakeDc &, const WireMessage &m) {
        if (m.name != "upload.saveFilePart") {
          return false;
        }
        if (!has_part) {
          part = m;  // never answered
          has_part = true;
        }
        return true;
      };
    }
    driver.send(bot.a->client,
                td_api::make_object<td_api::preliminaryUploadFile>(td_api::make_object<td_api::inputFileLocal>(path),
                                                                   td_api::make_object<td_api::fileTypeDocument>(), 1));
    bool is_media = is_started && driver.wait([&] { return has_part.load(); }, 30) &&
                    std::none_of(bot.S, bot.S + 3, [&](uint64 S) { return S == part.session_id; });
    baseline(is_media && fails(bot, part.key_id, part.session_id, 800),
             "in a session for files an old update fails the session, also with xcontinue_main_sessions");
    close_instance(driver, *bot.a);
    bot.dc->stop();
  }
}

int main(int argc, char **argv) {
  if (argc < 4) {
    std::printf(
        "Usage: %s <work dir> <telegram_api.tl> <mtproto_api.tl> "
        "[--only=C0,C1,C7,C5,C9b,C13,C14,C15,C16,C17,W23,C10,C11,C12,R0,R8,R3,R9,R9b,R9c,R9d,R10,R11,R12,R12b,R12c,R13,R14,orders,W1,.."
        ".] "
        "| [--day-seeds=<seed>[,<seed>...] [--day-hours=<hours>] [--day-drop-own-key] "
        "[--day-old-share=<0-1>]]\n",
        argv[0]);
    return 2;
  }
  string work_dir = argv[1];
  load_tl_names(argv[2], false);
  load_tl_names(argv[3], true);
  string only;
  string day_seeds;
  double day_hours = 26;
  bool day_drop_own_key = false;
  double day_old_share = -1;
  size_t closed_length = 4;
  for (int i = 4; i < argc; i++) {
    string arg = argv[i];
    if (arg.substr(0, 7) == "--only=") {
      only = arg.substr(7);
    } else if (arg.substr(0, 12) == "--day-seeds=") {
      day_seeds = arg.substr(12);
    } else if (arg.substr(0, 12) == "--day-hours=") {
      day_hours = std::atof(arg.c_str() + 12);
    } else if (arg == "--day-drop-own-key") {
      day_drop_own_key = true;
    } else if (arg.substr(0, 16) == "--closed-length=") {
      closed_length = static_cast<size_t>(std::atoi(arg.c_str() + 16));
    } else if (arg.substr(0, 16) == "--day-old-share=") {
      day_old_share = std::atof(arg.c_str() + 16);
    }
  }
  td::mkpath(work_dir + "/").ensure();

  auto rsa = generate_rsa_key();
  setenv("XTEST_RSA_PUBLIC_KEY", rsa.public_pem.c_str(), 1);
  auto fingerprint = td::mtproto::RSA::from_pem_public_key(rsa.public_pem).move_as_ok().get_fingerprint();

  td::ClientManager::execute(td_api::make_object<td_api::setLogStream>(
      td_api::make_object<td_api::logStreamFile>(work_dir + "/tdlib.log", 1 << 30, false)));
  // CONTINUATION_TEST_VERBOSITY: a higher verbosity of tdlib.log for debugging; the checks see the lines up to 2
  auto verbosity = std::getenv("CONTINUATION_TEST_VERBOSITY");
  td::ClientManager::execute(
      td_api::make_object<td_api::setLogVerbosityLevel>(verbosity == nullptr ? 2 : std::atoi(verbosity)));
  td::ClientManager::set_log_message_callback(2, on_log_message);

  if (!day_seeds.empty()) {
    // the day run moves the clock of the process, so it runs alone (day_run.h)
    bool ok = run_day(rsa, fingerprint, work_dir, day_seeds, day_hours, day_drop_own_key, day_old_share);
    std::printf("%s\n", ok ? "ALL OK" : "FAILED");
    std::fflush(stdout);
    std::_Exit(ok ? 0 : 1);
  }

  Driver driver;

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

    // msgs_state_req about two queries, which the server read, one, which was lost between them with its connection,
    // and one, which wasn't sent yet
    const uint64 S2 = S + 1;
    auto c4 = td::make_unique<RawClient>(server->port, RAW_KEY, raw_key);
    vector<uint64> asked{next_id(), next_id(), next_id(), next_id()};
    c4->send(S2, asked[0], 1, query);
    wait_for([&] { return server->session(RAW_KEY, S2).last_msg_id == asked[0]; }, 5);
    c4->close();
    auto c5 = td::make_unique<RawClient>(server->port, RAW_KEY, raw_key);
    c5->send(S2, asked[2], 3, query);
    vector<string> items;
    for (auto msg_id : asked) {
      items.push_back(Tl().i64(msg_id).s);
    }
    c5->send(S2, next_id(), 5, Tl().i32(0xda69fb52).vec(items).s);
    wait_for([&] { return server->events("state", S2).size() == asked.size(); }, 5);
    vector<int32> states;
    for (auto &event : server->events("state", S2)) {
      states.push_back(event.value);
    }
    baseline(
        states == vector<int32>{4, 2, 4, 3},
        "msgs_state_info says \"received\" only for the queries, which the server read, also if a later one than the "
        "lost query arrived first on the new connection");
    c5->close();
    dc.stop();
  }

  // ================================================================== td-patch 0008
  if (want(only, "C1")) {
    run_handover(driver, rsa, fingerprint, work_dir, true);
  }
  if (want(only, "C7")) {
    run_handover(driver, rsa, fingerprint, work_dir, false);
  }
  if (want(only, "C5")) {
    run_forgotten_and_refused(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "C9b")) {
    run_refused_at_once(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "C13")) {
    run_big_answer(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "W23")) {
    run_w23(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "C10")) {
    run_early(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "C11")) {
    run_failed(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "C12")) {
    run_two_bots(driver, rsa, fingerprint, work_dir);
  }
  // ================================================================== the main session #0 at the cut (RC2, step 2)
  if (want(only, "R0")) {
    run_first_session(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "R8")) {
    run_release_cancel(driver, rsa, fingerprint, work_dir);
  }
  // ================================================================== the relay of pushes (RC2, step 3)
  if (want(only, "R3")) {
    // the instances run in one ConcurrentScheduler, as in the server (see Driver)
    Driver actor_driver(true);
    run_relay(actor_driver, rsa, fingerprint, work_dir);
  }
  // ================================================================== the review fixes of stage 5
  if (want(only, "R9")) {
    Driver actor_driver(true);
    run_successor_failures(actor_driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "R9b")) {
    Driver actor_driver(true);
    run_takeover(actor_driver, rsa, fingerprint, work_dir);
  }
  for (const char *scenario : {"R9c", "R9d"}) {
    if (want(only, scenario)) {
      Driver actor_driver(true);
      run_failure_after_close(actor_driver, rsa, fingerprint, work_dir, string(scenario) == "R9d");
    }
  }
  if (want(only, "R10")) {
    run_markers(driver, rsa, fingerprint, work_dir);
  }
  if (want(only, "R11")) {
    Driver actor_driver(true);
    run_old_seq_limit(actor_driver, rsa, fingerprint, work_dir);
  }
  for (const char *scenario : {"R12", "R12b", "R12c"}) {
    if (want(only, scenario)) {
      Driver actor_driver(true);
      run_resize_old_seq_limit(actor_driver, rsa, fingerprint, work_dir, scenario);
    }
  }
  if (want(only, "R13")) {
    Driver actor_driver(true);
    run_take_back_get_difference(actor_driver, rsa, fingerprint, work_dir);
  }

  // report RC2, 6.6: the scenarios W1-W37 in every order of their held events (all_orders.h)
  if (want(only, "R14")) {
    run_old_updates(driver, Context{rsa, fingerprint, work_dir});
  }
  // ================================================================== closed connections and refusals
  for (const char *scenario : {"C14", "C15", "C16", "C17"}) {
    if (want(only, scenario)) {
      Driver actor_driver(true);
      Context context{rsa, fingerprint, work_dir};
      switch (scenario[2]) {
        case '4':
          run_healthy_session(actor_driver, context);
          break;
        case '5':
          run_silent_connections(actor_driver, context);
          break;
        case '6':
          run_strict_server(actor_driver, context);
          break;
        default:
          run_event_sequences(actor_driver, context, closed_length);
      }
    }
  }
  run_all_orders(rsa, fingerprint, work_dir, only);

  std::printf("baseline: %d passed, %d failed; today: %d passed, %d failed; continuation: %d passed, %d failed\n",
              baseline_passed, baseline_failed, today_passed, today_failed, continuation_passed, continuation_failed);
  bool ok = baseline_failed == 0 && today_failed == 0 && continuation_failed == 0 &&
            baseline_passed + today_passed + continuation_passed > 0;
  std::printf("%s\n", ok ? "ALL OK" : "FAILED");
  std::fflush(stdout);
  std::_Exit(ok ? 0 : 1);
}

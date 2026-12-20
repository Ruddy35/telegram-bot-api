//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//

// Test-only tool for test/restart/repeated_message_test.py: the fake DC of handover/fake_dc.h, through which the TDLib
// instances of a bot of a real Bot API server receive pushed updates without network. It writes the database of the
// bot, authorized with the fake keys of the fake DC and with the fake DC as its SOCKS5 proxy, into the directory of the
// bot in the working directory of a server, which isn't started yet; then it answers the queries of TDLib, which are
// needed for updates, and pushes updates on commands from stdin. Must never be used with real bot databases.
//
// Usage: restart-test-fake-dc <directory of the bot> <bot user identifier> <telegram_api.tl> <mtproto_api.tl>
//                             [--handover <file>]
//
// With --handover (test/restart/continuation_test.py) the fake DC serves both TDLib instances of a hot handover: it
// runs the MTProto session layer of a server (FakeDc::set_session_layer), the bot has session_count 4 with bound
// temporary keys of its main sessions #0-#3 in the database, and the key exchange runs with a test RSA key, whose
// public key is written to the file in PEM; TDLib trusts it only with the test-only patch
// handover/0007-test-only-trust-test-rsa-key.patch and the environment variable XTEST_RSA_PUBLIC_KEY, so that the old
// instance prepares the key of the new one. updates.getDifference returns the messages pushed with mpush after its PTS.
//
// Writes "port <port>", when the database is written and the fake DC listens, and then a line for each event:
//   query <name>               a query of TDLib with the main key; updates.getState is answered with the PTS 100,
//                              updates.getDifference with differenceEmpty, help.getConfig and help.getNearestDc as a
//                              server does, messages.sendMessage with updateShortSentMessage of the command sent, and
//                              other queries with the error 400 FAKE_DC_UNSUPPORTED
//   pushed <message> <pts>     after a command push or outgoing; "push failed" if there is no connection
// Commands, one per line:
//   push <message> <pts>       updateNewMessage of a new incoming text message of the user 5000001 in the private
//                              chat with the bot, with the server message identifier and the PTS, pts_count 1, to the
//                              newest open connection of the session of the last query; a message pushed again has the
//                              date of its first push
//   outgoing <message> <pts>   the same for an outgoing message of the bot to the user, with the date of the message
//                              sent with this identifier
//   sent <message> <pts>       the answer to the next messages.sendMessage
//   callback <query>           updateBotCallbackQuery of the user with the query identifier on the message 5 to the
//                              session of the last query: "pushed callback <query>"
//   hold <query name>          the queries with the name aren't answered anymore
// Commands with --handover; <session> is k<n> for the newest session of the temporary key of the main session #n or
// s for the newest session of a key created by the key exchange (the key of the new instance):
//   mpush <session> <message> [omit]      updateNewMessage of a new incoming message with the next PTS, which
//                                          updates.getDifference returns, unless omit; to the session, queued if it has
//                                          no live connection: "mpushed <message> <pts> <session_id>"
//   qpush <session> <query> [lose_acks]   updateBotCallbackQuery with the query identifier; with lose_acks its
//                                          acknowledgements are lost, so the session sends it again on every new
//                                          connection: "qpushed <query> <session_id>"
//   mpush-offline, qpush-offline           the same, when the session has no live connection anymore:
//                                          "mpushed ..." or "qpushed ..." with "offline" at the end
//   sessions                               "session <k<n>|s|-> <session_id> <live 0|1> <outbox size>" for each session,
//                                          then "sessions end"
//   events                                 "event <kind> <k<n>|s|-> <session_id> <value>" for each session event since
//                                          the last command, then "events end"
//   hold <query name>                      the queries with the name aren't answered until release, so that the
//                                          instance, which sent them, has an active request
//   release [<session>]                    answers the held queries (with a session, only those sent in it, and the
//                                          next queries are still held) with the error 400 FAKE_DC_RELEASED:
//                                          "released <n>"
//   quit

#include "handover/fake_dc.h"

#include "td/mtproto/RSA.h"

#include "td/utils/BigNum.h"
#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/Slice.h"

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::mutex output_mutex;

void say(const std::string &line) {
  std::lock_guard<std::mutex> guard(output_mutex);
  std::printf("%s\n", line.c_str());
  std::fflush(stdout);
}

const td::int64 USER_ID = 5000001;

// message#7600b9d3 in the private chat with the user: flags, flags2, id, from_id of an outgoing message with the flag
// out, peer_id, date, message
std::string tl_private_message(td::int32 message_id, td::int64 bot_user_id, bool is_outgoing, td::int32 date) {
  fake_dc::Tl tl;
  tl.i32(0x7600b9d3).i32(is_outgoing ? (1 << 1) | (1 << 8) : 0).i32(0).i32(static_cast<td::uint32>(message_id));
  if (is_outgoing) {
    tl.i32(0x59511722).i64(static_cast<td::uint64>(bot_user_id));
  }
  return tl.i32(0x59511722)
      .i64(static_cast<td::uint64>(USER_ID))
      .i32(static_cast<td::uint32>(date))
      .raw(fake_dc::tl_string("message " + td::to_string(message_id)))
      .s;
}

// a test RSA key of the key exchange
struct TestRsaKey {
  td::BigNum n;
  td::BigNum d;
  std::string public_pem;
};

td::BigNum to_big_num(const BIGNUM *x) {
  std::string binary(static_cast<size_t>(BN_num_bytes(x)), '\0');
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
  result.public_pem = std::string(data, static_cast<size_t>(size));
  BIO_free(bio);
  EVP_PKEY_free(key);
  return result;
}

// the bound temporary keys of the main sessions of the bot in its database
const td::uint64 TMP_KEY_BASE = 0x7000000001;
const int SESSION_COUNT = 4;

fake_dc::TmpKey tmp_key(int slot) {
  return {"SessionProxy:2:main#" + td::to_string(slot), TMP_KEY_BASE + static_cast<td::uint64>(slot),
          std::string(256, static_cast<char>('A' + slot))};
}

// the fake DC of --handover: the session layer, getDifference by PTS, pushes to chosen sessions
class HandoverDc {
 public:
  HandoverDc(fake_dc::FakeDc &dc, td::int64 bot_user_id) : dc_(dc), bot_user_id_(bot_user_id) {
  }

  void handle(fake_dc::FakeDc &dc, const fake_dc::WireMessage &m) {
    if ((m.key != "temp" && m.key != "main") || !m.is_query) {
      return;
    }
    say("query " + m.name + " " + get_slot(m.key_id));
    std::lock_guard<std::mutex> guard(mutex_);
    auto date = static_cast<td::int32>(fake_dc::now());
    std::string answer;
    if (m.name == "auth.bindTempAuthKey" || m.name == "auth.dropTempAuthKeys" || m.name == "bots.setBotCommands") {
      answer = fake_dc::tl_bool_true();
    } else if (m.name == "help.getConfig") {
      answer = fake_dc::tl_config(SESSION_COUNT, date);
    } else if (m.name == "updates.getState") {
      answer = fake_dc::tl_updates_state(state_pts_, 50, date);
    } else if (m.name == "updates.getDifference") {
      auto pts = m.int_args.empty() ? 0 : m.int_args[0];
      std::vector<std::string> messages;
      std::string returned;
      for (auto &logged : pts_log_) {
        if (logged.pts > pts && !logged.omit) {
          messages.push_back(message(logged.message_id));
          returned += " " + td::to_string(logged.message_id);
        }
      }
      answer = state_pts_ > pts ? fake_dc::tl_difference(messages, {fake_dc::tl_user(USER_ID)},
                                                         fake_dc::tl_updates_state(state_pts_, 50, date))
                                : fake_dc::tl_difference_empty(date, 1);
      say("difference " + td::to_string(pts) + " " + td::to_string(state_pts_) + returned);
    } else if (m.name == "help.getNearestDc") {
      answer = fake_dc::tl_nearest_dc();
    } else if (m.name == held_name_) {
      held_.emplace_back(m.session_id, m.msg_id);
      return;
    } else if (m.name == "users.getUsers") {
      std::vector<std::string> users;
      for (auto user_id : m.long_args) {
        users.push_back(fake_dc::tl_user(user_id));
      }
      answer = fake_dc::Tl().vec(users).s;
    } else {
      answer = fake_dc::tl_rpc_error(400, "FAKE_DC_UNSUPPORTED");
    }
    dc.send_result_to_session(m.session_id, m.msg_id, answer);
  }

  // returns false for an unknown command
  bool on_command(const std::string &command, std::istringstream &in) {
    if (command == "sessions") {
      for (auto &info : dc_.sessions()) {
        say("session " + get_slot(info.key_id) + " " + td::to_string(info.session_id) + " " +
            (info.is_live ? "1" : "0") + " " + td::to_string(info.unacked.size()));
      }
      say("sessions end");
      return true;
    }
    if (command == "events") {
      auto events = dc_.session_events();
      for (size_t i = reported_event_count_; i < events.size(); i++) {
        auto &event = events[i];
        say("event " + event.kind + " " + get_slot(event.key_id) + " " + td::to_string(event.session_id) + " " +
            td::to_string(event.value));
      }
      reported_event_count_ = events.size();
      say("events end");
      return true;
    }
    if (command == "hold") {
      std::lock_guard<std::mutex> guard(mutex_);
      in >> held_name_;
      return true;
    }
    if (command == "release") {
      std::string slot;
      in >> slot;
      auto session_id = slot.empty() ? 0 : find_session(slot).second;
      std::vector<std::pair<td::uint64, td::uint64>> held;
      {
        std::lock_guard<std::mutex> guard(mutex_);
        if (slot.empty()) {
          held = std::move(held_);
          held_.clear();
          held_name_.clear();
        } else {
          std::vector<std::pair<td::uint64, td::uint64>> kept;
          for (auto &query : held_) {
            (query.first == session_id ? held : kept).push_back(query);
          }
          held_ = std::move(kept);
        }
      }
      for (auto &query : held) {
        dc_.send_result_to_session(query.first, query.second, fake_dc::tl_rpc_error(400, "FAKE_DC_RELEASED"));
      }
      say("released " + td::to_string(held.size()));
      return true;
    }
    bool is_message = command == "mpush" || command == "mpush-offline";
    bool is_query = command == "qpush" || command == "qpush-offline";
    if (!is_message && !is_query) {
      return false;
    }
    Push push;
    std::string option;
    in >> push.slot >> push.id >> option;
    push.is_message = is_message;
    push.flag = option == (is_message ? "omit" : "lose_acks");
    auto session = find_session(push.slot);
    if (session.second == 0) {
      say("push failed: no session " + push.slot);
      return true;
    }
    push.key_id = session.first;
    push.session_id = session.second;
    if (command.size() > 6) {
      // when the session, which is live now, has no live connection anymore
      std::lock_guard<std::mutex> guard(mutex_);
      pending_.push_back(push);
      return true;
    }
    do_push(push, false);
    return true;
  }

  // pushes the pending pushes, whose sessions have no live connection anymore
  void check_pending() {
    std::vector<Push> ready;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      if (pending_.empty()) {
        return;
      }
      auto open = dc_.open_sessions();
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (open.count(it->session_id) == 0) {
          ready.push_back(*it);
          it = pending_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto &push : ready) {
      do_push(push, true);
    }
  }

 private:
  static constexpr td::int64 USER_ID = 5000001;
  struct Push {
    std::string slot;
    td::int64 id = 0;
    bool is_message = false;
    bool flag = false;  // omit or lose_acks
    td::uint64 key_id = 0;
    td::uint64 session_id = 0;
  };
  struct LoggedMessage {
    td::int32 message_id;
    td::int32 pts;
    bool omit;  // updates.getDifference covers its PTS, but doesn't return it
  };

  fake_dc::FakeDc &dc_;
  td::int64 bot_user_id_;
  std::mutex mutex_;
  td::int32 date_ = static_cast<td::int32>(fake_dc::now());
  td::int32 state_pts_ = 100;
  std::vector<LoggedMessage> pts_log_;
  std::vector<Push> pending_;
  size_t reported_event_count_ = 0;
  std::string held_name_;                                // see hold
  std::vector<std::pair<td::uint64, td::uint64>> held_;  // (session_id, msg_id) of the held queries

  std::string message(td::int32 message_id) const {
    return fake_dc::tl_message(message_id, USER_ID, date_, "message " + td::to_string(message_id));
  }

  static std::string get_slot(td::uint64 key_id) {
    if (key_id >= TMP_KEY_BASE && key_id < TMP_KEY_BASE + SESSION_COUNT) {
      return "k" + td::to_string(key_id - TMP_KEY_BASE);
    }
    return key_id == 0 || (key_id >= fake_dc::main_key_id(1) && key_id <= fake_dc::main_key_id(5)) ? "-" : "s";
  }

  // (key_id, session_id) of the session, which used the key last
  std::pair<td::uint64, td::uint64> find_session(const std::string &slot) {
    std::pair<td::uint64, td::uint64> result{0, 0};
    int connection = -1;
    for (auto &info : dc_.sessions()) {
      if (get_slot(info.key_id) == slot && info.connection > connection) {
        connection = info.connection;
        result = {info.key_id, info.session_id};
      }
    }
    return result;
  }

  void do_push(const Push &push, bool is_offline) {
    std::string body;
    std::string event;
    if (push.is_message) {
      std::lock_guard<std::mutex> guard(mutex_);
      auto message_id = static_cast<td::int32>(push.id);
      pts_log_.push_back({message_id, ++state_pts_, push.flag});
      body = fake_dc::tl_updates({fake_dc::tl_update_new_message(message(message_id), state_pts_)}, date_,
                                 {fake_dc::tl_user(USER_ID)});
      event = "mpushed " + td::to_string(push.id) + " " + td::to_string(state_pts_);
    } else {
      body = fake_dc::tl_updates(
          {fake_dc::tl_update_bot_callback_query(push.id, USER_ID, 5, "q" + td::to_string(push.id))}, date_,
          {fake_dc::tl_user(USER_ID)});
      event = "qpushed " + td::to_string(push.id);
    }
    auto msg_id = dc_.push_to_session(push.key_id, push.session_id, body);
    if (msg_id == 0) {
      say("push failed: unknown session " + push.slot);
      return;
    }
    if (!push.is_message && push.flag) {
      dc_.lose_acks(msg_id);
    }
    say(event + " " + td::to_string(push.session_id) + (is_offline ? " offline" : ""));
  }
};

int run_handover(const std::string &dir, td::int64 bot_user_id, const std::string &key_file) {
  auto rsa = generate_rsa_key();
  auto fingerprint = td::mtproto::RSA::from_pem_public_key(rsa.public_pem).move_as_ok().get_fingerprint();
  td::write_file(key_file, rsa.public_pem).ensure();
  std::map<td::uint64, std::pair<std::string, std::string>> keys;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    keys[fake_dc::main_key_id(dc_id)] = {"main", fake_dc::main_key(dc_id)};
  }
  std::vector<fake_dc::TmpKey> tmp_keys;
  for (int slot = 0; slot < SESSION_COUNT; slot++) {
    tmp_keys.push_back(tmp_key(slot));
    keys[tmp_keys.back().id] = {"temp", tmp_keys.back().key};
  }
  fake_dc::FakeDc dc(std::move(keys));
  dc.set_rsa_key(rsa.n.clone(), rsa.d.clone(), fingerprint);
  dc.set_auto_service(true);
  dc.set_session_layer(true);
  HandoverDc server(dc, bot_user_id);
  dc.set_query_handler(
      [&server](fake_dc::FakeDc &fake_dc, const fake_dc::WireMessage &m) { server.handle(fake_dc, m); });
  auto port = dc.start();
  fake_dc::create_fake_db(dir, SESSION_COUNT, tmp_keys, port);
  fake_dc::with_pmc(dir, [&](auto &pmc, auto &config) { pmc.set("my_id", td::to_string(bot_user_id)); });
  std::atomic<bool> stop{false};
  std::thread watcher([&] {
    while (!stop) {
      server.check_pending();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  });
  say("port " + td::to_string(port));

  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream in(line);
    std::string command;
    in >> command;
    if (command == "quit") {
      break;
    }
    if (!server.on_command(command, in)) {
      say("unknown command " + command);
    }
  }
  stop = true;
  watcher.join();
  dc.stop();
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc != 5 && !(argc == 7 && std::string(argv[5]) == "--handover")) {
    std::printf(
        "Usage: %s <directory of the bot> <bot user identifier> <telegram_api.tl> <mtproto_api.tl> [--handover "
        "<file>]\n",
        argv[0]);
    return 2;
  }
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(WARNING));  // the binlog of the database logs its writes otherwise
  std::string dir = argv[1];
  auto bot_user_id = td::to_integer<td::int64>(td::Slice(argv[2]));
  fake_dc::load_tl_names(argv[3], false);
  fake_dc::load_tl_names(argv[4], true);
  if (argc == 7) {
    return run_handover(dir, bot_user_id, argv[6]);
  }

  std::map<td::uint64, std::pair<std::string, std::string>> keys;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    keys[fake_dc::main_key_id(dc_id)] = {"main", fake_dc::main_key(dc_id)};
  }
  fake_dc::FakeDc dc(std::move(keys));
  std::atomic<td::uint64> last_session{0};
  std::mutex sent_mutex;
  td::int32 sent_message_id = 0;
  td::int32 sent_pts = 0;
  std::map<td::int32, td::int32> dates;  // message identifier -> the date of the sent or first pushed message
  std::string held_name;                 // see hold, under sent_mutex
  dc.set_auto_service(true);             // pings are answered, so that TDLib keeps its connection during long waits
  dc.set_query_handler([&](fake_dc::FakeDc &fake_dc, const fake_dc::WireMessage &m) {
    if (m.key != "main" || !m.is_query) {
      return;
    }
    last_session = m.session_id;
    say("query " + m.name);
    {
      std::lock_guard<std::mutex> guard(sent_mutex);
      if (m.name == held_name) {
        return;
      }
    }
    auto date = static_cast<td::int32>(fake_dc::now());
    std::string answer;
    if (m.name == "updates.getState") {
      answer = fake_dc::tl_updates_state(100, 50, date);
    } else if (m.name == "updates.getDifference") {
      answer = fake_dc::tl_difference_empty(date, 1);
    } else if (m.name == "help.getConfig") {
      answer = fake_dc::tl_config(0, date);
    } else if (m.name == "help.getNearestDc") {
      answer = fake_dc::tl_nearest_dc();
    } else if (m.name == "messages.sendMessage") {
      std::lock_guard<std::mutex> guard(sent_mutex);
      if (sent_message_id != 0) {
        answer = fake_dc::tl_short_sent_message(sent_message_id, sent_pts, date);
        dates[sent_message_id] = date;
        sent_message_id = 0;
      }
    }
    if (answer.empty()) {
      // TDLib closes the connection after a query without an answer for 60 seconds
      answer = fake_dc::tl_rpc_error(400, "FAKE_DC_UNSUPPORTED");
    }
    fake_dc.send_result(m.connection, m.msg_id, answer);
  });
  auto port = dc.start();
  fake_dc::create_fake_db(dir, 0, {}, port);
  fake_dc::with_pmc(dir, [&](auto &pmc, auto &config) { pmc.set("my_id", td::to_string(bot_user_id)); });
  say("port " + td::to_string(port));

  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream in(line);
    std::string command;
    in >> command;
    if (command == "hold") {
      std::lock_guard<std::mutex> guard(sent_mutex);
      in >> held_name;
      continue;
    }
    td::int32 message_id = 0;
    td::int32 pts = 0;
    td::int64 query_id = 0;
    if (command == "callback") {
      in >> query_id;
    } else {
      in >> message_id >> pts;
    }
    if (command == "quit") {
      break;
    }
    if (command == "sent") {
      std::lock_guard<std::mutex> guard(sent_mutex);
      sent_message_id = message_id;
      sent_pts = pts;
      continue;
    }
    if (command != "push" && command != "outgoing" && command != "callback") {
      say("unknown command " + command);
      continue;
    }
    // the newest open connection of the session of the last query: TDLib may reconnect without a query
    int connection = 0;
    for (auto &life : dc.connection_lives()) {
      if (life.close_time == 0 && life.session_id == last_session && life.session_id != 0) {
        connection = std::max(connection, life.id);
      }
    }
    auto date = static_cast<td::int32>(fake_dc::now());
    if (command == "callback") {
      auto update = fake_dc::tl_update_bot_callback_query(query_id, USER_ID, 5, "q" + td::to_string(query_id));
      bool is_pushed =
          connection != 0 && dc.send_push(connection, fake_dc::tl_updates({update}, date, {fake_dc::tl_user(USER_ID)}));
      say(is_pushed ? "pushed callback " + td::to_string(query_id) : std::string("push failed"));
      continue;
    }
    {
      // a message has the date of its sending or of its first push, like a repeated update of Telegram; otherwise TDLib
      // logs an error about the changed date of a sent message
      std::lock_guard<std::mutex> guard(sent_mutex);
      auto it = dates.find(message_id);
      if (it != dates.end()) {
        date = it->second;
      } else {
        dates[message_id] = date;
      }
    }
    auto update =
        fake_dc::tl_update_new_message(tl_private_message(message_id, bot_user_id, command == "outgoing", date), pts);
    if (connection != 0 && dc.send_push(connection, fake_dc::tl_updates({update}, date, {fake_dc::tl_user(USER_ID)}))) {
      say("pushed " + td::to_string(message_id) + " " + td::to_string(pts));
    } else {
      std::string lives;
      for (auto &life : dc.connection_lives()) {
        lives += " " + td::to_string(life.id) + ":" + td::to_string(life.session_id) + ":" +
                 (life.close_time == 0 ? "open" : "closed");
      }
      say("push failed: no open connection of the session " + td::to_string(last_session.load()) + ";" + lives);
    }
  }
  dc.stop();
  return 0;
}

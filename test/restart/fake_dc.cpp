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
//   quit

#include "handover/fake_dc.h"

#include "td/utils/common.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/Slice.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>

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

}  // namespace

int main(int argc, char **argv) {
  if (argc != 5) {
    std::printf("Usage: %s <directory of the bot> <bot user identifier> <telegram_api.tl> <mtproto_api.tl>\n", argv[0]);
    return 2;
  }
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(WARNING));  // the binlog of the database logs its writes otherwise
  std::string dir = argv[1];
  auto bot_user_id = td::to_integer<td::int64>(td::Slice(argv[2]));
  fake_dc::load_tl_names(argv[3], false);
  fake_dc::load_tl_names(argv[4], true);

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
  dc.set_auto_service(true);             // pings are answered, so that TDLib keeps its connection during long waits
  dc.set_query_handler([&](fake_dc::FakeDc &fake_dc, const fake_dc::WireMessage &m) {
    if (m.key != "main" || !m.is_query) {
      return;
    }
    last_session = m.session_id;
    say("query " + m.name);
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
    td::int32 message_id = 0;
    td::int32 pts = 0;
    in >> command >> message_id >> pts;
    if (command == "quit") {
      break;
    }
    if (command == "sent") {
      std::lock_guard<std::mutex> guard(sent_mutex);
      sent_message_id = message_id;
      sent_pts = pts;
      continue;
    }
    if (command != "push" && command != "outgoing") {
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

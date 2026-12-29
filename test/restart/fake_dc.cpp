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
//                             [--handover <file> [<number of main sessions>]]
//
// With --handover (test/restart/continuation_test.py) the fake DC serves both TDLib instances of a hot handover: it
// runs the MTProto session layer of a server (FakeDc::set_session_layer), the bot has session_count 4 (or the given
// number) with bound temporary keys of all its main sessions in the database, and the key exchange runs with a test RSA
// key, whose public key is written to the file in PEM; TDLib trusts it only with the test-only patch
// handover/0007-test-only-trust-test-rsa-key.patch and the environment variable XTEST_RSA_PUBLIC_KEY, so that the old
// instance prepares the key of the new one. updates.getDifference returns the messages pushed with mpush and the edits
// pushed with epush after its PTS, and updates.getChannelDifference the posts and messages of cpush and gpush after the
// PTS of the channel.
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
// Commands with --handover; <session> is k<n> for the session of the temporary key of the main session #n or s for the
// one of a key created by the key exchange (the key of the new instance): of the sessions of the key it is the one, to
// which the server sends the updates, whose last query outside of invokeWithoutUpdates came last (handover/fake_dc.h):
//   mpush <session> <message> [omit|lose_acks]
//                                          updateNewMessage of a new incoming message with the next PTS, which
//                                          updates.getDifference returns, unless omit; to the session, queued if it has
//                                          no live connection: "mpushed <message> <pts> <session_id>"; lose_acks: see
//                                          qpush
//   qpush <session> <query> [lose_acks]   updateBotCallbackQuery with the query identifier; with lose_acks its
//                                          acknowledgements are lost, so the session sends it again on every new
//                                          connection: "qpushed <query> <session_id>"
//   epush <session> <message> <edit_date> [omit|hide]
//                                          updateEditMessage of the message of mpush, edited at the date, with the next
//                                          PTS, which updates.getDifference returns as an other update, unless omit:
//                                          "epushed <message> <edit_date> <pts> <session_id>"; with hide the date of
//                                          the edit is hidden (the flag edit_hide of the message)
//   ipush <session> <result> [lose_acks]   updateBotInlineSend, a chosen inline result r<result> of the user without a
//                                          sequence: "ipushed <result> <session_id>"
//   newer <session>                        2100 newer updates, which change nothing, so that the updates pushed before
//                                          them are older than all, which the session remembers; from now on their
//                                          acknowledgements aren't lost: "newer sent <session_id>"
//   ppush <session> <poll>                 updateMessagePoll with the poll <poll> and its results, a poll state
//                                          without a sequence: "ppushed <poll> <session_id>"
//   cpush <session> <post> [omit]          updateNewChannelMessage of a post of the broadcast channel 1000000001 with
//                                          its next PTS, which updates.getChannelDifference returns, unless omit:
//                                          "cpushed <post> <channel pts> <session_id>"
//   gpush <session> <message> [omit]       the same for a message of the user in the supergroup 1000000002:
//                                          "gpushed <message> <channel pts> <session_id>"
//   mpush-offline, qpush-offline, ...      the same, when the session has no live connection anymore:
//                                          "mpushed ..." or "qpushed ..." and so on with "offline" at the end
//   sessions                               "session <k<n>|s|-> <session_id> <live 0|1> <outbox size> <pushes 0|1>" for
//                                          each session, the last number tells, whether the pushes go to it, then
//                                          "sessions end"
//   events                                 "event <kind> <k<n>|s|-> <session_id> <value>" for each session event since
//                                          the last command, then "events end"
//   hold <query name>                      the queries with the name aren't answered until release, so that the
//                                          instance, which sent them, has an active request; several names can be held
//   release [<session> [<query name>]]     answers the held queries (with a session, only those sent in it, with a
//                                          name, only those with it, and the next queries are still held) with the
//                                          error 400 FAKE_DC_RELEASED, and a held updates.getDifference or
//                                          updates.getChannelDifference with its difference: "released <n>"
//   release-query <query name>             the same for the held queries with the name, which isn't held anymore
//   release-held <query name>              the same, but the next queries with the name are still held
//   rpush <session> <message>              updateNewMessage of the message of mpush again with its PTS, as Telegram
//                                          repeats an update: "rpushed <message> <pts> <session_id>"
//   mpush-gap <session> <message> [omit]   mpush with the PTS after the next one, whose update (a deletion of an
//                                          unknown message) isn't pushed, so that the instance holds the message and
//                                          fills the gap with updates.getDifference: "mpushed <message> <pts>
//                                          <session_id>"
//   cpush-gap, gpush-gap                   cpush and gpush after a gap in the PTS of the channel, which the instance
//                                          fills with updates.getChannelDifference
//   send <message> [postpone] [omit]       the next messages.sendMessage to the user, the channel 1000000001 or the
//                                          supergroup 1000000002 creates an own message with the identifier and the next
//                                          PTS: "sent <message> <pts> <session_id>"; the answer is as of the Telegram
//                                          server, or with postpone the error 500 POSTPONED_TIMEOUT, although the
//                                          message was created. A query with the random_id of a created message is
//                                          answered with this message, pts_count 0 and the current PTS: "sent again
//                                          <message> <pts> <session_id>". updates.getDifference, its repairs and
//                                          updates.getChannelDifference return an own message with updateMessageID, or
//                                          don't return it with omit
//   message-ids <on|off>                   whether the differences return own messages with updateMessageID, as the
//                                          Telegram server does and as by default
//   chats                                  from now on the DC knows the chats of ChatIds and answers the queries about them
//                                          (users.getUsers, messages.getChats, channels.getChannels,
//                                          contacts.resolveUsername, channels.getParticipant, channels.getParticipants)
//                                          and messages.setTyping; a released query with one of the names gets its
//                                          answer instead of the error FAKE_DC_RELEASED
//   title <id> <title>                     the title of the chat of ChatIds or the first name of the user from now on:
//                                          "titled <id>"
//   bpush <session> <user>                 updateBotStopped of the user with the next QTS: "bpushed <user> <qts>
//                                          <session_id>"
//   kpush <session> <id> <count>           updates without an update, whose users or chats are the count chats of
//                                          ChatIds from id, so that TDLib knows them, but creates no chats: "kpushed <id>
//                                          <session_id>"
//   port <session>                         "port <session> <port>": the port of the client of its connection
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
#include <utility>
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
int session_count = 4;

fake_dc::TmpKey tmp_key(int slot) {
  return {"SessionProxy:2:main#" + td::to_string(slot), TMP_KEY_BASE + static_cast<td::uint64>(slot),
          std::string(256, static_cast<char>('A' + slot))};
}

// the fake DC of --handover: the session layer, getDifference by PTS, pushes to chosen sessions
class HandoverDc {
 public:
  HandoverDc(fake_dc::FakeDc &dc, td::int64 bot_user_id) : dc_(dc), bot_user_id_(bot_user_id) {
  }

  // the chats of the command chats: the kind of a chat is known from its identifier
  struct ChatIds {
    static constexpr td::int64 USER = 6000000000;
    static constexpr td::int64 BOT = 7000000000;
    static constexpr td::int64 GROUP = 8000000;  // a basic group
    static constexpr td::int64 SUPERGROUP = 1100000000;
    static constexpr td::int64 CHANNEL = 1200000000;  // a broadcast channel
    static constexpr td::int64 COUNT = 1000000;

    static bool is(td::int64 first, td::int64 id) {
      return first <= id && id < first + COUNT;
    }
    static bool is_user(td::int64 id) {
      return is(USER, id) || is(BOT, id);
    }
  };

  void handle(fake_dc::FakeDc &dc, const fake_dc::WireMessage &m) {
    if ((m.key != "temp" && m.key != "main") || !m.is_query) {
      return;
    }
    say("query " + m.name + " " + get_slot(m.key_id));
    std::lock_guard<std::mutex> guard(mutex_);
    auto date = static_cast<td::int32>(fake_dc::now());
    std::string answer;
    if (m.name == "messages.sendMessage" && m.long_args.size() == 2 && create_own_message(m)) {
      // the message was created, but the query failed
      answer = fake_dc::tl_rpc_error(500, "POSTPONED_TIMEOUT");
      dc.send_result_to_session(m.session_id, m.msg_id, answer);
      return;
    }
    if (held_names_.count(m.name) != 0) {
      // any query, also updates.getDifference, can be held
      auto pts = m.int_args.empty() ? 0 : m.int_args[0];
      auto channel_id = m.long_args.empty() ? 0 : m.long_args[0];
      held_.push_back(Held{m.session_id, m.msg_id, m.name, pts, m.tag == "pts_limit", channel_id, m});
      return;
    }
    answer = send_answer(m);
    if (answer.empty() && are_chats_known_) {
      answer = chat_answer(m);
    }
    if (!answer.empty()) {
      // answered
    } else if (m.name == "auth.bindTempAuthKey" || m.name == "auth.dropTempAuthKeys" ||
               m.name == "bots.setBotCommands") {
      answer = fake_dc::tl_bool_true();
    } else if (m.name == "help.getConfig") {
      answer = fake_dc::tl_config(session_count, date);
    } else if (m.name == "updates.getState") {
      answer = fake_dc::tl_updates_state(state_pts_, state_qts_, date);
    } else if (m.name == "updates.getDifference") {
      answer = difference(m.int_args.empty() ? 0 : m.int_args[0], date, m.tag == "pts_limit", get_qts(m));
    } else if (m.name == "updates.getChannelDifference" && !m.long_args.empty() && channels_.count(m.long_args[0])) {
      answer = channel_difference(m.long_args[0], m.int_args.empty() ? 0 : m.int_args[0]);
    } else if (m.name == "help.getNearestDc") {
      answer = fake_dc::tl_nearest_dc();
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
            (info.is_live ? "1" : "0") + " " + td::to_string(info.unacked.size()) +
            (find_session(get_slot(info.key_id)).second == info.session_id ? " 1" : " 0"));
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
      std::string name;
      in >> name;
      held_names_.insert(name);
      return true;
    }
    if (command == "send") {
      OwnMessage own;
      in >> own.message_id;
      std::string option;
      while (in >> option) {
        own.is_postponed |= option == "postpone";
        own.is_omitted |= option == "omit";
      }
      std::lock_guard<std::mutex> guard(mutex_);
      next_own_messages_.push_back(own);
      return true;
    }
    if (command == "message-ids") {
      std::string value;
      in >> value;
      std::lock_guard<std::mutex> guard(mutex_);
      are_message_ids_returned_ = value != "off";
      return true;
    }
    if (command == "chats") {
      std::lock_guard<std::mutex> guard(mutex_);
      are_chats_known_ = true;
      return true;
    }
    if (command == "title") {
      td::int64 id = 0;
      std::string title;
      in >> id >> title;
      {
        std::lock_guard<std::mutex> guard(mutex_);
        titles_[id] = title;
      }
      say("titled " + td::to_string(id));
      return true;
    }
    if (command == "port") {
      std::string slot;
      in >> slot;
      auto session = find_session(slot);
      say("port " + slot + " " + td::to_string(dc_.client_port(session.first, session.second)));
      return true;
    }
    if (command == "kpush") {
      std::string slot;
      td::int64 id = 0;
      td::int64 count = 0;
      in >> slot >> id >> count;
      auto session = find_session(slot);
      std::vector<std::string> users;
      std::vector<std::string> chats;
      {
        std::lock_guard<std::mutex> guard(mutex_);
        for (td::int64 i = 0; i < count; i++) {
          (ChatIds::is_user(id + i) ? users : chats).push_back(tl_known_chat(id + i));
        }
      }
      auto body =
          fake_dc::Tl().i32(0x74ae4240).vec({}).vec(users).vec(chats).i32(static_cast<td::uint32>(date_)).i32(0).s;
      say(dc_.push_to_session(session.first, session.second, body) == 0
              ? "push failed: no session " + slot
              : "kpushed " + td::to_string(id) + " " + td::to_string(session.second));
      return true;
    }
    if (command == "release" || command == "release-query" || command == "release-held") {
      std::string argument;
      std::string name;
      in >> argument >> name;
      auto session_id = command == "release" && !argument.empty() ? find_session(argument).second : 0;
      std::vector<std::pair<Held, std::string>> released;
      {
        std::lock_guard<std::mutex> guard(mutex_);
        std::vector<Held> kept;
        for (auto &query : held_) {
          bool is_released =
              command != "release"
                  ? query.name == argument
                  : argument.empty() || (query.session_id == session_id && (name.empty() || query.name == name));
          if (is_released) {
            auto date = static_cast<td::int32>(fake_dc::now());
            auto answer = send_answer(query.message);
            if (answer.empty() && are_chats_known_) {
              answer = chat_answer(query.message);
            }
            if (answer.empty()) {
              answer = query.name == "updates.getDifference"
                           ? difference(query.pts, date, query.is_repair, get_qts(query.message))
                       : query.name == "updates.getChannelDifference" && channels_.count(query.channel_id)
                           ? channel_difference(query.channel_id, query.pts)
                           : fake_dc::tl_rpc_error(400, "FAKE_DC_RELEASED");
            }
            released.emplace_back(query, std::move(answer));
          } else {
            kept.push_back(query);
          }
        }
        held_ = std::move(kept);
        if (command == "release-query") {
          held_names_.erase(argument);
        } else if (argument.empty()) {
          held_names_.clear();
        }
      }
      for (auto &query : released) {
        dc_.send_result_to_session(query.first.session_id, query.first.msg_id, query.second);
      }
      say("released " + td::to_string(released.size()));
      return true;
    }
    if (command == "newer") {
      std::string slot;
      in >> slot;
      auto session = find_session(slot);
      if (!dc_.send_newer_updates(session.first, session.second, 2100, fake_dc::tl_updates({}, date_))) {
        say("push failed: no live session " + slot);
        return true;
      }
      // the acknowledgements of the first copies come with those of the newer updates
      std::vector<td::uint64> msg_ids;
      {
        std::lock_guard<std::mutex> guard(mutex_);
        for (auto &lost : lost_ack_msg_ids_) {
          if (lost.first == session.second) {
            msg_ids.push_back(lost.second);
          }
        }
      }
      for (auto msg_id : msg_ids) {
        for (int i = 0; i < 6000 && !dc_.is_acked(msg_id); i++) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        dc_.find_acks(msg_id);
      }
      say("newer sent " + td::to_string(session.second));
      return true;
    }
    if (command == "rpush") {
      // the message of mpush again with its PTS
      Push push;
      in >> push.slot >> push.id;
      push.kind = 'r';
      auto session = find_session(push.slot);
      push.key_id = session.first;
      push.session_id = session.second;
      if (session.second == 0) {
        say("push failed: no session " + push.slot);
        return true;
      }
      do_push(push, false);
      return true;
    }
    bool is_gap = command == "mpush-gap" || command == "cpush-gap" || command == "gpush-gap";
    auto offline_pos = is_gap ? std::string::npos : command.find("-offline");
    auto kind = is_gap ? command.substr(0, 5) : command.substr(0, offline_pos);
    if (kind.size() != 5 || kind.substr(1) != "push" || std::string("mqeipcgb").find(kind[0]) == std::string::npos ||
        (offline_pos != std::string::npos && command.substr(offline_pos) != "-offline")) {
      return false;
    }
    Push push;
    std::string option;
    push.kind = kind[0];
    in >> push.slot >> push.id;
    if (push.kind == 'e') {
      in >> push.edit_date;
    }
    in >> option;
    push.flag = option == "omit";
    push.is_ack_lost = option == "lose_acks";
    if (push.kind == 'e' && option == "hide") {
      std::lock_guard<std::mutex> guard(mutex_);
      hidden_edit_dates_.insert(push.edit_date);
    }
    push.is_gap = is_gap;
    auto session = find_session(push.slot);
    if (session.second == 0) {
      say("push failed: no session " + push.slot);
      return true;
    }
    push.key_id = session.first;
    push.session_id = session.second;
    if (offline_pos != std::string::npos) {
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
  static constexpr td::int64 CHANNEL_ID = 1000000001;
  static constexpr td::int64 SUPERGROUP_ID = 1000000002;
  struct Push {
    std::string slot;
    char kind = 'm';  // the first letter of the command
    td::int64 id = 0;
    td::int32 edit_date = 0;
    bool flag = false;         // omit
    bool is_ack_lost = false;  // lose_acks
    bool is_gap = false;  // mpush-gap
    td::uint64 key_id = 0;
    td::uint64 session_id = 0;
  };
  struct LoggedMessage {
    td::int32 message_id;
    td::int32 pts;
    bool omit;  // updates.getDifference covers its PTS, but doesn't return it
    td::int32 edit_date = 0;    // an edit of the message
    bool is_deletion = false;  // the update of the PTS, which mpush-gap skips: a deletion of a message, which is unknown
    td::int64 random_id = 0;   // of an own message of the bot
  };
  // a message sent by the bot, see send
  struct OwnMessage {
    td::int32 message_id = 0;
    bool is_postponed = false;
    bool is_omitted = false;
    td::int64 channel_id = 0;
    td::int32 pts = 0;
    td::int32 date = 0;
    std::string text;
    bool is_answered = false;
  };
  struct Channel {
    td::int32 pts = 10;
    std::vector<LoggedMessage> log;
  };

  fake_dc::FakeDc &dc_;
  td::int64 bot_user_id_;
  std::mutex mutex_;
  td::int32 date_ = static_cast<td::int32>(fake_dc::now());
  td::int32 state_pts_ = 100;
  td::int32 state_qts_ = 50;
  std::vector<std::pair<td::int32, td::int64>> qts_log_;  // the updates of bpush: QTS, user
  std::vector<LoggedMessage> pts_log_;
  std::set<td::int32> hidden_edit_dates_;  // the edits of epush with hide
  std::map<td::int64, Channel> channels_{{CHANNEL_ID, Channel()}, {SUPERGROUP_ID, Channel()}};
  std::vector<Push> pending_;
  size_t reported_event_count_ = 0;
  std::vector<std::pair<td::uint64, td::uint64>>
      lost_ack_msg_ids_;  // (session_id, msg_id) of the pushes with lose_acks
  struct Held {
    td::uint64 session_id;
    td::uint64 msg_id;
    std::string name;
    td::int32 pts;  // of updates.getDifference
    bool is_repair;        // updates.getDifference with pts_limit, see difference
    td::int64 channel_id;  // of updates.getChannelDifference
    fake_dc::WireMessage message;
  };
  std::set<std::string> held_names_;  // see hold
  std::vector<Held> held_;

  std::vector<OwnMessage> next_own_messages_;     // see send
  std::map<td::int64, OwnMessage> own_messages_;  // by random_id
  bool are_message_ids_returned_ = true;          // see message-ids

  // the server creates the message of the first messages.sendMessage with a random_id; returns true, if the query fails
  // nevertheless; under mutex_
  bool create_own_message(const fake_dc::WireMessage &m) {
    auto random_id = m.long_args[1];
    if (next_own_messages_.empty() || own_messages_.count(random_id) != 0) {
      return false;
    }
    auto own = next_own_messages_.front();
    next_own_messages_.erase(next_own_messages_.begin());
    own.channel_id = channels_.count(m.long_args[0]) != 0 ? m.long_args[0] : 0;
    own.pts = own.channel_id == 0 ? ++state_pts_ : ++channels_[own.channel_id].pts;
    own.date = static_cast<td::int32>(fake_dc::now());
    own.text = m.tag;
    LoggedMessage logged{own.message_id, own.pts, own.is_omitted};
    logged.random_id = random_id;
    (own.channel_id == 0 ? pts_log_ : channels_[own.channel_id].log).push_back(logged);
    own.is_answered = own.is_postponed;
    own_messages_[random_id] = own;
    say("sent " + td::to_string(own.message_id) + " " + td::to_string(own.pts) + " " + td::to_string(m.session_id));
    return own.is_postponed;
  }

  // the answer to messages.sendMessage with the random_id of a created message, or an empty string, under mutex_: the
  // first one is updateShortSentMessage in the private chat and updates in a channel; a repeated query gets the message,
  // which exists already, with pts_count 0 and the current PTS
  std::string send_answer(const fake_dc::WireMessage &m) {
    auto it = m.name == "messages.sendMessage" && m.long_args.size() == 2 ? own_messages_.find(m.long_args[1])
                                                                          : own_messages_.end();
    if (it == own_messages_.end()) {
      return std::string();
    }
    auto &own = it->second;
    bool is_repeated = own.is_answered;
    own.is_answered = true;
    auto pts = !is_repeated ? own.pts : own.channel_id == 0 ? state_pts_ : channels_[own.channel_id].pts;
    if (is_repeated) {
      say("sent again " + td::to_string(own.message_id) + " " + td::to_string(pts) + " " + td::to_string(m.session_id));
    } else if (own.channel_id == 0) {
      return fake_dc::tl_short_sent_message(own.message_id, pts, own.date);
    }
    // updateNewMessage#1f2b0afd or updateNewChannelMessage#62ba04d9 message pts pts_count
    auto update = fake_dc::Tl()
                      .i32(own.channel_id == 0 ? 0x1f2b0afd : 0x62ba04d9)
                      .raw(own_message(own))
                      .i32(static_cast<td::uint32>(pts))
                      .i32(is_repeated ? 0 : 1)
                      .s;
    return fake_dc::Tl()
        .i32(0x74ae4240)
        .vec({fake_dc::tl_update_message_id(own.message_id, it->first), update})
        .vec({fake_dc::tl_user(USER_ID), bot_user()})
        .vec(own.channel_id == 0 ? std::vector<std::string>() : std::vector<std::string>{tl_channel(own.channel_id)})
        .i32(static_cast<td::uint32>(own.date))
        .i32(0)
        .s;
  }

  // message#7600b9d3 of the bot with the flags out and from_id or, in the broadcast channel, post
  std::string own_message(const OwnMessage &own) const {
    bool is_post = own.channel_id == CHANNEL_ID;
    fake_dc::Tl tl;
    tl.i32(0x7600b9d3).i32(2u | (is_post ? 1u << 14 : 1u << 8)).i32(0).i32(static_cast<td::uint32>(own.message_id));
    if (!is_post) {
      tl.i32(0x59511722).i64(static_cast<td::uint64>(bot_user_id_));
    }
    return tl.i32(own.channel_id == 0 ? 0x59511722 : 0xa2a5371e)
        .i64(static_cast<td::uint64>(own.channel_id == 0 ? USER_ID : own.channel_id))
        .i32(static_cast<td::uint32>(own.date))
        .raw(fake_dc::tl_string(own.text))
        .s;
  }

  // user#b1b8cc83 of the bot itself: flags access_hash, first_name, self, bot, bot_info_version
  std::string bot_user() const {
    return fake_dc::Tl()
        .i32(0xb1b8cc83)
        .i32(1u | 2u | 1u << 10 | 1u << 14)
        .i32(0)
        .i64(static_cast<td::uint64>(bot_user_id_))
        .i64(0x1234)
        .raw(fake_dc::tl_string("Bot"))
        .i32(1)
        .s;
  }

  bool are_chats_known_ = false;             // see chats
  std::map<td::int64, std::string> titles_;  // see title

  std::string title(td::int64 id, const char *prefix) const {
    auto it = titles_.find(id);
    return it == titles_.end() ? prefix + td::to_string(id) : it->second;
  }

  // the user or the chat of ChatIds with the identifier, or userEmpty, under mutex_
  std::string tl_known_chat(td::int64 id) const {
    fake_dc::Tl tl;
    auto date = static_cast<td::uint32>(date_);
    if (ChatIds::is_user(id)) {
      // user#b1b8cc83 with access_hash, first_name and username; a bot has bot_info_version
      bool is_bot = ChatIds::is(ChatIds::BOT, id);
      tl.i32(0xb1b8cc83)
          .i32(1u | 2u | 8u | (is_bot ? 1u << 14 : 0))
          .i32(0)
          .i64(static_cast<td::uint64>(id))
          .i64(0x1234);
      tl.raw(fake_dc::tl_string(title(id, is_bot ? "Bot" : "User")));
      tl.raw(fake_dc::tl_string(is_bot ? "name" + td::to_string(id) + "bot" : "name" + td::to_string(id)));
      if (is_bot) {
        tl.i32(1);
      }
    } else if (ChatIds::is(ChatIds::GROUP, id)) {
      // chat#41cbf256: flags, id, title, photo, participants_count, date, version
      tl.i32(0x41cbf256).i32(0).i64(static_cast<td::uint64>(id)).raw(fake_dc::tl_string(title(id, "Group")));
      tl.i32(0x37c1011c).i32(3).i32(date).i32(1);
    } else if (ChatIds::is(ChatIds::SUPERGROUP, id) || ChatIds::is(ChatIds::CHANNEL, id)) {
      // channel#d49f34c6 with access_hash and username, which a chat, whose identifier ends with 9, gets from
      // contacts.resolveUsername only, so that TDLib must ask for it
      bool is_broadcast = ChatIds::is(ChatIds::CHANNEL, id);
      bool has_username = id % 10 != 9;
      tl.i32(0xd49f34c6).i32((is_broadcast ? 1u << 5 : 1u << 8) | (has_username ? 1u << 6 : 0) | (1u << 13)).i32(0);
      tl.i64(static_cast<td::uint64>(id)).i64(0x4321);
      tl.raw(fake_dc::tl_string(title(id, is_broadcast ? "Channel" : "Supergroup")));
      if (has_username) {
        tl.raw(fake_dc::tl_string("name" + td::to_string(id)));
      }
      tl.i32(0x37c1011c).i32(date);
    } else if (channels_.count(id) != 0) {
      return tl_channel(id);
    } else {
      tl.i32(0xd3bc4b7a).i64(static_cast<td::uint64>(id));
    }
    return tl.s;
  }

  // the answer to a query about the chats of ChatIds, or an empty string for another query, under mutex_
  std::string chat_answer(const fake_dc::WireMessage &m) {
    if (m.name == "messages.setTyping") {
      return fake_dc::tl_bool_true();
    }
    std::vector<std::string> chats;
    for (auto id : m.long_args) {
      chats.push_back(tl_known_chat(id));
    }
    if (m.name == "users.getUsers" && !m.long_args.empty() && ChatIds::is_user(m.long_args[0])) {
      return fake_dc::Tl().vec(chats).s;
    }
    if (m.name == "messages.getChats" || m.name == "channels.getChannels") {
      return fake_dc::Tl().i32(0x64ff9fd5).vec(chats).s;  // messages.chats
    }
    if (m.name == "contacts.resolveUsername" && m.tag.size() > 4) {
      // contacts.resolvedPeer#7f077ad9 peer chats users
      auto id = td::to_integer<td::int64>(td::Slice(m.tag).substr(4));
      bool is_user = ChatIds::is_user(id);
      return fake_dc::Tl()
          .i32(0x7f077ad9)
          .i32(is_user ? 0x59511722 : 0xa2a5371e)
          .i64(static_cast<td::uint64>(id))
          .vec(is_user ? std::vector<std::string>() : std::vector<std::string>{tl_known_chat(id)})
          .vec(is_user ? std::vector<std::string>{tl_known_chat(id)} : std::vector<std::string>())
          .s;
    }
    if (m.name == "channels.getParticipants" && m.long_args.size() == 1) {
      // channels.channelParticipants#9ab0feaf count participants chats users with the creator, a user, whom TDLib doesn't
      // know: channelParticipantCreator#2fe601d3 flags user_id admin_rights:chatAdminRights#5fb224d5
      auto user_id = ChatIds::USER + 500000 + m.long_args[0] % 100000;
      auto participant =
          fake_dc::Tl().i32(0x2fe601d3).i32(0).i64(static_cast<td::uint64>(user_id)).i32(0x5fb224d5).i32(1u << 12).s;
      return fake_dc::Tl().i32(0x9ab0feaf).i32(1).vec({participant}).vec({}).vec({tl_known_chat(user_id)}).s;
    }
    if (m.name == "channels.getParticipant" && m.long_args.size() == 2) {
      // channels.channelParticipant#dfb80317 participant:channelParticipant#1bd54456 chats users
      return fake_dc::Tl()
          .i32(0xdfb80317)
          .i32(0x1bd54456)
          .i32(0)
          .i64(static_cast<td::uint64>(m.long_args[1]))
          .i32(static_cast<td::uint32>(date_))
          .vec({tl_known_chat(m.long_args[0])})
          .vec({tl_known_chat(m.long_args[1])})
          .s;
    }
    return std::string();
  }

  // new_messages of a difference in the ascending order of their identifiers, as the Telegram server sends them and
  // TDLib checks (MessageId::is_message_id_order_ascending logs an error otherwise); the order of the log is the order
  // of PTS, which differs, when pushes queued with -offline went out in another order than their identifiers
  static std::vector<std::string> by_message_id(std::vector<std::pair<td::int32, std::string>> messages) {
    std::stable_sort(messages.begin(), messages.end(),
                     [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
    std::vector<std::string> result;
    for (auto &message : messages) {
      result.push_back(std::move(message.second));
    }
    return result;
  }

  static td::int32 get_qts(const fake_dc::WireMessage &m) {  // of updates.getDifference
    return m.int_args.size() == 3 ? m.int_args[2] : 0;
  }

  // the answer to updates.getDifference from the PTS: the messages and edits after it, which aren't omitted; the repair
  // of one PTS (pts_limit, UpdatesManager::repair_pts_gap) gets only the first of them with its PTS in the state, as from
  // the Telegram server
  std::string difference(td::int32 pts, td::int32 date, bool is_repair, td::int32 qts) {
    std::vector<std::pair<td::int32, std::string>> messages;
    std::vector<std::string> other_updates;
    std::string returned;
    auto state_pts = is_repair ? pts : state_pts_;
    for (auto &logged : pts_log_) {
      if (logged.pts > pts && !logged.omit && (!is_repair || state_pts == pts)) {
        if (is_repair) {
          state_pts = logged.pts;
        }
        if (logged.is_deletion) {
          // in the answer to a repair of one PTS the deletion comes with pts_count 0, as TDLib expects it from the
          // Telegram server and logs an error otherwise (UpdatesManager::on_get_pts_update)
          other_updates.push_back(is_repair ? fake_dc::Tl()
                                                  .i32(0xa20db0e5)
                                                  .vec({fake_dc::Tl().i32(1).s})
                                                  .i32(static_cast<td::uint32>(logged.pts))
                                                  .i32(0)
                                                  .s
                                            : fake_dc::tl_update_delete_messages(1, logged.pts));
          returned += " d";
        } else if (logged.random_id != 0) {
          add_own_message(logged, messages, other_updates, returned);
        } else if (logged.edit_date == 0) {
          messages.emplace_back(logged.message_id, message(logged.message_id));
          returned += " " + td::to_string(logged.message_id);
        } else {
          other_updates.push_back(update_edit_message(logged.message_id, logged.edit_date, logged.pts));
          returned += " e" + td::to_string(logged.message_id);
        }
      }
    }
    auto state_qts = is_repair ? qts : state_qts_;
    std::vector<std::string> users{fake_dc::tl_user(USER_ID), bot_user()};
    for (auto &logged : qts_log_) {
      if (logged.first > qts && !is_repair) {
        other_updates.push_back(fake_dc::tl_update_bot_stopped(logged.second, date_, logged.first));
        users.push_back(tl_known_chat(logged.second));
        returned += " b" + td::to_string(logged.second);
      }
    }
    // updates.difference#f49ca0 new_messages new_encrypted_messages other_updates chats users state
    auto answer = state_pts > pts || state_qts > qts ? fake_dc::Tl()
                                                           .i32(0x00f49ca0)
                                                           .vec(by_message_id(std::move(messages)))
                                                           .vec({})
                                                           .vec(other_updates)
                                                           .vec({})
                                                           .vec(users)
                                                           .raw(fake_dc::tl_updates_state(state_pts, state_qts, date))
                                                           .s
                                                     : fake_dc::tl_difference_empty(date, 1);
    say("difference " + td::to_string(pts) + " " + td::to_string(state_pts) + returned);
    return answer;
  }

  // an own message in a difference
  void add_own_message(const LoggedMessage &logged, std::vector<std::pair<td::int32, std::string>> &messages,
                       std::vector<std::string> &other_updates, std::string &returned) {
    messages.emplace_back(logged.message_id, own_message(own_messages_.at(logged.random_id)));
    returned += " o" + td::to_string(logged.message_id);
    if (are_message_ids_returned_) {
      other_updates.push_back(fake_dc::tl_update_message_id(logged.message_id, logged.random_id));
    }
  }

  // the answer to updates.getChannelDifference from the PTS of the channel
  std::string channel_difference(td::int64 channel_id, td::int32 pts) {
    auto &channel = channels_[channel_id];
    std::vector<std::pair<td::int32, std::string>> messages;
    std::vector<std::string> other_updates;
    std::string returned;
    for (auto &logged : channel.log) {
      if (logged.pts > pts && !logged.omit && logged.random_id != 0) {
        add_own_message(logged, messages, other_updates, returned);
      } else if (logged.pts > pts && !logged.omit) {
        messages.emplace_back(logged.message_id, channel_message(channel_id, logged.message_id));
        returned += " " + td::to_string(logged.message_id);
      }
    }
    // updates.channelDifference#2064674e flags final pts timeout new_messages other_updates chats users, or
    // updates.channelDifferenceEmpty#3e11affb flags final pts timeout; a final difference has a timeout
    auto answer = channel.pts > pts
                      ? fake_dc::Tl()
                            .i32(0x2064674e)
                            .i32(3)
                            .i32(static_cast<td::uint32>(channel.pts))
                            .i32(30)
                            .vec(by_message_id(std::move(messages)))
                            .vec(other_updates)
                            .vec({tl_channel(channel_id)})
                            .vec({fake_dc::tl_user(USER_ID), bot_user()})
                            .s
                      : fake_dc::Tl().i32(0x3e11affb).i32(3).i32(static_cast<td::uint32>(channel.pts)).i32(30).s;
    say("channel difference " + td::to_string(channel_id) + " " + td::to_string(pts) + " " +
        td::to_string(channel.pts) + returned);
    return answer;
  }

  std::string message(td::int32 message_id) const {
    return fake_dc::tl_message(message_id, USER_ID, date_, "message " + td::to_string(message_id));
  }

  // message#7600b9d3 of the user in the private chat, edited at edit_date: flags edit_date and, if the date is hidden,
  // edit_hide, flags2, id, peer_id, date, message, edit_date
  std::string edited_message(td::int32 message_id, td::int32 edit_date) const {
    return fake_dc::Tl()
        .i32(0x7600b9d3)
        .i32((1u << 15) | (hidden_edit_dates_.count(edit_date) != 0 ? 1u << 21 : 0))
        .i32(0)
        .i32(static_cast<td::uint32>(message_id))
        .i32(0x59511722)
        .i64(static_cast<td::uint64>(USER_ID))
        .i32(static_cast<td::uint32>(date_))
        .raw(fake_dc::tl_string("edit " + td::to_string(edit_date)))
        .i32(static_cast<td::uint32>(edit_date))
        .s;
  }

  std::string update_edit_message(td::int32 message_id, td::int32 edit_date, td::int32 pts) const {
    return fake_dc::Tl()
        .i32(0xe40370a3)
        .raw(edited_message(message_id, edit_date))
        .i32(static_cast<td::uint32>(pts))
        .i32(1)
        .s;
  }

  // channel#d49f34c6 with access_hash, title, chatPhotoEmpty, date and default_banned_rights without a ban
  // (chatBannedRights#9f120418 flags until_date), without which TDLib allows no sends, broadcast or a supergroup; the bot
  // is a member
  std::string tl_channel(td::int64 channel_id) const {
    return fake_dc::Tl()
        .i32(0xd49f34c6)
        .i32((channel_id == CHANNEL_ID ? 1u << 5 : 1u << 8) | (1u << 13) | (1u << 18))
        .i32(0)
        .i64(static_cast<td::uint64>(channel_id))
        .i64(0x4321)
        .raw(fake_dc::tl_string(channel_id == CHANNEL_ID ? "Channel" : "Supergroup"))
        .i32(0x37c1011c)
        .i32(static_cast<td::uint32>(date_))
        .i32(0x9f120418)
        .i32(0)
        .i32(0x7fffffff)
        .s;
  }

  // message#7600b9d3: a post of the channel (flag post) or a message of the user in the supergroup (from_id)
  std::string channel_message(td::int64 channel_id, td::int32 message_id) const {
    fake_dc::Tl tl;
    tl.i32(0x7600b9d3)
        .i32(channel_id == CHANNEL_ID ? 1u << 14 : 1u << 8)
        .i32(0)
        .i32(static_cast<td::uint32>(message_id));
    if (channel_id != CHANNEL_ID) {
      tl.i32(0x59511722).i64(static_cast<td::uint64>(USER_ID));
    }
    return tl.i32(0xa2a5371e)
        .i64(static_cast<td::uint64>(channel_id))
        .i32(static_cast<td::uint32>(date_))
        .raw(fake_dc::tl_string("post " + td::to_string(message_id)))
        .s;
  }

  // updates#74ae4240 with the users and the chats
  std::string updates(const std::string &update, const std::vector<std::string> &chats) const {
    return fake_dc::Tl()
        .i32(0x74ae4240)
        .vec({update})
        .vec({fake_dc::tl_user(USER_ID)})
        .vec(chats)
        .i32(static_cast<td::uint32>(date_))
        .i32(0)
        .s;
  }

  // textWithEntities#751f3146 without entities
  static std::string text_with_entities(const std::string &text) {
    return fake_dc::Tl().i32(0x751f3146).raw(fake_dc::tl_string(text)).vec({}).s;
  }

  // updateMessagePoll#d64c522b with the poll#966e2dbf of two answers (pollAnswer#4b7d786a) and
  // pollResults#ba7bb15e with total_voters
  static std::string update_message_poll(td::int64 poll_id) {
    auto answer = [](const std::string &text, const std::string &option) {
      return fake_dc::Tl().i32(0x4b7d786a).i32(0).raw(text_with_entities(text)).raw(fake_dc::tl_bytes(option)).s;
    };
    auto poll = fake_dc::Tl()
                    .i32(0x966e2dbf)
                    .i64(static_cast<td::uint64>(poll_id))
                    .i32(0)
                    .raw(text_with_entities("Poll " + td::to_string(poll_id)))
                    .vec({answer("yes", "0"), answer("no", "1")})
                    .i64(0)
                    .s;
    auto results = fake_dc::Tl().i32(0xba7bb15e).i32(1u << 2).i32(1).s;
    return fake_dc::Tl().i32(0xd64c522b).i32(1).i64(static_cast<td::uint64>(poll_id)).raw(poll).raw(results).s;
  }

  static std::string get_slot(td::uint64 key_id) {
    if (key_id >= TMP_KEY_BASE && key_id < TMP_KEY_BASE + session_count) {
      return "k" + td::to_string(key_id - TMP_KEY_BASE);
    }
    return key_id == 0 || (key_id >= fake_dc::main_key_id(1) && key_id <= fake_dc::main_key_id(5)) ? "-" : "s";
  }

  // (key_id, session_id) of the session, to which the server sends the updates of the key; if no session of the key made
  // a query outside of invokeWithoutUpdates, the one, which used the key last
  std::pair<td::uint64, td::uint64> find_session(const std::string &slot) {
    std::pair<td::uint64, td::uint64> result{0, 0};
    std::pair<td::uint64, int> last{0, -1};
    for (auto &info : dc_.sessions()) {
      std::pair<td::uint64, int> current{info.last_update_query, info.connection};
      if (get_slot(info.key_id) == slot && current > last) {
        last = current;
        result = {info.key_id, info.session_id};
      }
    }
    return result;
  }

  void do_push(const Push &push, bool is_offline) {
    std::string body;
    std::string event = std::string(1, push.kind) + "pushed " + td::to_string(push.id);
    auto message_id = static_cast<td::int32>(push.id);
    {
      std::lock_guard<std::mutex> guard(mutex_);
      switch (push.kind) {
        case 'm':
          if (push.is_gap) {
            // the push of this PTS is never made: getDifference returns it as a deletion of an unknown message
            pts_log_.push_back({0, ++state_pts_, false, 0, true});
          }
          pts_log_.push_back({message_id, ++state_pts_, push.flag});
          body = fake_dc::tl_updates({fake_dc::tl_update_new_message(message(message_id), state_pts_)}, date_,
                                     {fake_dc::tl_user(USER_ID)});
          event += " " + td::to_string(state_pts_);
          break;
        case 'e':
          pts_log_.push_back({message_id, ++state_pts_, push.flag, push.edit_date});
          body = updates(update_edit_message(message_id, push.edit_date, state_pts_), {});
          event += " " + td::to_string(push.edit_date) + " " + td::to_string(state_pts_);
          break;
        case 'r': {
          td::int32 pts = 0;
          for (auto &logged : pts_log_) {
            if (logged.message_id == message_id && logged.edit_date == 0) {
              pts = logged.pts;
            }
          }
          body = fake_dc::tl_updates({fake_dc::tl_update_new_message(message(message_id), pts)}, date_,
                                     {fake_dc::tl_user(USER_ID)});
          event += " " + td::to_string(pts);
          break;
        }
        case 'q':
          body = fake_dc::tl_updates(
              {fake_dc::tl_update_bot_callback_query(push.id, USER_ID, 5, "q" + td::to_string(push.id))}, date_,
              {fake_dc::tl_user(USER_ID)});
          break;
        case 'b':
          // updateBotStopped of the user with the identifier, an update with QTS
          qts_log_.emplace_back(++state_qts_, push.id);
          body = updates(fake_dc::tl_update_bot_stopped(push.id, date_, state_qts_), {});
          event += " " + td::to_string(state_qts_);
          break;
        case 'i':
          // updateBotInlineSend#12f12a07 flags user_id query id
          body = updates(fake_dc::Tl()
                             .i32(0x12f12a07)
                             .i32(0)
                             .i64(static_cast<td::uint64>(USER_ID))
                             .raw(fake_dc::tl_string("query"))
                             .raw(fake_dc::tl_string("r" + td::to_string(push.id)))
                             .s,
                         {});
          break;
        case 'p':
          body = updates(update_message_poll(push.id), {});
          break;
        case 'c':
        case 'g': {
          auto channel_id = push.kind == 'c' ? CHANNEL_ID : SUPERGROUP_ID;
          auto &channel = channels_[channel_id];
          if (push.is_gap) {
            channel.pts++;  // nothing is pushed for this PTS, and getChannelDifference passes it
          }
          channel.log.push_back({message_id, ++channel.pts, push.flag});
          // updateNewChannelMessage#62ba04d9 message pts pts_count
          body = updates(fake_dc::Tl()
                             .i32(0x62ba04d9)
                             .raw(channel_message(channel_id, message_id))
                             .i32(static_cast<td::uint32>(channel.pts))
                             .i32(1)
                             .s,
                         {tl_channel(channel_id)});
          event += " " + td::to_string(channel.pts);
          break;
        }
        default:
          UNREACHABLE();
      }
    }
    auto msg_id = dc_.push_to_session(push.key_id, push.session_id, body, push.is_ack_lost);
    if (msg_id == 0) {
      say("push failed: unknown session " + push.slot);
      return;
    }
    if (push.is_ack_lost) {
      std::lock_guard<std::mutex> guard(mutex_);
      lost_ack_msg_ids_.emplace_back(push.session_id, msg_id);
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
  for (int slot = 0; slot < session_count; slot++) {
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
  fake_dc::create_fake_db(dir, session_count, tmp_keys, port);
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
  if (argc != 5 && !((argc == 7 || argc == 8) && std::string(argv[5]) == "--handover")) {
    std::printf(
        "Usage: %s <directory of the bot> <bot user identifier> <telegram_api.tl> <mtproto_api.tl> [--handover "
        "<file> [<number of main sessions>]]\n",
        argv[0]);
    return 2;
  }
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(WARNING));  // the binlog of the database logs its writes otherwise
  std::string dir = argv[1];
  auto bot_user_id = td::to_integer<td::int64>(td::Slice(argv[2]));
  fake_dc::load_tl_names(argv[3], false);
  fake_dc::load_tl_names(argv[4], true);
  if (argc >= 7) {
    if (argc == 8) {
      session_count = td::to_integer<int>(td::Slice(argv[7]));
    }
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

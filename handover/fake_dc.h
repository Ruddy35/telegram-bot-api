// Fake DC and fake bot database for offline tests of TDLib networking: a local SOCKS5 proxy, which decodes the
// obfuscated transport and decrypts the MTProto messages of a TDLib instance whose database holds known fake keys.
// It answers only when a test asks it to: send_result() and send_push() encrypt a server message with the key of the
// connection. Shared by wire_test.cpp, successor_key_test.cpp and the dry-run mode of the live harness.
//
// For the dry run of resizes and of reserve-1 handovers, and for docs/hot-handover/evidence/elastic: the session_id and
// a tag of every query are recorded, answers can be sent to a session on its latest connection, a query handler is
// called for every query, pings are answered and queries acknowledged like a real server does (set_auto_service), and
// the life of each connection is recorded.
//
// For the successor key of td-patch 0004 (successor_key_test.cpp and the dry run): with set_rsa_key() the fake DC runs
// the server side of the MTProto key exchange with a test RSA key, which TDLib trusts only with the test-only patch
// handover/0007-test-only-trust-test-rsa-key.patch and the environment variable XTEST_RSA_PUBLIC_KEY; it creates
// temporary (and permanent) keys, records them (created_keys()) and adds them to the keys it decrypts with.
//
// Server salts are checked like a server does for the keys whose salt the fake DC knows: the keys it created, with the
// salt of their key exchange (https://core.telegram.org/mtproto/auth_key: "server_salt := substr(new_nonce, 0, 8) XOR
// substr(server_nonce, 0, 8)"), and keys given a salt with set_salt(). A message with another salt is ignored and
// answered with bad_server_salt (https://core.telegram.org/mtproto/service_messages_about_messages), which TDLib
// answers by sending the message again with the new salt; the rejected messages are recorded (bad_salts()). The keys of
// the fake database accept any salt: the fake DC never gave TDLib a salt for them.
//
// For session continuation (continuation_test.cpp): set_session_layer(true) adds the MTProto session layer of a server
// (https://core.telegram.org/mtproto/description, "Session" and "Content-related Message"). Without it the fake DC
// behaves as before. A session is a pair (key_id, session_id) with the server's seq_no and an outbox: every
// content-related server message (an answer, a push, new_session_created) stays in it until the client acknowledges it
// with msgs_ack (also inside a container); a message for a session without a live connection is queued there
// (push_to_session). When a known session arrives on a new connection, the outbox is re-sent at once with the original
// msg_ids and seq_nos in a container with a new msg_id ("it must not be re-sent alone with the same msg_id",
// mtproto/service_messages_about_messages). The first client message of an unknown or forgotten session
// (forget_session) gets new_session_created. A client message, whose msg_id isn't above the last one of its session,
// gets bad_msg_notification 16, one with a seq_no lower than the last one or equal to an odd last one 32, a query with
// an even seq_no 35 and msgs_ack or msg_container with an odd seq_no 34; the bad message is ignored, as by a server.
// A session arriving on a connection, while another connection, whose client didn't close it, still carries it, is
// recorded as "duplicate": two live connections of one session, the AUTH_KEY_DUPLICATED case of the server
// (https://core.telegram.org/api/errors), which a test must treat as a failure. session_events() and sessions() show
// what happened. For the continuation of sessions by td-patch 0008: reject_session() makes a strict server, which
// answers every message of a session with a bad_msg_notification; forget_key() answers every message encrypted with a
// key with the transport error -404, so that TDLib creates a new key; set_time_offset() moves the clock of the server for
// the msg_ids of the sessions of a key; send_result_and_bad_msg_to_session() answers a query and fails it in one
// container. refuse_last_message(), send_pong() and lose_connections() are single events of a server or of a bad network
// (closed_connections.h).
//
// The measured rules of the server about pushed updates (VERIFICATION.md, "Old updates, which the server sends again"):
// - the updates assigned to a key go to one of its sessions: the one, whose last query outside of invokeWithoutUpdates
//   came last (update_session(), push_update()), whether a client still reads this session or not. So a session, which a
//   retired instance opened instead of a failed one, gets none: all its queries are wrapped, and the server goes on
//   sending the updates to the failed session. Whether auth.bindTempAuthKey counts, isn't known; here it does;
// - an update without an acknowledgement, which the server knows (lose_acks), or never sent before (queue_to_session),
//   is sent on every new connection of its session, however old it is. send_newer_updates() sends so many newer updates,
//   which change nothing, that TDLib, which remembers the msg_ids of the last 1000-2000 updates of a session, takes it
//   for a too old one.
#pragma once

#include "td/telegram/net/Proxy.h"
#include "td/telegram/telegram_api.h"
#include "td/telegram/Version.h"

#include "td/mtproto/AuthData.h"
#include "td/mtproto/AuthKey.h"
#include "td/mtproto/DhHandshake.h"
#include "td/mtproto/KDF.h"

#include "td/db/binlog/Binlog.h"
#include "td/db/binlog/BinlogEvent.h"
#include "td/db/BinlogKeyValue.h"
#include "td/db/DbKey.h"

#include "td/utils/as.h"
#include "td/utils/BigNum.h"
#include "td/utils/buffer.h"
#include "td/utils/common.h"
#include "td/utils/crypto.h"
#include "td/utils/Gzip.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/path.h"
#include "td/utils/Random.h"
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

#include <algorithm>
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
#include <thread>

namespace fake_dc {

using td::int32;
using td::int64;
using td::string;
using td::uint32;
using td::uint64;
using td::vector;

inline double now() {
  return td::Clocks::system();
}

// ---------------------------------------------------------------- TL names
inline std::map<uint32, string> tl_names;
inline std::set<uint32> mtproto_ids;

inline void load_tl_names(const string &path, bool is_mtproto) {
  std::ifstream in(path);
  string line;
  while (std::getline(in, line)) {
    auto hash = line.find('#');
    auto space = line.find(' ');
    if (line.empty() || line[0] == '/' || hash == string::npos || space == string::npos || hash > space) {
      continue;
    }
    auto id = static_cast<uint32>(std::strtoul(line.substr(hash + 1, space - hash - 1).c_str(), nullptr, 16));
    tl_names[id] = line.substr(0, hash);
    if (is_mtproto) {
      mtproto_ids.insert(id);
    }
  }
}

inline string tl_name(uint32 id) {
  auto it = tl_names.find(id);
  if (it != tl_names.end()) {
    return it->second;
  }
  char buf[32];
  std::snprintf(buf, sizeof(buf), "unknown#%08x", id);
  return buf;
}

// ---------------------------------------------------------------- fake DC
struct WireMessage {
  double time = 0;
  int connection = 0;
  int dc = 0;
  string key;  // "main", "temp", "none" (unencrypted) or "unknown"
  uint64 key_id = 0;
  bool is_query = false;
  string name;
  vector<string> chain;
  int wrap_count = 0;
  bool parse_error = false;
  vector<int64> long_args;  // except_auth_keys of auth.dropTempAuthKeys; the channel of updates.getChannelDifference;
                            // the peer and the random_id of every message of messages.sendMessage, sendMedia,
                            // sendMultiMedia and forwardMessages
  vector<int32> int_args;   // pts, date and qts of updates.getDifference; pts of updates.getChannelDifference; the
                            // identifiers of messages.getMessages, channels.getMessages, messages.forwardMessages and
                            // messages.editMessage
  uint64 msg_id = 0;
  uint64 session_id = 0;
  string tag;  // lang_code of bots.setBotCommands, which the tests use to identify their queries; "pts_limit" for
               // updates.getDifference with pts_limit, which fetches a single missing update (repair_pts_gap)
  string raw;  // the query without its wrappers, only for the query handler
};

struct ConnectionLife {
  int id = 0;
  uint64 session_id = 0;  // the last session_id seen on the connection, 0 if it never carried an encrypted message
  double open_time = 0;
  double close_time = 0;  // 0 while the connection is open
};

// an event of the session layer (FakeDc::set_session_layer)
struct SessionEvent {
  double time = 0;
  // "new_session": new_session_created sent for the first client message (msg_id) of an unknown or forgotten session;
  // "attach": a known session arrived on another connection, after other_connection, and the outbox was re-sent (value:
  //   the number of re-sent messages);
  // "duplicate": the session arrived on the connection, while other_connection, whose client didn't close it, still
  //   carried it;
  // "queue": a content-related message (msg_id) was queued, because the session had no live connection;
  // "ack": msgs_ack removed value messages from the outbox;
  // "bad_msg": a client message (msg_id) was ignored and answered with bad_msg_notification (value: the error code);
  // "state": the answer to msgs_state_req about the client message msg_id (value: 2 or 3 not received, 4 received);
  // "forget": the server forgot the session and value messages of its outbox;
  // "ack_held", "resend_held": the hold point H9 of report RC2, 6.6 (FakeDc::hold_acks, FakeDc::hold_resends) keeps a
  //   msgs_ack (msg_id: its first acknowledged message) or the re-send of the outbox of a session (value: the number of
  //   its messages) for the test
  string kind;
  int connection = 0;
  int other_connection = 0;
  uint64 key_id = 0;
  uint64 session_id = 0;
  uint64 msg_id = 0;
  int32 value = 0;
};

// the state of a session of the session layer
struct SessionInfo {
  uint64 key_id = 0;
  uint64 session_id = 0;
  int connection = 0;        // the latest connection, which carried the session
  bool is_live = false;      // whether the client didn't close it and it still carries the session
  int32 content_count = 0;   // the number of content-related messages, which the server created in the session
  vector<uint64> unacked;    // msg_ids of the outbox: sent and not acknowledged, or queued
  size_t unsent = 0;         // the queued messages of the outbox, which were never sent
  uint64 last_msg_id = 0;    // the last accepted client message
  int32 last_seq_no = 0;
  uint64 last_update_query = 0;  // the number of the last query outside of invokeWithoutUpdates, see update_session
};

// TL serialization of server messages
struct Tl {
  string s;
  Tl &i32(uint32 x) {
    s.append(reinterpret_cast<const char *>(&x), 4);
    return *this;
  }
  Tl &i64(uint64 x) {
    s.append(reinterpret_cast<const char *>(&x), 8);
    return *this;
  }
  Tl &raw(const string &x) {
    s += x;
    return *this;
  }
  Tl &vec(const vector<string> &items) {
    i32(0x1cb5c415).i32(static_cast<uint32>(items.size()));
    for (auto &item : items) {
      s += item;
    }
    return *this;
  }
};
inline string tl_update_bot_stopped(int64 user_id, int32 date, int32 qts) {  // a bot update with QTS
  return Tl().i32(0xc4870a49).i64(static_cast<uint64>(user_id)).i32(static_cast<uint32>(date)).i32(0x997275b5)
      .i32(static_cast<uint32>(qts)).s;
}
inline string tl_update_delete_messages(int32 message_id, int32 pts) {  // an update with PTS
  return Tl().i32(0xa20db0e5).vec({Tl().i32(static_cast<uint32>(message_id)).s}).i32(static_cast<uint32>(pts)).i32(1).s;
}
// updateDeleteMessages without messages and with pts_count 0, which TDLib applies as a dummyUpdate, which moves the PTS
inline string tl_update_delete_no_messages(int32 pts) {
  return Tl().i32(0xa20db0e5).vec({}).i32(static_cast<uint32>(pts)).i32(0).s;
}
inline string tl_update_short(const string &update, int32 date) {
  return Tl().i32(0x78d4dec1).raw(update).i32(static_cast<uint32>(date)).s;
}
inline string tl_updates(const vector<string> &updates, int32 date, const vector<string> &users = {}, int32 seq = 0) {
  return Tl().i32(0x74ae4240).vec(updates).vec(users).vec({}).i32(static_cast<uint32>(date)).i32(
      static_cast<uint32>(seq)).s;
}
inline string tl_updates_too_long() {
  return Tl().i32(0xe317af7e).s;
}
inline string tl_difference_empty(int32 date, int32 seq) {
  return Tl().i32(0x5d75a138).i32(static_cast<uint32>(date)).i32(static_cast<uint32>(seq)).s;
}
inline string tl_difference(const vector<string> &new_messages, const vector<string> &users, const string &state) {
  return Tl().i32(0x00f49ca0).vec(new_messages).vec({}).vec({}).vec({}).vec(users).raw(state).s;
}
inline string tl_difference_slice(const vector<string> &new_messages, const vector<string> &users,
                                  const string &intermediate_state) {
  return Tl().i32(0xa8fb1981).vec(new_messages).vec({}).vec({}).vec({}).vec(users).raw(intermediate_state).s;
}
inline string tl_difference_too_long(int32 pts) {
  return Tl().i32(0x4afe8f6d).i32(static_cast<uint32>(pts)).s;
}
inline string tl_string(const string &x) {  // short TL strings only
  string r(1, static_cast<char>(x.size()));
  r += x;
  r.append((4 - r.size() % 4) % 4, '\0');
  return r;
}
inline string tl_user(int64 user_id) {  // user#b1b8cc83 with access_hash and first_name only
  return Tl().i32(0xb1b8cc83).i32(3).i32(0).i64(static_cast<uint64>(user_id)).i64(0x1234).raw(tl_string("User")).s;
}
// updateMessageID: the Telegram server returns every message of the bot in updates.getDifference, in the answer to the
// repair of one PTS and in updates.getChannelDifference together with it (a production log: 17415 of 18836 answers to
// repairs have a message and this update), so a fake server does it too, unless a test is about its absence
inline string tl_update_message_id(int32 message_id, int64 random_id) {
  return Tl().i32(0x4e90bfd6).i32(static_cast<uint32>(message_id)).i64(static_cast<uint64>(random_id)).s;
}
// updateShortSentMessage, out
inline string tl_short_sent_message(int32 message_id, int32 pts, int32 date, int32 pts_count = 1) {
  return Tl()
      .i32(0x9015e101)
      .i32(2)
      .i32(static_cast<uint32>(message_id))
      .i32(static_cast<uint32>(pts))
      .i32(static_cast<uint32>(pts_count))
      .i32(static_cast<uint32>(date))
      .s;
}
// message#7600b9d3 from the user in the private chat with the bot, without optional fields: flags, flags2, id,
// peer_id, date, message
inline string tl_message(int32 message_id, int64 user_id, int32 date, const string &text) {
  return Tl().i32(0x7600b9d3).i32(0).i32(0).i32(static_cast<uint32>(message_id)).i32(0x59511722)
      .i64(static_cast<uint64>(user_id)).i32(static_cast<uint32>(date)).raw(tl_string(text)).s;
}
inline string tl_update_new_message(const string &message, int32 pts, int32 pts_count = 1) {
  return Tl().i32(0x1f2b0afd).raw(message).i32(static_cast<uint32>(pts)).i32(static_cast<uint32>(pts_count)).s;
}
// TL bytes of any length
inline string tl_bytes(const string &x) {
  string r;
  if (x.size() < 254) {
    r += static_cast<char>(x.size());
  } else {
    r += static_cast<char>(254);
    r += static_cast<char>(x.size() & 255);
    r += static_cast<char>((x.size() >> 8) & 255);
    r += static_cast<char>((x.size() >> 16) & 255);
  }
  r += x;
  r.append((4 - r.size() % 4) % 4, '\0');
  return r;
}
inline string raw_bytes(const void *data, size_t size) {
  return string(static_cast<const char *>(data), size);
}
// updateBotCallbackQuery#b9cfc48d of a button with data under a message in the private chat with the user: flags,
// query_id, user_id, peer, msg_id, chat_instance, data; unsequenced: it has neither PTS nor QTS
inline string tl_update_bot_callback_query(int64 query_id, int64 user_id, int32 message_id, const string &data) {
  return Tl().i32(0xb9cfc48d).i32(1).i64(static_cast<uint64>(query_id)).i64(static_cast<uint64>(user_id))
      .i32(0x59511722).i64(static_cast<uint64>(user_id)).i32(static_cast<uint32>(message_id)).i64(0x77)
      .raw(tl_bytes(data)).s;
}
// the DH prime which TDLib knows as good (td/telegram/DhCache.cpp)
inline string dh_prime() {
  return td::hex_decode(
             "c71caeb9c6b1c9048e6c522f70f13f73980d40238e3e21c14934d037563d930f48198a0aa7c14058229493d22530f4db"
             "fa336f6e0ac925139543aed44cce7c3720fd51f69458705ac68cd4fe6b6b13abdc9746512969328454f18faf8c595f64"
             "2477fe96bb2a941d5bcd1d4ac8cc49880708fa9b378e3c4f3a9060bee67cf9a4a4a695811051907e162753b56b0f6b41"
             "0dba74d8a84b2a14b3144e0ef1284754fd17ed950d5965b4b9dd46582db1178d169c6bc465b0d6ff9ca3928fef5b9ae4"
             "e418fc15e83ebea0f87fa9ff5eed70050ded2849f47bf959d956850ce929851f0d8115f635b105ee2e4e15d04b2454bf"
             "6f4fadf034b10403119cd8e3b92fcc5b")
      .move_as_ok();
}

// a key created by the fake DC
struct CreatedKey {
  double time = 0;
  int connection = 0;
  uint64 id = 0;
  bool is_temp = false;
  int32 expires_in = 0;
  uint64 salt = 0;  // the server salt of the key exchange, the only salt the fake DC accepts for the key
};

// an encrypted message that the fake DC ignored and answered with bad_server_salt
struct BadSalt {
  double time = 0;
  int connection = 0;
  uint64 key_id = 0;
  uint64 session_id = 0;
  uint64 msg_id = 0;
  uint64 salt = 0;  // the salt of the message
};

inline string tl_bool_true() {
  return Tl().i32(0x997275b5).s;
}
inline string tl_rpc_error(int32 code, const string &message) {
  return Tl().i32(0x2144ca19).i32(static_cast<uint32>(code)).raw(tl_string(message)).s;
}
inline string tl_updates_state(int32 pts, int32 qts, int32 date, int32 seq = 1) {
  return Tl().i32(0xa56c2a3e).i32(static_cast<uint32>(pts)).i32(static_cast<uint32>(qts)).i32(static_cast<uint32>(date))
      .i32(static_cast<uint32>(seq)).i32(0).s;
}
inline string tl_nearest_dc() {
  return Tl().i32(0x8e1a1775).raw(tl_string("NL")).i32(2).i32(2).s;
}
// config#cc1a241e for help.getConfig; tmp_sessions is the number of main sessions the server allows (0: absent)
inline string tl_config(int32 tmp_sessions, int32 date) {
  Tl t;
  t.i32(0xcc1a241e).i32(tmp_sessions > 0 ? 1 : 0).i32(static_cast<uint32>(date)).i32(static_cast<uint32>(date + 3600));
  t.i32(0xbc799737).i32(2).vec({}).raw(tl_string(""));  // test_mode = false, this_dc = 2, no dc_options
  for (uint32 x : {200u, 200000u, 100u, 210000u, 5000u, 30000u, 300000u, 30000u, 1500u, 60000u, 2u, 172800u,
                   2147483647u, 2147483647u, 2419200u, 200u, 604800u}) {
    t.i32(x);  // chat_size_max ... channels_read_media_period
  }
  if (tmp_sessions > 0) {
    t.i32(static_cast<uint32>(tmp_sessions));
  }
  t.i32(20000).i32(90000).i32(30000).i32(10000).raw(tl_string("https://t.me/"));  // call timeouts, me_url_prefix
  t.i32(1024).i32(4096).i32(4);  // caption_length_max, message_length_max, webfile_dc_id
  return t.s;
}

class FakeDc {
 public:
  // key id -> (kind, key)
  explicit FakeDc(std::map<uint64, std::pair<string, string>> keys) : keys_(std::move(keys)) {
  }
  FakeDc(const FakeDc &) = delete;
  FakeDc &operator=(const FakeDc &) = delete;
  ~FakeDc() {
    stop();
  }

  int start() {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listen_fd_ >= 0);
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    CHECK(listen(listen_fd_, 64) == 0);
    socklen_t len = sizeof(addr);
    CHECK(getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
    port_ = ntohs(addr.sin_port);
    accept_thread_ = std::thread([this] { accept_loop(); });
    return port_;
  }

  void stop() {
    if (stop_.exchange(true)) {
      return;
    }
    if (listen_fd_ >= 0) {
      shutdown(listen_fd_, SHUT_RDWR);
      close(listen_fd_);
    }
    if (accept_thread_.joinable()) {
      accept_thread_.join();
    }
    for (auto &thread : threads_) {
      thread.join();
    }
  }

  vector<WireMessage> messages() {
    std::lock_guard<std::mutex> guard(mutex_);
    return messages_;
  }

  // sends rpc_result to a query, or a pushed update, in the session of the connection, encrypted with its key
  bool send_result(int connection, uint64 req_msg_id, const string &result) {
    return send_message(connection, Tl().i32(0xf35c6d01).i64(req_msg_id).raw(result).s, true);
  }
  bool send_push(int connection, const string &body) {
    return send_message(connection, body, false);
  }
  int connection_count() const {
    return connection_count_.load();
  }
  // changes with everything, what the fake DC reads or writes: while it changes, something is in flight (day_run.h)
  uint64 activity() const {
    return activity_.load();
  }

  // answers a query in its session on the latest open connection of the session; with the session layer the answer
  // is queued, if the session has no live connection; key_id: the key of the query, because after a renewal of the
  // temporary key the same session_id belongs to two sessions
  bool send_result_to_session(uint64 session_id, uint64 req_msg_id, const string &result, uint64 key_id = 0) {
    if (session_layer_) {
      std::lock_guard<std::mutex> guard(session_mutex_);
      for (auto &it : sessions_) {
        if (it.first.second == session_id && (key_id == 0 || it.first.first == key_id)) {
          return session_send(it.first, it.second, Tl().i32(0xf35c6d01).i64(req_msg_id).raw(result).s, true, true);
        }
      }
      return false;
    }
    int id = 0;
    {
      std::lock_guard<std::mutex> guard(connections_mutex_);
      for (auto &it : connections_) {
        std::lock_guard<std::mutex> write_guard(it.second->write_mutex);
        if (it.second->has_session && it.second->session_id == session_id) {
          id = std::max(id, it.first);
        }
      }
    }
    return id != 0 && send_result(id, req_msg_id, result);
  }
  // called on a reading thread for every received query
  void set_query_handler(std::function<void(FakeDc &, const WireMessage &)> handler) {
    query_handler_ = std::move(handler);
  }
  // pings are answered with pong and every query is acknowledged
  void set_auto_service(bool auto_service) {
    auto_service_ = auto_service;
  }
  // the server side of the key exchange: the RSA key whose public part TDLib trusts (n, d, fingerprint)
  void set_rsa_key(td::BigNum n, td::BigNum d, int64 fingerprint) {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    rsa_n_ = std::move(n);
    rsa_d_ = std::move(d);
    rsa_fingerprint_ = fingerprint;
    can_create_keys_ = true;
  }
  vector<CreatedKey> created_keys() {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    return created_keys_;
  }
  // the number of the key exchanges, which began in the last seconds and aren't finished
  int running_exchange_count(double seconds) {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    return static_cast<int>(std::count_if(exchanges_.begin(), exchanges_.end(), [since = now() - seconds](auto &it) {
      return !it.second->is_finished && it.second->start_time > since;
    }));
  }
  void add_key(uint64 id, const string &kind, const string &key) {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    keys_[id] = {kind, key};
  }
  // the server forgot the key with its sessions: from now on every message encrypted with it is answered with the
  // transport error -404 (https://core.telegram.org/mtproto/mtproto-transports#transport-errors)
  void forget_key(uint64 id) {
    {
      std::lock_guard<std::mutex> guard(session_mutex_);
      for (auto it = sessions_.begin(); it != sessions_.end();) {
        it = it->first.first == id ? sessions_.erase(it) : std::next(it);
      }
    }
    std::lock_guard<std::mutex> guard(keys_mutex_);
    keys_.erase(id);
    forgotten_keys_.insert(id);
  }
  // from now on only this salt is accepted for the key
  void set_salt(uint64 key_id, uint64 salt) {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    salts_[key_id] = salt;
  }
  // as a real server: the salts of the created keys change every half an hour, each one is accepted for an hour, and
  // get_future_salts is answered with the following ones (day_run.h, which runs for a day of the test clock)
  void set_salt_rotation(bool rotate_salts) {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    rotate_salts_ = rotate_salts;
  }
  vector<BadSalt> bad_salts() {
    std::lock_guard<std::mutex> guard(keys_mutex_);
    return bad_salts_;
  }
  vector<ConnectionLife> connection_lives() {
    std::lock_guard<std::mutex> guard(connections_mutex_);
    vector<ConnectionLife> result;
    for (auto &it : lives_) {
      result.push_back(it.second);
    }
    return result;
  }
  // session_ids with an open connection
  std::set<uint64> open_sessions() {
    std::set<uint64> result;
    for (auto &life : connection_lives()) {
      if (life.close_time == 0 && life.session_id != 0) {
        result.insert(life.session_id);
      }
    }
    return result;
  }

  // the port of the client of the latest connection of the session, 0 if there is none
  int client_port(uint64 key_id, uint64 session_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    auto connection = it == sessions_.end() ? nullptr : get_connection(it->second.connection);
    if (connection == nullptr) {
      return 0;
    }
    std::lock_guard<std::mutex> write_guard(connection->write_mutex);
    sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (!connection->has_session || getpeername(connection->fd, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
      return 0;
    }
    return ntohs(addr.sin_port);
  }

  // the MTProto session layer of a server (see the comment at the top of the file); set it before start()
  void set_session_layer(bool session_layer) {
    session_layer_ = session_layer;
  }
  // a content-related server message in a session known to the fake DC, e.g. a pushed update: it is sent at once on
  // the live connection of the session, or queued until the next connection of the session; returns its msg_id, 0 if
  // the session is unknown
  uint64 push_to_session(uint64 key_id, uint64 session_id, const string &body, bool is_ack_lost = false) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    if (it == sessions_.end() || !session_send(it->first, it->second, body, false, true)) {
      return 0;
    }
    auto msg_id = it->second.outbox.back().msg_id;
    if (is_ack_lost) {
      lost_ack_msg_ids_.insert(msg_id);
    }
    return msg_id;
  }
  // the session of the key, which receives the updates of the key: the one, whose last query outside of
  // invokeWithoutUpdates came last; 0 if there is none
  uint64 update_session(uint64 key_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    uint64 result = 0;
    uint64 last_update_query = 0;
    for (auto &it : sessions_) {
      if (it.first.first == key_id && it.second.last_update_query > last_update_query) {
        last_update_query = it.second.last_update_query;
        result = it.first.second;
      }
    }
    return result;
  }
  // a pushed update of the key, sent in the session, which the server chooses; returns its msg_id, 0 if there is none
  uint64 push_update(uint64 key_id, const string &body) {
    auto session_id = update_session(key_id);
    return session_id == 0 ? 0 : push_to_session(key_id, session_id, body);
  }
  // a pushed update, which the server creates now, but doesn't send, until the session arrives on another connection
  uint64 queue_to_session(uint64 key_id, uint64 session_id, const string &body) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    if (it == sessions_.end()) {
      return 0;
    }
    auto &session = it->second;
    auto msg_id = next_msg_id(false, key_id);
    session.outbox.push_back({msg_id, 2 * session.content_count++ + 1, body, false});
    return msg_id;
  }
  // `count` newer updates with the body, which the server doesn't keep, so that it never sends them again: in containers
  // of 500, or each one in its own packet, so that the client forgets the msg_ids of the older packets too
  bool send_newer_updates(uint64 key_id, uint64 session_id, int count, const string &body, bool is_single = false) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    if (it == sessions_.end()) {
      return false;
    }
    auto &session = it->second;
    bool is_sent = true;
    while (count > 0 && is_sent) {
      auto size = is_single ? 1 : std::min(count, 500);
      count -= size;
      vector<ContainedMessage> messages(static_cast<size_t>(size), ContainedMessage{0, body, false});
      is_sent = is_single ? write_to_session(it->first, session.connection, next_msg_id(false, key_id),
                                             2 * session.content_count++ + 1, body)
                          : write_container(it->first, session, std::move(messages));
    }
    return is_sent;
  }
  // one container with messages, which the server doesn't keep; a message with a msg_id is an old one
  struct ContainedMessage {
    uint64 msg_id = 0;  // 0: a new message
    string body;
    bool is_gzipped = false;
  };
  bool send_container(uint64 key_id, uint64 session_id, vector<ContainedMessage> messages, bool is_gzipped = false) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    return it != sessions_.end() && write_container(it->first, it->second, std::move(messages), is_gzipped);
  }
  // a packet with the msg_id (0: a new one) and one message, which the server doesn't keep
  bool send_packet(uint64 key_id, uint64 session_id, uint64 msg_id, const string &body) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    if (it == sessions_.end()) {
      return false;
    }
    auto &session = it->second;
    return write_to_session(it->first, session.connection, msg_id == 0 ? next_msg_id(false, key_id) : msg_id,
                            2 * session.content_count++ + 1, body);
  }
  // the msg_id of the next server message of the key: a test sends a packet with it later
  uint64 create_msg_id(uint64 key_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    return next_msg_id(false, key_id);
  }
  // the acknowledgements of the message are lost, so that it stays in the outbox and is sent again on every new
  // connection of its session, as if the client never acknowledged it before its connection closed
  void lose_acks(uint64 msg_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    lost_ack_msg_ids_.insert(msg_id);
  }
  // whether a msgs_ack of the client had the message, also one, whose acknowledgements are lost
  bool is_acked(uint64 msg_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    return acked_msg_ids_.count(msg_id) != 0;
  }
  // the following acknowledgements of the message count again
  void find_acks(uint64 msg_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    lost_ack_msg_ids_.erase(msg_id);
    acked_msg_ids_.erase(msg_id);
  }
  // H9 of report RC2, 6.6: while acks are held, a msgs_ack of a client is kept, as if it were still on its way, and
  // applied, when the test releases it (release_acks in the order of arrival)
  void hold_acks(bool is_held) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    hold_acks_ = is_held;
  }
  size_t held_ack_count() {
    std::lock_guard<std::mutex> guard(session_mutex_);
    return held_acks_.size();
  }
  void release_acks() {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto held = std::move(held_acks_);
    held_acks_.clear();
    for (auto &ack : held) {
      apply_ack(ack.first, ack.second, 0);
    }
  }
  // H9: while re-sends are held, the outbox of a known session, which arrives on a new connection, isn't re-sent at
  // once; release_resends re-sends it on the connection, if the session is still there
  void hold_resends(bool is_held) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    hold_resends_ = is_held;
  }
  size_t held_resend_count() {
    std::lock_guard<std::mutex> guard(session_mutex_);
    return held_resends_.size();
  }
  void release_resends() {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto held = std::move(held_resends_);
    held_resends_.clear();
    for (auto &key : held) {
      auto it = sessions_.find(key);
      if (it != sessions_.end()) {
        resend_outbox(it->first, it->second, it->second.connection);
      }
    }
  }
  // the server forgets the session with its outbox; returns the number of the messages forgotten with it
  size_t forget_session(uint64 key_id, uint64 session_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    SessionKey key{key_id, session_id};
    auto it = sessions_.find(key);
    if (it == sessions_.end()) {
      return 0;
    }
    auto count = it->second.outbox.size();
    add_session_event("forget", it->second.connection, 0, key, 0, static_cast<int32>(count));
    sessions_.erase(it);
    return count;
  }
  // the server closes the connection, which carries the session; returns whether there was one
  bool close_connection(uint64 key_id, uint64 session_id) {
    int id = 0;
    {
      std::lock_guard<std::mutex> guard(session_mutex_);
      auto it = sessions_.find({key_id, session_id});
      if (it == sessions_.end()) {
        return false;
      }
      id = it->second.connection;
    }
    auto connection = id == 0 ? nullptr : get_connection(id);
    if (connection == nullptr) {
      return false;
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    if (!connection->has_session) {
      return false;
    }
    connection->has_session = false;
    return shutdown(connection->fd, SHUT_RDWR) == 0;
  }
  // the next packet of the client on the connection, which carries the session, is lost: the server closes the connection
  // instead of reading it, and says "not received" about its queries, if the client asks; returns whether there is one
  bool lose_next_packet(uint64 key_id, uint64 session_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    auto connection = it == sessions_.end() ? nullptr : get_connection(it->second.connection);
    if (connection == nullptr) {
      return false;
    }
    connection->loses_next_packet = true;
    return true;
  }
  // the next connections, whose first packet is encrypted with the key, are closed instead of reading it, the number is
  // count, so the client gets nothing on them
  void lose_connections(uint64 key_id, int count) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    lost_connections_[key_id] = count;
  }
  // the number of the connections, which lose_connections() still has to close
  int lost_connections_left(uint64 key_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    return lost_connections_[key_id];
  }
  // a strict server: from now on every client message of the session is ignored and answered with
  // bad_msg_notification with the code (0: the session is accepted again); answers_pings: a pong comes before it, so the
  // client receives something between the refusals
  void reject_session(uint64 key_id, uint64 session_id, int32 code, bool answers_pings = false) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    rejected_sessions_[{key_id, session_id}] = code;
    answers_rejected_pings_ = answers_pings;
  }
  // the server says once with bad_msg_notification that it ignored the last client message of the session; returns
  // whether it was sent
  bool refuse_last_message(uint64 key_id, uint64 session_id, int32 code) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    if (it == sessions_.end()) {
      return false;
    }
    auto &session = it->second;
    add_session_event("bad_msg", session.connection, 0, it->first, session.last_msg_id, code);
    auto body = Tl().i32(0xa7eff811).i64(session.last_msg_id).i32(static_cast<uint32>(session.last_seq_no)).i32(code).s;
    return session_send(it->first, session, body, true, false);
  }
  // one more pong for the last ping of the session; returns whether it was sent
  bool send_pong(uint64 key_id, uint64 session_id) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find({key_id, session_id});
    return it != sessions_.end() && it->second.last_ping.first != 0 &&
           session_send(it->first, it->second,
                        Tl().i32(0x347773c5).i64(it->second.last_ping.first).i64(it->second.last_ping.second).s, true,
                        false);
  }
  // from now on the msg_ids of the server messages in the sessions of the key are created `offset` seconds later
  void set_time_offset(uint64 key_id, int32 offset) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    time_offsets_[key_id] = offset;
  }
  // answers a query of a live session and fails the session in the same container: rpc_result and
  // bad_msg_notification with the code for the query
  bool send_result_and_bad_msg_to_session(uint64 session_id, uint64 req_msg_id, const string &result, int32 code) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    for (auto &it : sessions_) {
      if (it.first.second != session_id) {
        continue;
      }
      auto &session = it.second;
      auto answer_id = next_msg_id(true, it.first.first);
      auto answer_seq_no = 2 * session.content_count++ + 1;
      auto answer = Tl().i32(0xf35c6d01).i64(req_msg_id).raw(result).s;
      auto bad_msg = Tl().i32(0xa7eff811).i64(req_msg_id).i32(0).i32(static_cast<uint32>(code)).s;
      Tl container;
      container.i32(0x73f1f8dc).i32(2);
      container.i64(answer_id).i32(static_cast<uint32>(answer_seq_no)).i32(static_cast<uint32>(answer.size()));
      container.raw(answer);
      container.i64(next_msg_id(true, it.first.first)).i32(static_cast<uint32>(2 * session.content_count));
      container.i32(static_cast<uint32>(bad_msg.size())).raw(bad_msg);
      bool is_sent = write_to_session(it.first, session.connection, next_msg_id(false, it.first.first),
                                      2 * session.content_count, container.s);
      session.outbox.push_back({answer_id, answer_seq_no, answer, is_sent});
      return is_sent;
    }
    return false;
  }
  vector<SessionEvent> session_events() {
    std::lock_guard<std::mutex> guard(session_mutex_);
    return session_events_;
  }
  vector<SessionInfo> sessions() {
    std::lock_guard<std::mutex> guard(session_mutex_);
    vector<SessionInfo> result;
    for (auto &it : sessions_) {
      SessionInfo info;
      info.key_id = it.first.first;
      info.session_id = it.first.second;
      info.connection = it.second.connection;
      info.is_live = is_live(it.second.connection, it.first);
      info.content_count = it.second.content_count;
      for (auto &message : it.second.outbox) {
        info.unacked.push_back(message.msg_id);
        info.unsent += !message.is_sent;
      }
      info.last_msg_id = it.second.last_msg_id;
      info.last_seq_no = it.second.last_seq_no;
      info.last_update_query = it.second.last_update_query;
      result.push_back(std::move(info));
    }
    return result;
  }

 private:
  std::map<uint64, std::pair<string, string>> keys_;
  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<int> connection_count_{0};
  std::atomic<uint64> activity_{0};
  std::thread accept_thread_;
  vector<std::thread> threads_;
  std::mutex mutex_;
  vector<WireMessage> messages_;
  std::function<void(FakeDc &, const WireMessage &)> query_handler_;
  std::atomic<bool> auto_service_{false};
  std::map<int, ConnectionLife> lives_;  // under connections_mutex_
  std::mutex keys_mutex_;                // keys_ and the RSA key, because keys are added by the reading threads
  bool can_create_keys_ = false;
  td::BigNum rsa_n_;
  td::BigNum rsa_d_;
  int64 rsa_fingerprint_ = 0;
  vector<CreatedKey> created_keys_;
  std::set<uint64> forgotten_keys_;
  static constexpr double SALT_PERIOD = 1800;
  std::map<uint64, uint64> salts_;  // key id -> the only accepted salt; keys without an entry accept any salt
  vector<BadSalt> bad_salts_;
  bool rotate_salts_ = false;  // see set_salt_rotation
  std::map<uint64, double> salt_times_;  // key id -> the time of its first salt

  // the session layer; session_mutex_ is never taken under connections_mutex_ or a write_mutex
  using SessionKey = std::pair<uint64, uint64>;  // (key_id, session_id)
  struct OutboxMessage {
    uint64 msg_id = 0;
    int32 seq_no = 0;
    string body;
    bool is_sent = false;
  };
  struct ServerSession {
    int connection = 0;  // the latest connection, which carried the session
    int32 content_count = 0;
    vector<OutboxMessage> outbox;  // content-related messages, which the client didn't acknowledge, by msg_id
    uint64 last_msg_id = 0;        // the last accepted client message
    int32 last_seq_no = 0;
    std::set<uint64> query_msg_ids;  // the accepted content-related client messages, see on_msgs_state_req
    uint64 last_update_query = 0;  // see SessionInfo
    std::pair<uint64, uint64> last_ping;  // the msg_id and the ping_id
  };
  enum class Relevance { Any, Content, NotContent };
  std::atomic<bool> session_layer_{false};
  std::mutex session_mutex_;
  std::map<SessionKey, ServerSession> sessions_;
  vector<SessionEvent> session_events_;
  std::map<SessionKey, int32> rejected_sessions_;  // the code of bad_msg_notification for every client message
  bool answers_rejected_pings_ = false;            // see reject_session
  std::map<uint64, int> lost_connections_;         // see lose_connections
  std::set<uint64> lost_ack_msg_ids_;              // see lose_acks
  std::set<uint64> acked_msg_ids_;                 // see is_acked
  uint64 update_query_count_ = 0;                  // the queries outside of invokeWithoutUpdates
  std::map<uint64, int32> time_offsets_;           // key id -> seconds added to the time of the server msg_ids
  bool hold_acks_ = false;                         // see hold_acks
  vector<std::pair<SessionKey, std::set<uint64>>> held_acks_;
  bool hold_resends_ = false;  // see hold_resends
  vector<SessionKey> held_resends_;

  // the state of a key exchange, by its server_nonce: a client can go on with it on another connection, for example after
  // the network was switched off during the exchange
  struct Exchange {
    double start_time = now();
    std::atomic<bool> is_finished{false};  // it stays, because the client repeats its last request, if the answer is lost
    std::mutex mutex;
    td::UInt128 nonce;
    td::UInt128 server_nonce;
    td::UInt256 new_nonce;
    bool is_temp = false;
    int32 expires_in = 0;
    td::mtproto::DhHandshake dh;
  };

  std::map<string, std::shared_ptr<Exchange>> exchanges_;  // under keys_mutex_

  struct Connection {
    int fd = -1;
    std::mutex write_mutex;
    td::AesCtrState output;  // server to client: key and iv from the reversed header
    uint64 key_id = 0;
    string key;
    uint64 salt = 0;
    uint64 session_id = 0;
    bool has_session = false;
    uint32 seq_no = 0;
    std::atomic<bool> loses_next_packet{false};
  };
  std::mutex connections_mutex_;
  std::map<int, std::shared_ptr<Connection>> connections_;
  std::atomic<uint32> server_msg_counter_{0};

  std::shared_ptr<Connection> get_connection(int id) {
    std::lock_guard<std::mutex> guard(connections_mutex_);
    auto it = connections_.find(id);
    return it == connections_.end() ? nullptr : it->second;
  }

  // MTProto 2.0, server to client: msg_id is odd: 1 mod 4 for responses, 3 mod 4 for other messages; with the key of
  // a session under session_mutex_ its time offset is added
  uint64 next_msg_id(bool is_response, uint64 key_id = 0) {
    int32 offset = 0;
    if (key_id != 0) {
      auto it = time_offsets_.find(key_id);
      offset = it == time_offsets_.end() ? 0 : it->second;
    }
    return (static_cast<uint64>(td::Clocks::system() + offset) << 32) |
           (static_cast<uint64>(++server_msg_counter_) << 2) | (is_response ? 1 : 3);
  }

  // without the session layer every message gets the next odd seq_no of the connection; with it the message goes to
  // the session of the connection, and is_content_related chooses its seq_no and whether it waits for an acknowledgment
  bool send_message(int id, const string &body, bool is_response, bool is_content_related = true) {
    auto connection = get_connection(id);
    if (connection == nullptr) {
      return false;
    }
    if (session_layer_) {
      SessionKey key;
      {
        std::lock_guard<std::mutex> guard(connection->write_mutex);
        if (!connection->has_session) {
          return false;
        }
        key = {connection->key_id, connection->session_id};
      }
      std::lock_guard<std::mutex> guard(session_mutex_);
      auto it = sessions_.find(key);
      return it != sessions_.end() && session_send(key, it->second, body, is_response, is_content_related);
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    if (!connection->has_session) {
      return false;
    }
    auto msg_id = next_msg_id(is_response);
    connection->seq_no += 2;
    return write_message(*connection, msg_id, static_cast<int32>(connection->seq_no - 1), body);
  }

  // encrypts the message with the key of the connection and writes it; under connection.write_mutex
  bool write_message(Connection &connection, uint64 msg_id, int32 seq_no, const string &body) {
    // MTProto 2.0, server to client: x = 8
    string plain = Tl().i64(connection.salt).i64(connection.session_id).i64(msg_id).i32(static_cast<uint32>(seq_no))
                       .i32(static_cast<uint32>(body.size())).raw(body).s;
    plain.append(12 + (16 - (plain.size() + 12) % 16) % 16, '\x5a');
    string to_hash = connection.key.substr(88 + 8, 32) + plain;
    string hash(32, '\0');
    td::sha256(to_hash, hash);
    td::UInt128 msg_key;
    std::memcpy(msg_key.raw, hash.data() + 8, 16);
    td::UInt256 aes_key;
    td::UInt256 aes_iv;
    td::mtproto::KDF2(connection.key, msg_key, 8, &aes_key, &aes_iv);
    string encrypted(plain.size(), '\0');
    td::aes_ige_encrypt(as_slice(aes_key), as_mutable_slice(aes_iv), plain, encrypted);
    string frame = Tl().i32(static_cast<uint32>(24 + encrypted.size())).i64(connection.key_id).s;
    frame.append(reinterpret_cast<const char *>(msg_key.raw), 16);
    frame += encrypted;
    connection.output.encrypt(frame, frame);
    ++activity_;
    return write_all(connection.fd, frame.data(), frame.size());
  }

  // closes the connection at its first packet, if lose_connections() told it
  bool is_connection_lost(Connection &connection, uint64 key_id) {
    {
      std::lock_guard<std::mutex> guard(connection.write_mutex);
      if (connection.has_session) {
        return false;
      }
    }
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = lost_connections_.find(key_id);
    if (it == lost_connections_.end() || it->second == 0) {
      return false;
    }
    it->second--;
    shutdown(connection.fd, SHUT_RDWR);
    return true;
  }

  // ---------------------------------------------------------------- session layer, under session_mutex_
  void add_session_event(const char *kind, int connection, int other_connection, const SessionKey &key, uint64 msg_id,
                         int32 value) {
    session_events_.push_back({now(), kind, connection, other_connection, key.first, key.second, msg_id, value});
  }

  // whether the connection carries the session and its client didn't close it; a closed client socket is seen at
  // once (POLLRDHUP), before its reading thread gets to the end of the stream; under connection.write_mutex
  static bool carries(const Connection &connection, const SessionKey &key) {
    if (!connection.has_session || connection.key_id != key.first || connection.session_id != key.second) {
      return false;
    }
    pollfd pfd{connection.fd, POLLRDHUP, 0};
    return poll(&pfd, 1, 0) == 0;
  }
  bool is_live(int id, const SessionKey &key) {
    auto connection = id == 0 ? nullptr : get_connection(id);
    if (connection == nullptr) {
      return false;
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    return carries(*connection, key);
  }

  // writes a message of the session on the connection, if the connection is live and still carries the session
  bool write_to_session(const SessionKey &key, int id, uint64 msg_id, int32 seq_no, const string &body) {
    auto connection = id == 0 ? nullptr : get_connection(id);
    if (connection == nullptr) {
      return false;
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    return carries(*connection, key) && write_message(*connection, msg_id, seq_no, body);
  }

  // seq_no = 2 * (the number of content-related messages created before) + 1 for a content-related message; such a
  // message stays in the outbox until it is acknowledged, and is queued there, if it can't be sent now
  bool session_send(const SessionKey &key, ServerSession &session, const string &body, bool is_response,
                    bool is_content_related) {
    auto msg_id = next_msg_id(is_response, key.first);
    auto seq_no = is_content_related ? 2 * session.content_count++ + 1 : 2 * session.content_count;
    bool is_sent = write_to_session(key, session.connection, msg_id, seq_no, body);
    if (!is_content_related) {
      return is_sent;
    }
    if (!is_sent) {
      add_session_event("queue", session.connection, 0, key, msg_id, 0);
    }
    session.outbox.push_back({msg_id, seq_no, body, is_sent});
    return true;
  }

  // a container of messages, which don't get into the outbox
  bool write_container(const SessionKey &key, ServerSession &session, vector<ContainedMessage> messages,
                       bool is_gzipped = false) {
    auto gzip = [](const string &body) {
      return Tl().i32(0x3072cfa1).raw(tl_bytes(td::gzencode(body, 10).as_slice().str())).s;
    };
    Tl container;
    container.i32(0x73f1f8dc).i32(static_cast<uint32>(messages.size()));
    for (auto &message : messages) {
      auto body = message.is_gzipped ? gzip(message.body) : message.body;
      container.i64(message.msg_id == 0 ? next_msg_id(false, key.first) : message.msg_id);
      container.i32(static_cast<uint32>(2 * session.content_count++ + 1))
          .i32(static_cast<uint32>(body.size()))
          .raw(body);
    }
    return write_to_session(key, session.connection, next_msg_id(false, key.first), 2 * session.content_count,
                            is_gzipped ? gzip(container.s) : container.s);
  }

  // a client message of the session arrived on the connection
  void attach_session(int id, const SessionKey &key, uint64 first_msg_id, uint64 salt) {
    std::lock_guard<std::mutex> guard(session_mutex_);
    auto it = sessions_.find(key);
    if (it == sessions_.end()) {
      auto &session = sessions_[key];
      session.connection = id;
      add_session_event("new_session", id, 0, key, first_msg_id, 0);
      // new_session_created first_msg_id:long unique_id:long server_salt:long, which must be acknowledged
      session_send(key, session, Tl().i32(0x9ec20908).i64(first_msg_id).i64(td::Random::secure_uint64()).i64(salt).s,
                   false, true);
      return;
    }
    auto &session = it->second;
    if (session.connection == id) {
      return;
    }
    if (id < session.connection && !is_live(id, key)) {
      return;  // the last packet of a closed connection, which its thread reads after the first one of the next connection
    }
    auto previous = session.connection;
    if (is_live(previous, key)) {
      add_session_event("duplicate", id, previous, key, first_msg_id, 0);
    }
    session.connection = id;
    if (hold_resends_ && !session.outbox.empty()) {
      held_resends_.push_back(key);
      add_session_event("resend_held", id, previous, key, first_msg_id, static_cast<int32>(session.outbox.size()));
      return;
    }
    resend_outbox(key, session, id);
    add_session_event("attach", id, previous, key, first_msg_id, static_cast<int32>(session.outbox.size()));
  }

  void resend_outbox(const SessionKey &key, ServerSession &session, int id) {
    // msg_container messages:vector<%Message> with the original msg_id and seq_no of every message
    Tl container;
    container.i32(0x73f1f8dc).i32(static_cast<uint32>(session.outbox.size()));
    for (auto &message : session.outbox) {
      container.i64(message.msg_id).i32(static_cast<uint32>(message.seq_no));
      container.i32(static_cast<uint32>(message.body.size())).raw(message.body);
    }
    if (!session.outbox.empty() &&
        write_to_session(key, id, next_msg_id(false, key.first), 2 * session.content_count, container.s)) {
      for (auto &message : session.outbox) {
        message.is_sent = true;
      }
    }
  }

  // the checks of a client message by a server; a bad message is ignored and answered with bad_msg_notification
  bool check_client_message(const WireMessage &base, uint64 msg_id, int32 seq_no, Relevance relevance,
                            uint64 ping_id = 0) {
    if (!session_layer_) {
      return true;
    }
    std::lock_guard<std::mutex> guard(session_mutex_);
    SessionKey key{base.key_id, base.session_id};
    auto it = sessions_.find(key);
    if (it == sessions_.end()) {
      return true;
    }
    auto &session = it->second;
    int32 code = 0;
    auto rejected = rejected_sessions_.find(key);
    if (rejected != rejected_sessions_.end() && rejected->second != 0) {
      code = rejected->second;
      if (answers_rejected_pings_ && ping_id != 0) {
        session_send(key, session, Tl().i32(0x347773c5).i64(msg_id).i64(ping_id).s, true, false);
      }
    } else if (session.last_msg_id != 0 && msg_id <= session.last_msg_id) {
      code = 16;  // msg_id too low
    } else if (session.last_msg_id != 0 && (seq_no < session.last_seq_no ||
                                            (seq_no == session.last_seq_no && (seq_no & 1) != 0))) {
      code = 32;  // msg_seqno too low
    } else if (relevance == Relevance::Content && (seq_no & 1) == 0) {
      code = 35;  // odd msg_seqno expected
    } else if (relevance == Relevance::NotContent && (seq_no & 1) != 0) {
      code = 34;  // even msg_seqno expected
    }
    if (code != 0) {
      add_session_event("bad_msg", base.connection, 0, key, msg_id, code);
      // bad_msg_notification bad_msg_id:long bad_msg_seqno:int error_code:int, which needs no acknowledgment
      session_send(key, session, Tl().i32(0xa7eff811).i64(msg_id).i32(static_cast<uint32>(seq_no)).i32(code).s, true,
                   false);
      return false;
    }
    session.last_msg_id = msg_id;
    session.last_seq_no = seq_no;
    if (relevance == Relevance::Content) {
      session.query_msg_ids.insert(msg_id);
    }
    if (ping_id != 0) {
      session.last_ping = {msg_id, ping_id};
    }
    return true;
  }

  // msgs_state_req msg_ids:Vector<long>, which TDLib sends for its queries of unknown state on a new connection, after
  // the connection, which carried them, was closed: answered with msgs_state_info req_msg_id:long info:string, as a
  // server does: 4 (received) for a query received in the session, whose answer is in the outbox or comes later, 2 (not
  // received) for one, which was lost with the closed connection, while a later one was received on the new connection,
  // and 3 (not received, the msg_id is too high) for another one; the client then sends it again
  void on_msgs_state_req(const WireMessage &base, uint64 msg_id, td::Slice body) {
    if (!session_layer_ || body.size() < 12 || td::as<uint32>(body.begin() + 4) != 0x1cb5c415) {
      return;
    }
    std::lock_guard<std::mutex> guard(session_mutex_);
    SessionKey key{base.key_id, base.session_id};
    auto it = sessions_.find(key);
    if (it == sessions_.end()) {
      return;
    }
    auto count = td::as<uint32>(body.begin() + 8);
    string info;
    for (uint32 i = 0; i < count && 12 + 8 * (i + 1) <= body.size(); i++) {
      auto asked = td::as<uint64>(body.begin() + 12 + 8 * i);
      auto &received = it->second.query_msg_ids;
      info += static_cast<char>(received.count(asked) != 0                        ? 4
                                : !received.empty() && asked < *received.rbegin() ? 2
                                                                                  : 3);
    }
    for (size_t i = 0; i < info.size(); i++) {
      add_session_event("state", base.connection, 0, key, td::as<uint64>(body.begin() + 12 + 8 * i), info[i]);
    }
    session_send(key, it->second, Tl().i32(0x04deb57d).i64(msg_id).raw(tl_bytes(info)).s, true, false);
  }

  // msgs_ack msg_ids:Vector<long>: the acknowledged messages leave the outbox
  void on_client_ack(const WireMessage &base, td::Slice body) {
    if (!session_layer_ || body.size() < 12 || td::as<uint32>(body.begin() + 4) != 0x1cb5c415) {
      return;
    }
    std::set<uint64> acked;
    auto count = td::as<uint32>(body.begin() + 8);
    for (size_t i = 0; i < count && 12 + 8 * (i + 1) <= body.size(); i++) {
      acked.insert(td::as<uint64>(body.begin() + 12 + 8 * i));
    }
    std::lock_guard<std::mutex> guard(session_mutex_);
    SessionKey key{base.key_id, base.session_id};
    acked_msg_ids_.insert(acked.begin(), acked.end());
    if (hold_acks_) {
      add_session_event("ack_held", base.connection, 0, key, acked.empty() ? 0 : *acked.begin(),
                        static_cast<int32>(acked.size()));
      held_acks_.emplace_back(key, std::move(acked));
      return;
    }
    apply_ack(key, acked, base.connection);
  }

  void apply_ack(const SessionKey &key, const std::set<uint64> &acked, int connection) {
    auto it = sessions_.find(key);
    if (it == sessions_.end()) {
      return;
    }
    auto &outbox = it->second.outbox;
    auto old_size = outbox.size();
    outbox.erase(std::remove_if(outbox.begin(), outbox.end(),
                                [&](const OutboxMessage &message) {
                                  return message.is_sent && acked.count(message.msg_id) != 0 &&
                                         lost_ack_msg_ids_.count(message.msg_id) == 0;
                                }),
                 outbox.end());
    add_session_event("ack", connection, 0, key, 0, static_cast<int32>(old_size - outbox.size()));
  }

  void accept_loop() {
    while (!stop_) {
      pollfd pfd{listen_fd_, POLLIN, 0};
      if (poll(&pfd, 1, 100) <= 0) {
        continue;
      }
      int fd = accept(listen_fd_, nullptr, nullptr);
      if (fd < 0) {
        continue;
      }
      int id = ++connection_count_;
      {
        std::lock_guard<std::mutex> guard(connections_mutex_);
        lives_[id].id = id;
        lives_[id].open_time = now();
      }
      threads_.emplace_back([this, fd, id] {
        serve(fd, id);
        auto connection = get_connection(id);
        if (connection != nullptr) {
          std::lock_guard<std::mutex> guard(connection->write_mutex);
          connection->has_session = false;
        }
        close(fd);
        std::lock_guard<std::mutex> guard(connections_mutex_);
        lives_[id].close_time = now();
      });
    }
  }

  bool read_exact(int fd, char *buf, size_t size) {
    size_t done = 0;
    while (done < size) {
      if (stop_) {
        return false;
      }
      pollfd pfd{fd, POLLIN, 0};
      if (poll(&pfd, 1, 100) <= 0) {
        continue;
      }
      auto r = ::read(fd, buf + done, size - done);
      ++activity_;
      if (r <= 0) {
        return false;
      }
      done += static_cast<size_t>(r);
    }
    return true;
  }

  bool write_all(int fd, const char *buf, size_t size) {  // without SIGPIPE, if the client closed the socket
    return ::send(fd, buf, size, MSG_NOSIGNAL) == static_cast<ssize_t>(size);
  }

  void serve(int fd, int id) {
    // SOCKS5: greeting, no authentication, CONNECT request
    char buf[262];
    if (!read_exact(fd, buf, 2) || buf[0] != 5 || !read_exact(fd, buf + 2, static_cast<unsigned char>(buf[1]))) {
      return;
    }
    if (!write_all(fd, "\x05\x00", 2) || !read_exact(fd, buf, 4) || buf[1] != 1) {
      return;
    }
    size_t addr_size = buf[3] == 1 ? 4 : buf[3] == 4 ? 16 : 0;
    if (buf[3] == 3) {
      if (!read_exact(fd, buf, 1)) {
        return;
      }
      addr_size = static_cast<unsigned char>(buf[0]);
    }
    if (!read_exact(fd, buf, addr_size + 2) || !write_all(fd, "\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10)) {
      return;
    }

    // obfuscated transport: the client encrypts with AES-CTR, key = header[8:40], iv = header[40:56]
    char header[64];
    if (!read_exact(fd, header, 64)) {
      return;
    }
    td::AesCtrState state;
    state.init(td::Slice(header + 8, 32), td::Slice(header + 40, 16));
    char decrypted[64];
    state.decrypt(td::Slice(header, 64), td::MutableSlice(decrypted, 64));
    auto tag = td::as<uint32>(decrypted + 56);
    if (tag != 0xdddddddd && tag != 0xeeeeeeee) {
      WireMessage message;
      message.time = now();
      message.connection = id;
      message.key = "bad-transport";
      return add(std::move(message));
    }
    int dc = td::as<td::int16>(decrypted + 60);
    auto connection = std::make_shared<Connection>();
    {
      connection->fd = fd;
      string reversed(header, 64);
      std::reverse(reversed.begin(), reversed.end());
      connection->output.init(td::Slice(reversed).substr(8, 32), td::Slice(reversed).substr(40, 16));
      std::lock_guard<std::mutex> guard(connections_mutex_);
      connections_[id] = connection;
    }
    while (!stop_) {
      char size_buf[4];
      if (!read_exact(fd, size_buf, 4)) {
        return;
      }
      state.decrypt(td::Slice(size_buf, 4), td::MutableSlice(size_buf, 4));
      auto size = td::as<uint32>(size_buf) & 0x7fffffff;  // the high bit asks for a quick ack
      if (size > (1 << 24)) {
        return;
      }
      string packet(size, '\0');
      if (!read_exact(fd, &packet[0], size) || connection->loses_next_packet) {
        return;
      }
      state.decrypt(packet, packet);
      process_packet(packet, id, dc);
    }
  }

  void add(WireMessage &&message) {
    std::lock_guard<std::mutex> guard(mutex_);
    messages_.push_back(std::move(message));
  }

  void process_packet(td::Slice packet, int connection, int dc) {
    if (packet.size() < 8) {
      return;
    }
    WireMessage base;
    base.time = now();
    base.connection = connection;
    base.dc = dc;
    base.key_id = td::as<uint64>(packet.begin());
    if (base.key_id == 0) {  // unencrypted: msg_id:long length:int body
      if (packet.size() >= 24) {
        base.key = "none";
        base.name = tl_name(td::as<uint32>(packet.begin() + 20));
        add(WireMessage(base));
        if (can_create_keys_) {
          exchange_keys(packet.substr(20), connection);
        }
      }
      return;
    }
    std::pair<string, string> found_key;
    bool is_forgotten = false;
    {
      std::lock_guard<std::mutex> guard(keys_mutex_);
      auto it = keys_.find(base.key_id);
      if (it != keys_.end()) {
        found_key = it->second;
      }
      is_forgotten = forgotten_keys_.count(base.key_id) != 0;
    }
    if (found_key.first.empty() || packet.size() < 24 + 32) {
      base.key = "unknown";
      add(std::move(base));
      if (is_forgotten) {
        send_transport_error(connection, -404);
      }
      return;
    }
    base.key = found_key.first;
    // MTProto 2.0, client to server: x = 0; the padding of the transport is cut by the 16-byte alignment
    size_t encrypted_size = (packet.size() - 24) / 16 * 16;
    auto msg_key = td::as<td::UInt128>(packet.begin() + 8);
    td::UInt256 aes_key;
    td::UInt256 aes_iv;
    td::mtproto::KDF2(found_key.second, msg_key, 0, &aes_key, &aes_iv);
    string plain(encrypted_size, '\0');
    td::aes_ige_decrypt(as_slice(aes_key), as_mutable_slice(aes_iv), packet.substr(24, encrypted_size), plain);
    // salt:long session_id:long msg_id:long seq_no:int length:int body
    auto length = td::as<uint32>(plain.data() + 28);
    if (length + 32 > plain.size()) {
      base.parse_error = true;
      add(std::move(base));
      return;
    }
    auto connection_state = get_connection(connection);
    if (connection_state != nullptr && is_connection_lost(*connection_state, base.key_id)) {
      return;
    }
    base.session_id = td::as<uint64>(plain.data() + 8);
    uint64 salt = td::as<uint64>(plain.data());
    uint64 msg_id = td::as<uint64>(plain.data() + 16);
    bool is_bad_salt = false;
    {
      std::lock_guard<std::mutex> guard(keys_mutex_);
      auto it = salts_.find(base.key_id);
      if (it != salts_.end()) {
        auto number = get_salt_number(base.key_id);
        if (salt != it->second + number && (number == 0 || salt != it->second + number - 1)) {
          is_bad_salt = true;
          bad_salts_.push_back({now(), connection, base.key_id, base.session_id, msg_id, salt});
          salt = it->second + number;
        }
      }
    }
    if (connection_state != nullptr) {
      std::lock_guard<std::mutex> guard(connection_state->write_mutex);
      connection_state->key_id = base.key_id;
      connection_state->key = found_key.second;
      connection_state->salt = salt;
      connection_state->session_id = base.session_id;
      connection_state->has_session = true;
    }
    {
      std::lock_guard<std::mutex> guard(connections_mutex_);
      lives_[connection].session_id = base.session_id;
    }
    if (session_layer_) {
      attach_session(connection, {base.key_id, base.session_id}, msg_id, salt);
    }
    if (is_bad_salt) {
      // bad_server_salt bad_msg_id:long bad_msg_seqno:int error_code:int new_server_salt:long; the message is ignored
      send_message(connection,
                   Tl().i32(0xedab447b).i64(msg_id).i32(td::as<uint32>(plain.data() + 24)).i32(48).i64(salt).s, true,
                   false);
      return;
    }
    process_body(td::Slice(plain).substr(32, length), base, msg_id, td::as<int32>(plain.data() + 24));
  }

  // the number of the salt of a key, which is used now; under keys_mutex_
  uint64 get_salt_number(uint64 key_id) {
    if (!rotate_salts_) {
      return 0;
    }
    auto &start_time = salt_times_[key_id];
    if (start_time == 0) {
      start_time = now();
    }
    return static_cast<uint64>((now() - start_time) / SALT_PERIOD);
  }

  // get_future_salts num:int, answered with
  // future_salts#ae500895 req_msg_id:long now:int salts:vector<future_salt valid_since:int valid_until:int salt:long>
  void on_get_future_salts(const WireMessage &base, uint64 msg_id, td::Slice body) {
    Tl answer;
    {
      std::lock_guard<std::mutex> guard(keys_mutex_);
      if (!rotate_salts_ || body.size() < 8) {
        return;
      }
      auto count = td::clamp(static_cast<int32>(td::as<int32>(body.begin() + 4)), 1, 64);
      auto number = get_salt_number(base.key_id);
      auto it = salts_.find(base.key_id);
      auto salt = it == salts_.end() ? 0x5a17 : it->second;
      answer.i32(0xae500895).i64(msg_id).i32(static_cast<uint32>(now()));
      answer.i32(static_cast<uint32>(count));
      for (auto i = number; i < number + static_cast<uint64>(count); i++) {
        auto valid_since = salt_times_[base.key_id] + SALT_PERIOD * static_cast<double>(i);
        answer.i32(static_cast<uint32>(valid_since)).i32(static_cast<uint32>(valid_since + 2 * SALT_PERIOD));
        answer.i64(salt + i);
      }
    }
    send_message(base.connection, answer.s, true, false);
  }

  bool send_plain(int id, const string &body) {
    auto connection = get_connection(id);
    if (connection == nullptr) {
      return false;
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    auto msg_id =
        (static_cast<uint64>(td::Clocks::system()) << 32) | (static_cast<uint64>(++server_msg_counter_) << 2) | 1;
    string frame = Tl().i32(static_cast<uint32>(20 + body.size()))
                       .i64(0)
                       .i64(msg_id)
                       .i32(static_cast<uint32>(body.size()))
                       .raw(body)
                       .s;
    connection->output.encrypt(frame, frame);
    return write_all(connection->fd, frame.data(), frame.size());
  }

  void send_transport_error(int id, int32 code) {
    auto connection = get_connection(id);
    if (connection == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    string frame = Tl().i32(4).i32(static_cast<uint32>(code)).s;
    connection->output.encrypt(frame, frame);
    write_all(connection->fd, frame.data(), frame.size());
  }

  // the server side of https://core.telegram.org/mtproto/auth_key, enough for TDLib
  void exchange_keys(td::Slice body, int id) {
    auto connection = get_connection(id);
    if (connection == nullptr) {
      return;
    }
    td::TlParser parser(body);
    auto constructor = static_cast<uint32>(parser.fetch_int());
    std::shared_ptr<Exchange> exchange;
    if (constructor == 0xbe7e8ef1) {
      exchange = std::make_shared<Exchange>();
    } else if (body.size() >= 36) {  // nonce:int128 server_nonce:int128 are the first fields of the other requests
      std::lock_guard<std::mutex> guard(keys_mutex_);
      auto it = exchanges_.find(body.substr(20, 16).str());
      if (it != exchanges_.end()) {
        exchange = it->second;
      }
    }
    if (exchange == nullptr) {
      return;
    }
    auto &ex = *exchange;
    std::lock_guard<std::mutex> exchange_guard(ex.mutex);
    if (constructor == 0xbe7e8ef1) {  // req_pq_multi nonce:int128
      ex.nonce = parser.fetch_binary<td::UInt128>();
      td::Random::secure_bytes(ex.server_nonce.raw, sizeof(ex.server_nonce.raw));
      string pq = td::hex_decode("17ED48941A08F981").move_as_ok();  // 0x494C553B * 0x53911073, the documented example
      std::lock_guard<std::mutex> guard(keys_mutex_);
      exchanges_[raw_bytes(ex.server_nonce.raw, 16)] = exchange;
      send_plain(id, Tl().i32(0x05162463)
                         .raw(raw_bytes(ex.nonce.raw, 16))
                         .raw(raw_bytes(ex.server_nonce.raw, 16))
                         .raw(tl_bytes(pq))
                         .vec({Tl().i64(static_cast<uint64>(rsa_fingerprint_)).s})
                         .s);
      return;
    }
    if (constructor == 0xd712e4be) {  // req_DH_params nonce server_nonce p q public_key_fingerprint encrypted_data
      parser.fetch_binary<td::UInt128>();
      parser.fetch_binary<td::UInt128>();
      parser.fetch_string<string>();
      parser.fetch_string<string>();
      parser.fetch_long();
      auto encrypted = parser.fetch_string<string>();
      if (parser.get_error() || encrypted.size() != 256) {
        return;
      }
      // RSA_PAD: key_aes_encrypted = temp_key_xor + aes_encrypted
      string decrypted;
      {
        std::lock_guard<std::mutex> guard(keys_mutex_);
        td::BigNumContext context;
        td::BigNum m;
        td::BigNum::mod_exp(m, td::BigNum::from_binary(encrypted), rsa_d_, rsa_n_, context);
        decrypted = m.to_binary(256);
      }
      string aes_encrypted = decrypted.substr(32);
      string temp_key(32, '\0');
      td::sha256(aes_encrypted, temp_key);
      for (size_t i = 0; i < 32; i++) {
        temp_key[i] = static_cast<char>(temp_key[i] ^ decrypted[i]);
      }
      string data_with_hash(224, '\0');
      string iv(32, '\0');
      td::aes_ige_decrypt(temp_key, iv, aes_encrypted, data_with_hash);
      string data = data_with_hash.substr(0, 192);
      std::reverse(data.begin(), data.end());
      string hash(32, '\0');
      td::sha256(temp_key + data, hash);
      if (hash != data_with_hash.substr(192)) {
        return;
      }
      td::TlParser inner(data);
      auto inner_constructor = static_cast<uint32>(inner.fetch_int());
      if (inner_constructor != 0x56fddf88 && inner_constructor != 0xa9f55f95) {  // p_q_inner_data_temp_dc, _dc
        return;
      }
      inner.fetch_string<td::Slice>();
      inner.fetch_string<td::Slice>();
      inner.fetch_string<td::Slice>();
      inner.fetch_binary<td::UInt128>();
      inner.fetch_binary<td::UInt128>();
      ex.new_nonce = inner.fetch_binary<td::UInt256>();
      inner.fetch_int();  // dc
      ex.is_temp = inner_constructor == 0x56fddf88;
      ex.expires_in = ex.is_temp ? inner.fetch_int() : 0;
      // server_DH_inner_data nonce server_nonce g dh_prime g_a server_time
      auto prime = dh_prime();
      int32 g = td::BigNum::from_binary(prime) % 3 == 2 ? 3 : 4;  // the generator must be a quadratic residue
      ex.dh = td::mtproto::DhHandshake();
      ex.dh.set_config(g, prime);
      string answer = Tl().i32(0xb5890dba)
                          .raw(raw_bytes(ex.nonce.raw, 16))
                          .raw(raw_bytes(ex.server_nonce.raw, 16))
                          .i32(static_cast<uint32>(g))
                          .raw(tl_bytes(prime))
                          .raw(tl_bytes(ex.dh.get_g_b()))
                          .i32(static_cast<uint32>(td::Clocks::system()))
                          .s;
      string answer_with_hash(20, '\0');
      td::sha1(answer, reinterpret_cast<unsigned char *>(&answer_with_hash[0]));
      answer_with_hash += answer;
      answer_with_hash.append((16 - answer_with_hash.size() % 16) % 16, '\0');
      td::UInt256 tmp_aes_key;
      td::UInt256 tmp_aes_iv;
      td::mtproto::tmp_KDF(ex.server_nonce, ex.new_nonce, &tmp_aes_key, &tmp_aes_iv);
      td::aes_ige_encrypt(as_slice(tmp_aes_key), as_mutable_slice(tmp_aes_iv), answer_with_hash, answer_with_hash);
      send_plain(id, Tl().i32(0xd0e8075c)
                         .raw(raw_bytes(ex.nonce.raw, 16))
                         .raw(raw_bytes(ex.server_nonce.raw, 16))
                         .raw(tl_bytes(answer_with_hash))
                         .s);
      return;
    }
    if (constructor == 0xf5045f1f) {  // set_client_DH_params nonce server_nonce encrypted_data
      parser.fetch_binary<td::UInt128>();
      parser.fetch_binary<td::UInt128>();
      auto encrypted = parser.fetch_string<string>();
      if (parser.get_error() || encrypted.empty() || encrypted.size() % 16 != 0) {
        return;
      }
      td::UInt256 tmp_aes_key;
      td::UInt256 tmp_aes_iv;
      td::mtproto::tmp_KDF(ex.server_nonce, ex.new_nonce, &tmp_aes_key, &tmp_aes_iv);
      td::aes_ige_decrypt(as_slice(tmp_aes_key), as_mutable_slice(tmp_aes_iv), encrypted, encrypted);
      td::TlParser inner(td::Slice(encrypted).substr(20));  // SHA1 + client_DH_inner_data + padding
      if (static_cast<uint32>(inner.fetch_int()) != 0x6643b654) {
        return;
      }
      inner.fetch_binary<td::UInt128>();
      inner.fetch_binary<td::UInt128>();
      inner.fetch_long();
      auto g_b = inner.fetch_string<string>();
      if (inner.get_error()) {
        return;
      }
      ex.dh.set_g_a(g_b);
      auto key = ex.dh.gen_key();
      string key_sha1(20, '\0');
      td::sha1(key.second, reinterpret_cast<unsigned char *>(&key_sha1[0]));
      string new_nonce_hash(20, '\0');
      td::sha1(raw_bytes(ex.new_nonce.raw, 32) + '\x01' + key_sha1.substr(0, 8),
               reinterpret_cast<unsigned char *>(&new_nonce_hash[0]));
      {
        std::lock_guard<std::mutex> guard(keys_mutex_);
        keys_[static_cast<uint64>(key.first)] = {ex.is_temp ? "temp" : "main", key.second};
        CreatedKey created;
        created.time = now();
        created.connection = id;
        created.id = static_cast<uint64>(key.first);
        created.is_temp = ex.is_temp;
        created.expires_in = ex.expires_in;
        created.salt = td::as<uint64>(ex.new_nonce.raw) ^ td::as<uint64>(ex.server_nonce.raw);
        created_keys_.push_back(created);
        salts_[created.id] = created.salt;
        salt_times_[created.id] = created.time;
        ex.is_finished = true;
      }
      send_plain(id, Tl().i32(0x3bcbf734)
                         .raw(raw_bytes(ex.nonce.raw, 16))
                         .raw(raw_bytes(ex.server_nonce.raw, 16))
                         .raw(new_nonce_hash.substr(4, 16))
                         .s);
      return;
    }
  }

  void process_body(td::Slice body, const WireMessage &base, uint64 msg_id, int32 seq_no) {
    if (body.size() < 4) {
      return;
    }
    auto id = td::as<uint32>(body.begin());
    if (id == 0x73f1f8dc) {  // msg_container messages:vector<%Message>
      auto count = td::as<uint32>(body.begin() + 4);
      size_t pos = 8;
      for (uint32 i = 0; i < count && pos + 16 <= body.size(); i++) {
        auto size = td::as<uint32>(body.begin() + pos + 12);
        process_body(body.substr(pos + 16, size), base, td::as<uint64>(body.begin() + pos),
                     td::as<int32>(body.begin() + pos + 8));
        pos += 16 + size;
      }
      // the msg_id of a container is above those of the messages in it, so it is checked after them
      check_client_message(base, msg_id, seq_no, Relevance::NotContent);
      return;
    }
    WireMessage message = base;
    message.msg_id = msg_id;
    if (id != 0x3072cfa1 && mtproto_ids.count(id) != 0) {  // service message: ack, ping, msgs_state_req, ...
      bool is_ping = (id == 0xf3427b8c || id == 0x7abe77ec) && body.size() >= 12;  // ping(_delay_disconnect)
      uint64 ping_id = 0;
      if (is_ping) {
        ping_id = td::as<uint64>(body.begin() + 4);
      }
      if (!check_client_message(base, msg_id, seq_no, id == 0x62d6b459 ? Relevance::NotContent : Relevance::Any,
                                ping_id)) {
        return;
      }
      if (id == 0x62d6b459) {
        on_client_ack(base, body);
      }
      if (id == 0xda69fb52) {
        on_msgs_state_req(base, msg_id, body);
      }
      if (id == 0xb921bd04) {
        on_get_future_salts(base, msg_id, body);
      }
      message.name = tl_name(id);
      if (auto_service_ && is_ping) {
        send_message(base.connection, Tl().i32(0x347773c5).i64(msg_id).i64(td::as<uint64>(body.begin() + 4)).s, true,
                     false);
      }
      return add(std::move(message));
    }
    if (!check_client_message(base, msg_id, seq_no, Relevance::Content)) {
      return;
    }
    message.is_query = true;
    parse_query(td::BufferSlice(body), message);
    if (session_layer_ && message.wrap_count == 0) {
      std::lock_guard<std::mutex> guard(session_mutex_);
      auto it = sessions_.find({base.key_id, base.session_id});
      if (it != sessions_.end()) {
        it->second.last_update_query = ++update_query_count_;
      }
    }
    if (auto_service_) {
      send_message(base.connection, Tl().i32(0x62d6b459).vec({Tl().i64(msg_id).s}).s, false, false);  // msgs_ack
    }
    auto raw = std::move(message.raw);
    message.raw.clear();
    add(WireMessage(message));
    message.raw = std::move(raw);
    if (query_handler_) {
      query_handler_(*this, message);
    }
  }

  static void parse_query(td::BufferSlice data, WireMessage &message) {
    td::TlBufferParser parser(&data);
    while (true) {
      auto id = static_cast<uint32>(parser.fetch_int());
      if (parser.get_error()) {
        message.parse_error = true;
        return;
      }
      switch (id) {
        case 0xda9b0d0d:  // invokeWithLayer layer:int query:!X
          parser.fetch_int();
          message.chain.push_back("invokeWithLayer");
          break;
        case 0xc1cd5ea9: {  // initConnection
          auto flags = parser.fetch_int();
          parser.fetch_int();
          for (int i = 0; i < 6; i++) {
            static_cast<td::TlParser &>(parser).fetch_string<td::Slice>();
          }
          if (flags & 1) {
            parser.fetch_int();
            static_cast<td::TlParser &>(parser).fetch_string<td::Slice>();
            parser.fetch_int();
          }
          if (flags & 2) {
            td::telegram_api::JSONValue::fetch(parser);
          }
          message.chain.push_back("initConnection");
          break;
        }
        case 0xcb9f372d:  // invokeAfterMsg msg_id:long query:!X
          parser.fetch_long();
          message.chain.push_back("invokeAfterMsg");
          break;
        case 0x3dc4b4f0: {  // invokeAfterMsgs msg_ids:Vector<long> query:!X
          parser.fetch_int();
          auto n = parser.fetch_int();
          for (int i = 0; i < n && !parser.get_error(); i++) {
            parser.fetch_long();
          }
          message.chain.push_back("invokeAfterMsgs");
          break;
        }
        case 0xbf9459b7:  // invokeWithoutUpdates query:!X
          message.wrap_count++;
          message.chain.push_back("invokeWithoutUpdates");
          break;
        case 0x3072cfa1: {  // gzip_packed packed_data:bytes
          auto packed = static_cast<td::TlParser &>(parser).fetch_string<td::Slice>();
          message.chain.push_back("gzip_packed");
          if (parser.get_error()) {
            message.parse_error = true;
            return;
          }
          return parse_query(td::gzdecode(packed), message);
        }
        default:
          message.name = tl_name(id);
          message.raw = data.as_slice().substr(data.size() - parser.get_left_len() - 4).str();
          if (message.name == "bots.setBotCommands" && parser.fetch_int() == 0x2f6cb2ab) {  // botCommandScopeDefault
            message.tag = static_cast<td::TlParser &>(parser).fetch_string<string>();
          }
          if (message.name == "messages.sendMessage") {  // flags:# peer:InputPeer reply_to:flags.0? message:string
            auto flags = parser.fetch_int();
            auto peer = static_cast<uint32>(parser.fetch_int());
            if ((peer == 0xdde8a54c || peer == 0x27bcbbfc) && (flags & 1) == 0) {  // inputPeerUser, inputPeerChannel
              message.long_args.push_back(parser.fetch_long());
              parser.fetch_long();
              message.tag = static_cast<td::TlParser &>(parser).fetch_string<string>();
              message.long_args.push_back(parser.fetch_long());  // random_id
            }
          }
          // flags:# peer:InputPeer reply_to:flags.0? media:InputMedia message:string random_id:long
          if (message.name == "messages.sendMedia") {
            auto flags = parser.fetch_int();
            auto peer = static_cast<uint32>(parser.fetch_int());
            if ((peer == 0xdde8a54c || peer == 0x27bcbbfc) && (flags & 1) == 0) {  // inputPeerUser, inputPeerChannel
              auto peer_id = parser.fetch_long();
              parser.fetch_long();
              // inputMediaDocument without optional fields, inputDocument id:long access_hash:long file_reference:bytes
              if (static_cast<uint32>(parser.fetch_int()) == 0xa8763ab5 && (parser.fetch_int() & 27) == 0 &&
                  static_cast<uint32>(parser.fetch_int()) == 0x1abfb575) {
                parser.fetch_long();
                parser.fetch_long();
                static_cast<td::TlParser &>(parser).fetch_string<td::Slice>();
                message.tag = static_cast<td::TlParser &>(parser).fetch_string<string>();
                message.long_args = {peer_id, parser.fetch_long()};  // random_id
              }
            }
          }
          // flags:# peer:InputPeer reply_to:flags.0? multi_media:Vector<InputSingleMedia>
          if (message.name == "messages.sendMultiMedia") {
            auto flags = parser.fetch_int();
            auto peer = static_cast<uint32>(parser.fetch_int());
            if ((peer == 0xdde8a54c || peer == 0x27bcbbfc) && (flags & 1) == 0) {  // inputPeerUser, inputPeerChannel
              message.long_args.push_back(parser.fetch_long());
              parser.fetch_long();
              parser.fetch_int();
              auto n = parser.fetch_int();
              for (int i = 0; i < n && !parser.get_error(); i++) {
                // inputSingleMedia without entities, its media is inputMediaDocument, as in messages.sendMedia
                if (static_cast<uint32>(parser.fetch_int()) != 0x1cc6e91f || parser.fetch_int() != 0 ||
                    static_cast<uint32>(parser.fetch_int()) != 0xa8763ab5 || (parser.fetch_int() & 27) != 0 ||
                    static_cast<uint32>(parser.fetch_int()) != 0x1abfb575) {
                  break;
                }
                parser.fetch_long();
                parser.fetch_long();
                static_cast<td::TlParser &>(parser).fetch_string<td::Slice>();
                message.long_args.push_back(parser.fetch_long());  // random_id
                static_cast<td::TlParser &>(parser).fetch_string<td::Slice>();
              }
            }
          }
          // flags:# from_peer:InputPeer id:Vector<int> random_id:Vector<long> to_peer:InputPeer
          if (message.name == "messages.forwardMessages") {
            parser.fetch_int();
            auto from_peer = static_cast<uint32>(parser.fetch_int());
            if (from_peer == 0xdde8a54c || from_peer == 0x27bcbbfc) {  // inputPeerUser, inputPeerChannel
              parser.fetch_long();
              parser.fetch_long();
              parser.fetch_int();
              auto n = parser.fetch_int();
              for (int i = 0; i < n && !parser.get_error(); i++) {
                message.int_args.push_back(parser.fetch_int());
              }
              parser.fetch_int();
              n = parser.fetch_int();
              message.long_args.push_back(0);
              for (int i = 0; i < n && !parser.get_error(); i++) {
                message.long_args.push_back(parser.fetch_long());
              }
              auto to_peer = static_cast<uint32>(parser.fetch_int());
              if (to_peer == 0xdde8a54c || to_peer == 0x27bcbbfc) {
                message.long_args[0] = parser.fetch_long();
              }
            }
          }
          if (message.name == "messages.editMessage") {  // flags:# peer:InputPeer id:int message:flags.11?string
            auto flags = parser.fetch_int();
            auto peer = static_cast<uint32>(parser.fetch_int());
            if (peer == 0xdde8a54c || peer == 0x27bcbbfc) {  // inputPeerUser, inputPeerChannel
              message.long_args.push_back(parser.fetch_long());
              parser.fetch_long();
              message.int_args.push_back(parser.fetch_int());
              if (flags & (1 << 11)) {
                message.tag = static_cast<td::TlParser &>(parser).fetch_string<string>();
              }
            }
          }
          // id:Vector<InputMessage>, in channels.getMessages after channel:InputChannel
          if (message.name == "messages.getMessages" ||
              (message.name == "channels.getMessages" && static_cast<uint32>(parser.fetch_int()) == 0xf35aec28)) {
            if (message.name == "channels.getMessages") {
              message.long_args.push_back(parser.fetch_long());
              parser.fetch_long();
            }
            parser.fetch_int();
            auto n = parser.fetch_int();
            for (int i = 0; i < n && !parser.get_error(); i++) {
              if (static_cast<uint32>(parser.fetch_int()) == 0xa676a322) {  // inputMessageID id:int
                message.int_args.push_back(parser.fetch_int());
              }
            }
          }
          if (message.name == "users.getUsers") {  // id:Vector<InputUser>
            parser.fetch_int();
            auto n = parser.fetch_int();
            for (int i = 0; i < n && !parser.get_error(); i++) {
              if (static_cast<uint32>(parser.fetch_int()) == 0xf21158c6) {  // inputUser user_id:long access_hash:long
                message.long_args.push_back(parser.fetch_long());
                parser.fetch_long();
              }
            }
          }
          if (message.name == "contacts.resolveUsername") {  // flags:# username:string
            parser.fetch_int();
            message.tag = static_cast<td::TlParser &>(parser).fetch_string<string>();
          }
          if (message.name == "messages.getChats") {  // id:Vector<long>
            parser.fetch_int();
            auto n = parser.fetch_int();
            for (int i = 0; i < n && !parser.get_error(); i++) {
              message.long_args.push_back(parser.fetch_long());
            }
          }
          if (message.name == "channels.getChannels") {  // id:Vector<InputChannel>
            parser.fetch_int();
            auto n = parser.fetch_int();
            for (int i = 0; i < n && !parser.get_error(); i++) {
              if (static_cast<uint32>(parser.fetch_int()) == 0xf35aec28) {  // inputChannel channel_id access_hash
                message.long_args.push_back(parser.fetch_long());
                parser.fetch_long();
              }
            }
          }
          if (message.name == "channels.getParticipants" &&  // channel:InputChannel ...
              static_cast<uint32>(parser.fetch_int()) == 0xf35aec28) {
            message.long_args.push_back(parser.fetch_long());
            parser.fetch_long();
          }
          if (message.name == "channels.getParticipant" &&  // channel:InputChannel participant:InputPeer
              static_cast<uint32>(parser.fetch_int()) == 0xf35aec28) {
            message.long_args.push_back(parser.fetch_long());
            parser.fetch_long();
            if (static_cast<uint32>(parser.fetch_int()) == 0xdde8a54c) {  // inputPeerUser user_id access_hash
              message.long_args.push_back(parser.fetch_long());
            }
          }
          if (message.name == "auth.dropTempAuthKeys") {
            parser.fetch_int();
            auto n = parser.fetch_int();
            for (int i = 0; i < n && !parser.get_error(); i++) {
              message.long_args.push_back(parser.fetch_long());
            }
          }
          // flags:# force:flags.0?true channel:InputChannel filter:ChannelMessagesFilter pts:int limit:int
          if (message.name == "updates.getChannelDifference") {
            parser.fetch_int();
            if (static_cast<uint32>(parser.fetch_int()) == 0xf35aec28) {  // inputChannel channel_id access_hash
              message.long_args.push_back(parser.fetch_long());
              parser.fetch_long();
              if (static_cast<uint32>(parser.fetch_int()) == 0x94d42ee7) {  // channelMessagesFilterEmpty
                message.int_args = {parser.fetch_int()};
              }
            }
          }
          if (message.name == "updates.getDifference") {  // flags:# pts:int pts_limit:flags.1?int
            auto flags = parser.fetch_int();               // pts_total_limit:flags.0?int date:int qts:int
            auto pts = parser.fetch_int();
            if (flags & 2) {
              parser.fetch_int();
              message.tag = "pts_limit";
            }
            if (flags & 1) {
              parser.fetch_int();
            }
            auto date = parser.fetch_int();
            auto qts = parser.fetch_int();
            message.int_args = {pts, date, qts};
          }
          return;
      }
      if (parser.get_error()) {
        message.parse_error = true;
        return;
      }
    }
  }
};

// ---------------------------------------------------------------- fake database
constexpr int32 BINLOG_PMC_MAGIC = 0x4327;  // LogEvent::HandlerType::BinlogPmcMagic
constexpr int32 CONFIG_PMC_MAGIC = 0x1f18;  // LogEvent::HandlerType::ConfigPmcMagic

// the permanent keys of the fake bot; another bot (bot > 0) has other keys
inline uint64 main_key_id(int dc_id, int bot = 0) {
  return static_cast<uint64>(0x1234567890 + dc_id + 0x100 * bot);
}
inline string main_key(int dc_id, int bot = 0) {
  return string(256, static_cast<char>('a' + dc_id + 8 * bot));
}

struct TmpKey {
  string session_name;  // name of the SessionProxy, e.g. "SessionProxy:2:main#0"
  uint64 id;
  string key;
  double expires_in = 80000;
};

inline void with_pmc(
    const string &dir,
    const std::function<void(td::BinlogKeyValue<td::Binlog> &pmc, td::BinlogKeyValue<td::Binlog> &config)> &f) {
  auto binlog = std::make_shared<td::Binlog>();
  td::BinlogKeyValue<td::Binlog> pmc;
  td::BinlogKeyValue<td::Binlog> config;
  pmc.external_init_begin(BINLOG_PMC_MAGIC);
  config.external_init_begin(CONFIG_PMC_MAGIC);
  binlog
      ->init(
          dir + "/td.binlog",
          [&](const td::BinlogEvent &event) {
            if (event.type_ == BINLOG_PMC_MAGIC) {
              pmc.external_init_handle(event);
            } else if (event.type_ == CONFIG_PMC_MAGIC) {
              config.external_init_handle(event);
            }
          },
          td::DbKey::raw_key("cucumber"))
      .ensure();
  pmc.external_init_finish(binlog);
  config.external_init_finish(binlog);
  f(pmc, config);
  binlog->close().ensure();
}

// what log_event_store(proxy) stores, without a Global: the version and the proxy
struct StoredProxy {
  td::Proxy proxy;
  template <class StorerT>
  void store(StorerT &storer) const {
    td::store(static_cast<int32>(td::Version::Next) - 1, storer);
    td::store(proxy, storer);
  }
};

inline string serialize_proxy(int port) {
  return td::serialize(StoredProxy{td::Proxy::socks5("127.0.0.1", port, "", "")});
}

inline void create_fake_db(const string &dir, int session_count, const vector<TmpKey> &tmp_keys, int proxy_port,
                           int bot = 0) {
  td::rmrf(dir).ignore();
  td::mkpath(dir + "/").ensure();
  with_pmc(dir, [&](auto &pmc, auto &config) {
    pmc.set("auth", "ok");
    pmc.set("auth_is_bot", "true");
    pmc.set("my_id", td::to_string(123456 + bot));
    pmc.set("main_dc_id", "2");
    for (int dc_id = 1; dc_id <= 5; dc_id++) {
      td::mtproto::AuthKey auth_key(main_key_id(dc_id, bot), main_key(dc_id, bot));
      auth_key.set_auth_flag(true);
      pmc.set("auth" + td::to_string(dc_id), td::serialize(auth_key));
      // valid server salts, so that queries are sent without waiting for get_future_salts
      auto unix_time = td::Clocks::system();
      vector<td::mtproto::ServerSalt> salts{{0x5a17 + dc_id, unix_time - 100, unix_time + 7200},
                                            {0x5a18 + dc_id, unix_time + 7000, unix_time + 14000}};
      pmc.set("salt" + td::to_string(dc_id), td::serialize(salts));
    }
    for (auto &tmp_key : tmp_keys) {
      td::mtproto::AuthKey auth_key(tmp_key.id, string(tmp_key.key));
      auth_key.set_auth_flag(true);  // bound to the permanent key
      auth_key.set_created_at(td::Time::now() - 100);
      auth_key.set_expires_at(td::Time::now() + tmp_key.expires_in);
      pmc.set("tmp_auth" + tmp_key.session_name, td::serialize(auth_key));
    }
    // all connections go through the fake DC from the start
    pmc.set("proxy", serialize_proxy(proxy_port));  // the proxy with identifier 1
    pmc.set("proxy_max_id", "2");
    pmc.set("proxy_active_id", "1");
    if (session_count > 0) {
      config.set("session_count", "I" + td::to_string(session_count));
    }
  });
}

inline string read_pmc(const string &dir, const string &key) {
  string result;
  with_pmc(dir, [&](auto &pmc, auto &config) { result = pmc.get(key); });
  return result;
}

}  // namespace fake_dc

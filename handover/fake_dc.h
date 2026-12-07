// Fake DC and fake bot database for offline tests of TDLib networking: a local SOCKS5 proxy, which decodes the
// obfuscated transport and decrypts the MTProto messages of a TDLib instance whose database holds known fake keys.
// It answers only when a test asks it to: send_result() and send_push() encrypt a server message with the key of the
// connection. Shared by wire_test.cpp and the dry-run mode of the live harness.
#pragma once

#include "td/telegram/net/Proxy.h"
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
  vector<int64> long_args;  // except_auth_keys of auth.dropTempAuthKeys
  vector<int32> int_args;   // pts, date and qts of updates.getDifference
  uint64 msg_id = 0;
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
inline string tl_update_short(const string &update, int32 date) {
  return Tl().i32(0x78d4dec1).raw(update).i32(static_cast<uint32>(date)).s;
}
inline string tl_updates(const vector<string> &updates, int32 date) {
  return Tl().i32(0x74ae4240).vec(updates).vec({}).vec({}).i32(static_cast<uint32>(date)).i32(0).s;
}
inline string tl_updates_too_long() {
  return Tl().i32(0xe317af7e).s;
}
inline string tl_difference_empty(int32 date, int32 seq) {
  return Tl().i32(0x5d75a138).i32(static_cast<uint32>(date)).i32(static_cast<uint32>(seq)).s;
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

 private:
  std::map<uint64, std::pair<string, string>> keys_;
  int listen_fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<int> connection_count_{0};
  std::thread accept_thread_;
  vector<std::thread> threads_;
  std::mutex mutex_;
  vector<WireMessage> messages_;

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
  };
  std::mutex connections_mutex_;
  std::map<int, std::shared_ptr<Connection>> connections_;
  std::atomic<uint32> server_msg_counter_{0};

  std::shared_ptr<Connection> get_connection(int id) {
    std::lock_guard<std::mutex> guard(connections_mutex_);
    auto it = connections_.find(id);
    return it == connections_.end() ? nullptr : it->second;
  }

  bool send_message(int id, const string &body, bool is_response) {
    auto connection = get_connection(id);
    if (connection == nullptr) {
      return false;
    }
    std::lock_guard<std::mutex> guard(connection->write_mutex);
    if (!connection->has_session) {
      return false;
    }
    // MTProto 2.0, server to client: x = 8; msg_id is odd: 1 mod 4 for responses, 3 mod 4 for other messages
    auto msg_id = (static_cast<uint64>(td::Clocks::system()) << 32) |
                  (static_cast<uint64>(++server_msg_counter_) << 2) | (is_response ? 1 : 3);
    connection->seq_no += 2;
    string plain = Tl().i64(connection->salt).i64(connection->session_id).i64(msg_id).i32(connection->seq_no - 1)
                       .i32(static_cast<uint32>(body.size())).raw(body).s;
    plain.append(12 + (16 - (plain.size() + 12) % 16) % 16, '\x5a');
    string to_hash = connection->key.substr(88 + 8, 32) + plain;
    string hash(32, '\0');
    td::sha256(to_hash, hash);
    td::UInt128 msg_key;
    std::memcpy(msg_key.raw, hash.data() + 8, 16);
    td::UInt256 aes_key;
    td::UInt256 aes_iv;
    td::mtproto::KDF2(connection->key, msg_key, 8, &aes_key, &aes_iv);
    string encrypted(plain.size(), '\0');
    td::aes_ige_encrypt(as_slice(aes_key), as_mutable_slice(aes_iv), plain, encrypted);
    string frame = Tl().i32(static_cast<uint32>(24 + encrypted.size())).i64(connection->key_id).s;
    frame.append(reinterpret_cast<const char *>(msg_key.raw), 16);
    frame += encrypted;
    connection->output.encrypt(frame, frame);
    return write_all(connection->fd, frame.data(), frame.size());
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
      threads_.emplace_back([this, fd, id] {
        serve(fd, id);
        auto connection = get_connection(id);
        if (connection != nullptr) {
          std::lock_guard<std::mutex> guard(connection->write_mutex);
          connection->has_session = false;
        }
        close(fd);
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
      if (r <= 0) {
        return false;
      }
      done += static_cast<size_t>(r);
    }
    return true;
  }

  bool write_all(int fd, const char *buf, size_t size) {
    return ::write(fd, buf, size) == static_cast<ssize_t>(size);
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
    {
      auto connection = std::make_shared<Connection>();
      connection->fd = fd;
      string reversed(header, 64);
      std::reverse(reversed.begin(), reversed.end());
      connection->output.init(td::Slice(reversed).substr(8, 32), td::Slice(reversed).substr(40, 16));
      std::lock_guard<std::mutex> guard(connections_mutex_);
      connections_[id] = std::move(connection);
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
      if (!read_exact(fd, &packet[0], size)) {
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
        add(std::move(base));
      }
      return;
    }
    auto it = keys_.find(base.key_id);
    if (it == keys_.end() || packet.size() < 24 + 32) {
      base.key = "unknown";
      add(std::move(base));
      return;
    }
    base.key = it->second.first;
    // MTProto 2.0, client to server: x = 0; the padding of the transport is cut by the 16-byte alignment
    size_t encrypted_size = (packet.size() - 24) / 16 * 16;
    auto msg_key = td::as<td::UInt128>(packet.begin() + 8);
    td::UInt256 aes_key;
    td::UInt256 aes_iv;
    td::mtproto::KDF2(it->second.second, msg_key, 0, &aes_key, &aes_iv);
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
    if (connection_state != nullptr) {
      std::lock_guard<std::mutex> guard(connection_state->write_mutex);
      connection_state->key_id = base.key_id;
      connection_state->key = it->second.second;
      connection_state->salt = td::as<uint64>(plain.data());
      connection_state->session_id = td::as<uint64>(plain.data() + 8);
      connection_state->has_session = true;
    }
    process_body(td::Slice(plain).substr(32, length), base, td::as<uint64>(plain.data() + 16));
  }

  void process_body(td::Slice body, const WireMessage &base, uint64 msg_id) {
    if (body.size() < 4) {
      return;
    }
    auto id = td::as<uint32>(body.begin());
    if (id == 0x73f1f8dc) {  // msg_container messages:vector<%Message>
      auto count = td::as<uint32>(body.begin() + 4);
      size_t pos = 8;
      for (uint32 i = 0; i < count && pos + 16 <= body.size(); i++) {
        auto size = td::as<uint32>(body.begin() + pos + 12);
        process_body(body.substr(pos + 16, size), base, td::as<uint64>(body.begin() + pos));
        pos += 16 + size;
      }
      return;
    }
    WireMessage message = base;
    message.msg_id = msg_id;
    if (id != 0x3072cfa1 && mtproto_ids.count(id) != 0) {  // service message: ack, ping, msgs_state_req, ...
      message.name = tl_name(id);
      return add(std::move(message));
    }
    message.is_query = true;
    parse_query(td::BufferSlice(body), message);
    add(std::move(message));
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
          if (message.name == "auth.dropTempAuthKeys") {
            parser.fetch_int();
            auto n = parser.fetch_int();
            for (int i = 0; i < n && !parser.get_error(); i++) {
              message.long_args.push_back(parser.fetch_long());
            }
          }
          if (message.name == "updates.getDifference") {  // flags:# pts:int pts_limit:flags.1?int
            auto flags = parser.fetch_int();               // pts_total_limit:flags.0?int date:int qts:int
            auto pts = parser.fetch_int();
            if (flags & 2) {
              parser.fetch_int();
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

inline uint64 main_key_id(int dc_id) {
  return static_cast<uint64>(0x1234567890 + dc_id);
}
inline string main_key(int dc_id) {
  return string(256, static_cast<char>('a' + dc_id));
}

struct TmpKey {
  string session_name;  // name of the SessionProxy, e.g. "SessionProxy:2:main#0"
  uint64 id;
  string key;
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

inline void create_fake_db(const string &dir, int session_count, const vector<TmpKey> &tmp_keys, int proxy_port) {
  td::rmrf(dir).ignore();
  td::mkpath(dir + "/").ensure();
  with_pmc(dir, [&](auto &pmc, auto &config) {
    pmc.set("auth", "ok");
    pmc.set("auth_is_bot", "true");
    pmc.set("my_id", "123456");
    pmc.set("main_dc_id", "2");
    for (int dc_id = 1; dc_id <= 5; dc_id++) {
      td::mtproto::AuthKey auth_key(main_key_id(dc_id), main_key(dc_id));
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
      auth_key.set_expires_at(td::Time::now() + 80000);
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

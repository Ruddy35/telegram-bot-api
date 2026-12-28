//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//

// Test-only tool for test/restart/world.py: the MTProto part of its fake Telegram server for one bot, made of
// handover/fake_dc.h: connections, the key exchange, sessions, acknowledgements, outboxes and salts. What the server
// answers and pushes, and which keys live, is decided by world.py, which gets and gives serialized TL objects. The tool
// writes the database of the bot, authorized with the fake keys and with the fake DC as its proxy, into the directory of
// the bot in the working directory of a server, which isn't started yet. Must never be used with real bot databases.
//
// Usage: restart-test-world-dc <directory of the bot> <bot user identifier> <number of the bot from 0> <telegram_api.tl>
//                              <mtproto_api.tl> <number of main sessions> <file> <seconds>[,<seconds>...]
//
// <file> has the RSA key of the fake server, common for all bots of a server; it is created with <file>.pub, the public
// key, if it doesn't exist. The last argument has the time, after which the saved temporary key of each main session of
// the bot expires.
//
// Writes "key <key> <seconds>" for every saved temporary key, "port <port>" and then a line for each event:
//   created <key> <seconds>            the bot created a temporary key, which expires after the time
//   q <key> <session> <msg_id> <0|1> <hex>
//                                      a query without its wrappers; 1: it was sent with invokeWithoutUpdates
// Commands, one per line:
//   a <key> <session> <msg_id> <hex>   the answer to a query
//   lost-answer <the same>             the same, but the connection closes before, so that the server sends the answer on the
//                                      next connection of the session
//   p <number> <key> <hex>             a pushed update, sent to the session of the key, which Telegram chooses (FakeDc::
//                                      update_session); answered with "p <number> <session>", 0: the key has no session
//   p-old <number> <key> <hex>         the same, but the acknowledgements are lost (FakeDc::lose_acks)
//   p-never <number> <key> <hex>       the same, but it isn't sent until the next connection of the session
//   newer <key> <count>                as many newer updates to the session of the key, which change nothing, so that the
//                                      session doesn't remember the former ones
//   check-acks                         the next copies of the updates of p-old, whose acknowledgements came, are
//                                      acknowledged as usual; answered with "old <the number of the others>"
//   state <number>                     "state <number> <1|0>": whether the client acknowledged the update
//   close <key>                        closes the connection of the session of the key
//   lose <key>                         the same, when the client sends the next packet, which is lost
//   forget <key>                       the server forgets the session with its answers: "forgotten <key> <count of answers>"
//                                      or, if an update waits for its acknowledgement there, "kept <key>"
//   drop <key>                         the server drops the key
//   exchanges                          "exchanges <count>": the key exchanges, which are going on
//   events                             "events <kind>=<count> ..." since the last command (FakeDc::session_events), with the
//                                      error code for bad_msg
//   quit

#include "handover/fake_dc.h"

#include "td/mtproto/RSA.h"

#include "td/utils/algorithm.h"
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
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

std::mutex output_mutex;

void say(const std::string &line) {
  std::lock_guard<std::mutex> guard(output_mutex);
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

struct ServerRsaKey {
  td::BigNum n;
  td::BigNum d;
  std::string public_pem;
};

td::BigNum to_big_num(const BIGNUM *x) {
  std::string binary(static_cast<size_t>(BN_num_bytes(x)), '\0');
  BN_bn2bin(x, reinterpret_cast<unsigned char *>(&binary[0]));
  return td::BigNum::from_binary(binary);
}

std::string to_pem(EVP_PKEY *key, bool is_private) {
  BIO *bio = BIO_new(BIO_s_mem());
  CHECK((is_private ? PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr)
                    : PEM_write_bio_PUBKEY(bio, key)) == 1);
  char *data = nullptr;
  auto size = BIO_get_mem_data(bio, &data);
  std::string result(data, static_cast<size_t>(size));
  BIO_free(bio);
  return result;
}

ServerRsaKey load_rsa_key(const std::string &path) {
  EVP_PKEY *key = nullptr;
  auto r_pem = td::read_file_str(path);
  if (r_pem.is_ok()) {
    auto pem = r_pem.move_as_ok();
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
  } else {
    key = EVP_RSA_gen(2048);
    td::write_file(path, to_pem(key, true)).ensure();
    td::write_file(path + ".pub", to_pem(key, false)).ensure();
  }
  CHECK(key != nullptr);
  BIGNUM *n = nullptr;
  BIGNUM *d = nullptr;
  CHECK(EVP_PKEY_get_bn_param(key, "n", &n) == 1 && EVP_PKEY_get_bn_param(key, "d", &d) == 1);
  ServerRsaKey result;
  result.n = to_big_num(n);
  result.d = to_big_num(d);
  result.public_pem = to_pem(key, false);
  BN_free(n);
  BN_clear_free(d);
  EVP_PKEY_free(key);
  return result;
}

// an update pushed by world.py
struct Push {
  td::uint64 key_id = 0;
  td::uint64 msg_id = 0;
};

}  // namespace

int main(int argc, char **argv) {
  if (argc != 9) {
    std::fprintf(stderr, "See the comment at the top of test/restart/world_dc.cpp\n");
    return 2;
  }
  SET_VERBOSITY_LEVEL(VERBOSITY_NAME(ERROR));
  std::string bot_directory = argv[1];
  auto bot = std::atoi(argv[3]);
  fake_dc::load_tl_names(argv[4], false);
  fake_dc::load_tl_names(argv[5], true);
  auto session_count = std::atoi(argv[6]);
  auto rsa = load_rsa_key(argv[7]);
  std::vector<double> lifetimes;
  {
    std::istringstream in(argv[8]);
    std::string lifetime;
    while (std::getline(in, lifetime, ',')) {
      lifetimes.push_back(std::atof(lifetime.c_str()));
    }
  }
  CHECK(static_cast<int>(lifetimes.size()) == session_count);

  std::map<td::uint64, std::pair<std::string, std::string>> keys;
  for (int dc_id = 1; dc_id <= 5; dc_id++) {
    keys[fake_dc::main_key_id(dc_id, bot)] = {"main", fake_dc::main_key(dc_id, bot)};
  }
  std::vector<fake_dc::TmpKey> tmp_keys;
  for (int i = 0; i < session_count; i++) {
    tmp_keys.push_back({"SessionProxy:2:main#" + td::to_string(i), 0x7000000001 + static_cast<td::uint64>(1000 * bot + i),
                        std::string(256, static_cast<char>('A' + 60 * bot + i)), lifetimes[static_cast<size_t>(i)]});
    keys[tmp_keys.back().id] = {"temp", tmp_keys.back().key};
    say("key " + td::to_string(tmp_keys.back().id) + " " + td::to_string(tmp_keys.back().expires_in));
  }

  fake_dc::FakeDc dc(std::move(keys));
  dc.set_auto_service(true);
  dc.set_session_layer(true);
  dc.set_salt_rotation(true);
  auto fingerprint = td::mtproto::RSA::from_pem_public_key(rsa.public_pem).move_as_ok().get_fingerprint();
  dc.set_rsa_key(std::move(rsa.n), std::move(rsa.d), fingerprint);
  std::mutex created_mutex;
  size_t created_count = 0;
  dc.set_query_handler([&](fake_dc::FakeDc &fake_dc, const fake_dc::WireMessage &m) {
    if ((m.key != "temp" && m.key != "main") || !m.is_query) {
      return;
    }
    {
      std::lock_guard<std::mutex> guard(created_mutex);
      auto created = fake_dc.created_keys();
      for (; created_count < created.size(); created_count++) {
        auto &key = created[created_count];
        say("created " + td::to_string(key.id) + " " + td::to_string(key.is_temp ? key.expires_in : 0));
      }
    }
    say("q " + td::to_string(m.key_id) + " " + td::to_string(m.session_id) + " " + td::to_string(m.msg_id) +
        (m.wrap_count > 0 ? " 1 " : " 0 ") + td::hex_encode(m.raw));
  });
  auto port = dc.start();
  fake_dc::create_fake_db(bot_directory, session_count, tmp_keys, port, bot);
  fake_dc::with_pmc(bot_directory, [&](auto &pmc, auto &config) { pmc.set("my_id", argv[2]); });
  say("port " + td::to_string(port));

  std::map<td::int64, Push> pushes;
  std::vector<td::uint64> old_msg_ids;
  size_t event_count = 0;
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream in(line);
    std::string command;
    in >> command;
    if (command == "quit") {
      break;
    }
    td::uint64 key_id = 0;
    td::uint64 session_id = 0;
    std::string hex;
    if (command == "a" || command == "lost-answer") {
      td::uint64 msg_id = 0;
      in >> key_id >> session_id >> msg_id >> hex;
      if (command == "lost-answer") {
        dc.close_connection(key_id, session_id);
      }
      dc.send_result_to_session(session_id, msg_id, td::hex_decode(hex).move_as_ok(), key_id);
    } else if (command == "p" || command == "p-old" || command == "p-never") {
      td::int64 number = 0;
      in >> number >> key_id >> hex;
      auto body = td::hex_decode(hex).move_as_ok();
      session_id = dc.update_session(key_id);
      Push push;
      push.key_id = key_id;
      if (session_id != 0) {
        push.msg_id = command == "p-never" ? dc.queue_to_session(key_id, session_id, body)
                                           : dc.push_to_session(key_id, session_id, body, command == "p-old");
      }
      if (command == "p-old" && push.msg_id != 0) {
        old_msg_ids.push_back(push.msg_id);
      }
      pushes[number] = push;
      say("p " + td::to_string(number) + " " + td::to_string(push.msg_id == 0 ? 0 : session_id));
    } else if (command == "newer") {
      int count = 0;
      in >> key_id >> count;
      dc.send_newer_updates(key_id, dc.update_session(key_id), count,
                            fake_dc::tl_updates({}, static_cast<td::int32>(fake_dc::now())));
    } else if (command == "check-acks") {
      td::remove_if(old_msg_ids, [&](td::uint64 msg_id) {
        if (!dc.is_acked(msg_id)) {
          return false;
        }
        dc.find_acks(msg_id);
        return true;
      });
      say("old " + td::to_string(old_msg_ids.size()));
    } else if (command == "state") {
      td::int64 number = 0;
      in >> number;
      say("state " + td::to_string(number) + (dc.is_acked(pushes[number].msg_id) ? " 1" : " 0"));
    } else if (command == "close" || command == "lose") {
      in >> key_id;
      session_id = dc.update_session(key_id);
      if (command == "close") {
        dc.close_connection(key_id, session_id);
      } else {
        dc.lose_next_packet(key_id, session_id);
      }
    } else if (command == "forget") {
      in >> key_id;
      session_id = dc.update_session(key_id);
      size_t answer_count = 0;
      bool has_update = false;
      for (auto &info : dc.sessions()) {
        if (info.key_id == key_id && info.session_id == session_id) {
          for (auto msg_id : info.unacked) {
            (msg_id % 4 == 1 ? answer_count += 1 : has_update = true);
          }
        }
      }
      if (session_id == 0 || has_update) {
        say("kept " + td::to_string(key_id));
      } else {
        dc.close_connection(key_id, session_id);
        dc.forget_session(key_id, session_id);
        say("forgotten " + td::to_string(key_id) + " " + td::to_string(answer_count));
      }
    } else if (command == "drop") {
      in >> key_id;
      dc.forget_key(key_id);
    } else if (command == "exchanges") {
      say("exchanges " + td::to_string(dc.running_exchange_count(10)));
    } else if (command == "events") {
      auto events = dc.session_events();
      std::map<std::string, int> counts;
      for (; event_count < events.size(); event_count++) {
        auto &event = events[event_count];
        counts[event.kind == "bad_msg" ? "bad_msg_" + td::to_string(event.value) : event.kind]++;
      }
      std::string result = "events";
      for (auto &it : counts) {
        result += " " + it.first + "=" + td::to_string(it.second);
      }
      say(result);
    } else {
      say("unknown command " + command);
    }
  }
  std::_Exit(0);  // the threads of the connections still run
}

// The scenarios C14-C17: what makes a continued session be given up (td-patch 0008, Session::on_message_refused), with
// the real TDLib against the fake DC (included by continuation_test.cpp).
//
// A session, which a hot handover continued, is given up only after 3 refusals of its messages (bad_msg_notification,
// after which TDLib closes the connection) without an answer to a query of the new Session between them. The release
// v10.3.8 gave it up after 3 closed connections within 60 seconds, whatever came between them, and what the server kept
// for it or sent to it later was lost.
//
// C14, a healthy session: 3, 5 and 10 closed connections with updates and answers between them and the delays of TDLib
//   before the next ones, and 3 more in the old instance during the next handover: the sessions stay, and every update
//   reaches the bot once.
// C15, a bad network right after the handover: connections of all sessions at once, on which nothing is received.
// C16, a strict server, which ignores every message of the session from its continuation on, with the codes 32 and 33,
//   alone or with a pong and an update between the refusals, or after the first answer: given up after 3 refusals, the
//   other sessions stay, and the new session works; bad_msg_notification 16 and 20, after which TDLib sends the message
//   again on the same connection, aren't refusals.
// C17, every sequence of the events of a session up to a length (--closed-length=<n>, 4 by default): a - an answer to a
//   query of this Session (true and an error by turns), o - an answer to a query of the closed Session, u - an update,
//   p - a pong, c - the server closes the connection, b - it refuses a message. After every event a reference of three
//   lines says, whether the session is given up. The sequences run one after another in the three sessions of the bot,
//   separated by an answer; a given up session gets the next one after the next handover, which continues its
//   replacement.

namespace {

class ContinuedBot {
 public:
  Driver &driver;
  Bot bot;
  FakeDc &dc;
  // identifier of an update -> how many times every instance delivered it: a push of the overlap of two instances comes
  // from both, and the server sends it to the bot once
  std::map<int64, std::map<int, int>> delivered;
  vector<int64> pushed;
  size_t handover_count = 0;
  double continued_at = 0;
  string failure;

  ContinuedBot(Driver &driver, Context &context, const string &name)
      : driver(driver), bot(driver, context, name), dc(*bot.dc), base_dir_(bot.dir) {
    driver.on_update = [this](int client, const td_api::Object &object) {
      if (object.get_id() == td_api::updateNewCallbackQuery::ID) {
        delivered[static_cast<const td_api::updateNewCallbackQuery &>(object).id_][client]++;
      } else if (object.get_id() == td_api::updateNewMessage::ID) {
        delivered[static_cast<const td_api::updateNewMessage &>(object).message_->id_ >> 20][client]++;
      }
    };
    // the queries of the test wait for the event "a"
    bot.server->extra = [this](FakeDc &, const WireMessage &m) {
      if (m.name != "bots.setBotCommands") {
        if (holds_other_queries_) {
          other_queries_.push_back(m);
        }
        return holds_other_queries_;
      }
      pending_[m.session_id].push_back(m.msg_id);
      return true;
    };
  }
  ContinuedBot(const ContinuedBot &) = delete;
  ContinuedBot &operator=(const ContinuedBot &) = delete;
  ~ContinuedBot() {
    bot.close_all();
    driver.on_update = nullptr;
  }

  bool check(bool ok, const string &text) {
    if (!ok && failure.empty()) {
      failure = text;
      std::printf("  failure: %s\n", text.c_str());
      std::fflush(stdout);
    }
    return ok;
  }
  int client() const {
    return bot.a->client;
  }
  uint64 session_id(int i) const {
    return bot.S[i];
  }

  // the first instance of the bot, and the second one, which continues its sessions
  bool start(const std::function<void()> &before_growth = nullptr) {
    return check(bot.start_a(), "the first instance didn't start") &&
           hand_over(nullptr, before_growth);
  }

  // TDLib makes queries of its own, for example auth.dropTempAuthKeys every 5 seconds, and an answer to one of them
  // shows that the server accepts the session as well, so they wait during the sequences of C17
  void hold_other_queries(bool is_held) {
    if (is_held) {
      check(driver.wait([&] { return bot.runs_no_get_difference(*bot.a); }, 15), "a getDifference didn't end");
    }
    vector<WireMessage> queries;
    {
      std::lock_guard<std::mutex> guard(bot.server->mutex);
      holds_other_queries_ = is_held;
      if (!is_held) {
        queries.swap(other_queries_);
      }
    }
    for (auto &m : queries) {
      bot.server->handle(dc, m, false);
    }
  }

  // a hot handover to the next instance, which continues all three main sessions; in_overlap: while both instances run
  // and the old one has S_1 and S_2 yet; before_growth: after the old one handed S_1 and S_2 over
  bool hand_over(const std::function<void()> &in_overlap = nullptr,
                 const std::function<void()> &before_growth = nullptr) {
    bot.dir = base_dir_ + "-" + td::to_string(++handover_count);
    auto from = log_size();
    hold_other_queries(false);
    bool ok = answer_all() && bot.relay_on() && bot.cut();
    bot.start_b_async(bot.b, bot.dir + "-b");
    ok = ok && driver.wait([&] { return bot.is_ready(bot.b) && bot.subscribed(bot.b); }, 15) &&
         is_ok(driver.call(bot.b->client, set_option({"xsuccessor_authorized", 'b'})));
    if (in_overlap) {
      in_overlap();
    }
    ok = ok && bot.close_a();
    for (int i = 0; i < 3; i++) {
      old_message_id_[i] = bot.server->session(bot.K[i], bot.S[i]).last_msg_id;
    }
    if (before_growth) {
      before_growth();
    }
    bot.grow(*bot.b);
    bot.a = std::move(bot.b);
    ok = ok && driver.wait(
                   [&] {
                     for (int i = 0; i < 3; i++) {
                       if (lines_since(from, client(), {"Continue session_id " + str(bot.S[i]) + " "}).empty()) {
                         return false;
                       }
                     }
                     return true;
                   },
                   15);
    continued_at = now();
    return check(ok, "the handover #" + td::to_string(handover_count) + " didn't continue the three sessions");
  }

  // ------------------------------------------------------------- the events of the session S_i
  void push(int i, bool is_message = false) {
    auto id = next_id_++;
    pushed.push_back(id);
    check(dc.push_to_session(bot.K[i], bot.S[i],
                             is_message ? bot.server->new_message(static_cast<int32>(id), false)
                                        : bot.server->callback_query(id)) != 0,
          "an update wasn't pushed");
  }
  // whether every pushed update was delivered
  bool all_delivered() const {
    return delivered.size() == pushed.size();
  }
  // a query of the bot, which waits for its answer in the session
  bool add_query(int i) {
    return driver.wait(
        [&] {
          if (pending_count(i) != 0) {
            return true;
          }
          send_query();  // the previous ones arrived in other sessions
          return false;
        },
        15);
  }
  bool answer(int i) {
    if (!check(add_query(i), "no query came in the session #" + td::to_string(i))) {
      return false;
    }
    uint64 msg_id = 0;
    {
      std::lock_guard<std::mutex> guard(bot.server->mutex);
      auto &pending = pending_[bot.S[i]];
      msg_id = pending.front();
      pending.erase(pending.begin());
    }
    // every second answer is an error: it shows as well that the server accepted the query
    auto result = (++answers_ & 1) != 0 ? tl_bool_true() : tl_rpc_error(400, "FAKE_DC_ERROR");
    return dc.send_result_to_session(bot.S[i], msg_id, result, bot.K[i]);
  }
  // whether the instances handled all answers
  bool all_answered() {
    for (auto it = requests_.begin(); it != requests_.end();) {
      if (driver.has_response(*it)) {
        received_answers_++;
        it = requests_.erase(it);
      } else {
        ++it;
      }
    }
    return received_answers_ >= answers_;
  }
  // answers the queries, which still wait: the session #0 is released, when it has none
  bool answer_all() {
    return driver.wait(
        [&] {
          std::map<uint64, vector<uint64>> pending;
          {
            std::lock_guard<std::mutex> guard(bot.server->mutex);
            pending.swap(pending_);
          }
          for (int i = 0; i < 3; i++) {
            for (auto msg_id : pending[bot.S[i]]) {
              dc.send_result_to_session(bot.S[i], msg_id, tl_bool_true(), bot.K[i]);
            }
          }
          all_answered();
          answers_ = received_answers_;
          return requests_.empty();
        },
        15);
  }
  // the connection, which carries the session, or 0
  int connection(int i) {
    auto info = bot.server->session(bot.K[i], bot.S[i]);
    return info.is_live ? info.connection : 0;
  }
  bool all_live() {
    return connection(0) != 0 && connection(1) != 0 && connection(2) != 0;
  }
  // the lines of the running instance about the closed connections of the session since the index of the log
  size_t closed_count(size_t from, int i) {
    // [Error : 0 : Connection closed] or [PosixError : Broken pipe : 32 : ...], whose code is equal to that of the
    // refusal "msg_seqno too low", so a refusal can't be told by the code of the error
    auto name = "Session:2:main#" + td::to_string(i) + "]";
    return lines_since(from, client(), {name, "pending requests was closed: ["}).size();
  }
  // whether the session was given up in the last play()
  bool is_given_up(int i) const {
    return !lines_since(play_start_, 0, {"Give up continued session_id " + str(bot.S[i]) + " "}).empty();
  }

  // plays one event in each session (space: none) and waits for its fact; TDLib opens the next connection without a
  // delay, because the network type is set again
  bool play(const string &events) {
    auto from = log_size();
    play_start_ = from;
    bool is_closed = false;
    int old_connection[3];
    for (int i = 0; i < 3; i++) {
      old_connection[i] = connection(i);
      auto K = bot.K[i];
      auto S = bot.S[i];
      bool ok = true;
      switch (events[i]) {
        case 'a':
          ok = answer(i);
          break;
        case 'o':
          ok = dc.send_result_to_session(S, old_message_id_[i], tl_bool_true(), K);
          break;
        case 'u':
          push(i);
          break;
        case 'p':
          ok = dc.send_pong(K, S);
          break;
        case 'c':
          is_closed = true;
          ok = dc.close_connection(K, S);
          break;
        case 'b':
          is_closed = true;
          ok = dc.refuse_last_message(K, S, 32 + (refusal_count_++ & 1));
          break;
        default:
          break;
      }
      check(ok, string("the event ") + events[i] + " wasn't sent");
    }
    bool ok = driver.wait(
        [&] {
          for (int i = 0; i < 3; i++) {
            if ((events[i] == 'c' || events[i] == 'b') && closed_count(from, i) == 0) {
              return false;
            }
          }
          return all_answered() && all_delivered();
        },
        15);
    if (ok && is_closed) {
      set_network(driver, *bot.a, true);
      ok = driver.wait(
          [&] {
            for (int i = 0; i < 3; i++) {
              auto id = connection(i);
              if ((id == 0 || id == old_connection[i]) && !is_given_up(i)) {
                return false;
              }
            }
            return true;
          },
          15);
    }
    if (!ok) {
      string state = "the events '" + events + "' had no effect:";
      for (int i = 0; i < 3; i++) {
        state += " [" + td::to_string(closed_count(from, i)) + " closed connections, the connection was " +
                 td::to_string(old_connection[i]) + " and is " + td::to_string(connection(i)) + "]";
      }
      check(false, state + " delivered " + td::to_string(delivered.size()) + " of " + td::to_string(pushed.size()) +
                       ", answered " + td::to_string(received_answers_) + " of " + td::to_string(answers_) +
                       (bot.runs_no_get_difference(*bot.a) ? "" : ", a getDifference runs"));
      if (std::getenv("XTEST_PRINT_LOG") != nullptr) {
        for (auto &life : dc.connection_lives()) {
          if (life.id >= old_connection[0] - 3) {
            std::printf("    connection %d of session_id %llu: opened at %.3f, closed at %.3f\n", life.id,
                        static_cast<unsigned long long>(life.session_id), life.open_time, life.close_time);
          }
        }
        for (auto &line : lines_since(from - std::min<size_t>(from, 1000), client(), {})) {
          std::printf("    %s\n", line.c_str());
        }
      }
    }
    return ok;
  }

  // the session, which replaced the given up one
  bool take_replacement(int i, double since) {
    bool ok = driver.wait(
        [&] {
          auto ids = generated_sessions(bot.K[i], since);
          return ids.size() == 1 && !bot.server->events("new_session", first_of(ids), since).empty();
        },
        15);
    bot.S[i] = first_of(generated_sessions(bot.K[i], since));
    return check(ok && bot.S[i] != 0, "a given up session has no replacement");
  }

  // makes the chosen sessions acknowledge everything, what they received before, which they do with their next query
  bool acknowledge(const bool *is_chosen) {
    std::set<uint64> msg_ids[3];
    for (int i = 0; i < 3; i++) {
      if (is_chosen[i]) {
        for (auto msg_id : bot.server->session(bot.K[i], bot.S[i]).unacked) {
          msg_ids[i].insert(msg_id);
        }
      }
    }
    return check(driver.wait(
                     [&] {
                       for (int i = 0; i < 3; i++) {
                         for (auto msg_id : bot.server->session(bot.K[i], bot.S[i]).unacked) {
                           if (msg_ids[i].count(msg_id) != 0) {
                             send_query();
                             return false;
                           }
                         }
                       }
                       return true;
                     },
                     35),
                 "a new session acknowledged nothing");
  }

  // every update once, and never two live connections of one session
  bool check_updates() {
    driver.wait([&] { return all_delivered(); }, 15);
    size_t lost = 0;
    size_t repeated = 0;
    for (auto id : pushed) {
      lost += delivered.count(id) == 0;
      for (auto &count : delivered[id]) {
        repeated += count.second > 1;
      }
    }
    return check(lost == 0 && repeated == 0, td::to_string(lost) + " updates were lost and " +
                                                 td::to_string(repeated) + " repeated of " +
                                                 td::to_string(pushed.size())) &&
           check(bot.server->events("duplicate").empty(), "a session had two live connections");
  }

 private:
  string base_dir_;
  int64 next_id_ = 1000;
  std::map<uint64, vector<uint64>> pending_;  // under the mutex of the server: session_id -> the queries without answer
  bool holds_other_queries_ = false;          // under the mutex of the server
  vector<WireMessage> other_queries_;         // under the mutex of the server
  vector<uint64> requests_;                   // the requests without a response
  size_t sent_queries_ = 0;
  size_t answers_ = 0;
  size_t received_answers_ = 0;
  uint64 old_message_id_[3] = {0, 0, 0};  // the last message of the closed Session, which the server received
  int refusal_count_ = 0;
  size_t play_start_ = 0;  // the size of the log at the start of the last play()

  // a query of the bot, if the previous ones arrived in some session
  void send_query() {
    if (sent_queries_ <= asked_queries()) {
      vector<td_api::object_ptr<td_api::botCommand>> commands;
      commands.push_back(td_api::make_object<td_api::botCommand>("c" + td::to_string(next_id_++), "command", false));
      requests_.push_back(
          driver.send(client(), td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands))));
      sent_queries_++;
    }
  }
  size_t pending_count(int i) {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    return pending_[bot.S[i]].size();
  }
  // the queries, which arrived or were answered
  size_t asked_queries() {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    return bot.server->answered["bots.setBotCommands"].size();
  }
};

// C14: the connections of a healthy session are closed often
void run_healthy_session(Driver &driver, Context context) {
  std::printf("C14 the connections of the healthy continued sessions are closed 10 times, with updates and answers "
              "between\n");
  ContinuedBot run(driver, context, "c14");
  bool ok = run.start();
  const std::set<uint64> sessions{run.session_id(0), run.session_id(1), run.session_id(2)};
  auto t_continued = run.continued_at;
  // one closed connection of each session, whose number is given, with the usual delays of TDLib before the next one
  auto close_connections = [&](std::initializer_list<int> numbers) {
    for (int i : numbers) {
      run.push(i, i == 1);
      run.check(run.answer(i), "no answer was sent");
    }
    ok = ok && run.check(driver.wait([&] { return run.all_delivered() && run.all_answered(); }, 20),
                         "an update or an answer didn't come");
    std::map<int, int> connections;
    for (int i : numbers) {
      connections[i] = run.connection(i);
      // the server sent the first update, but the client may not have acknowledged it; it queues the second one for the
      // next connection
      run.push(i);
      run.check(run.dc.close_connection(run.bot.K[i], run.bot.S[i]), "no connection was closed");
      run.push(i);
    }
    ok = ok && run.check(driver.wait(
                             [&] {
                               for (int i : numbers) {
                                 auto id = run.connection(i);
                                 if (id == 0 || id == connections[i]) {
                                   return false;
                                 }
                               }
                               return run.all_delivered();
                             },
                             60),
                         "a session has no connection again, or its updates are lost");
  };
  auto given_up = [&] { return log_with("Give up continued", t_continued).size(); };
  auto opened = [&] {
    std::set<uint64> result;
    for (int i = 0; i < 3; i++) {
      auto ids = generated_sessions(run.bot.K[i], t_continued);
      result.insert(ids.begin(), ids.end());
    }
    return result;
  };
  for (int n = 1; ok && n <= 10; n++) {
    close_connections({0, 1, 2});
    if (n == 3 || n == 5 || n == 10) {
      fix(ok && given_up() == 0 && opened().empty(),
          "C14: every main session stays after " + td::to_string(n) + " closed connections in " +
              td::to_string(static_cast<int>(now() - t_continued)) + " seconds after its continuation");
    }
  }
  // the next handover: the connections of the sessions of the old instance, which makes only queries in
  // invokeWithoutUpdates now, are closed 3 times more; the server goes on sending the updates to these sessions
  ok = run.hand_over([&] {
    for (int n = 0; ok && n < 3; n++) {
      for (int i = 1; i <= 2; i++) {
        run.push(i);
      }
      ok = run.check(driver.wait([&] { return run.all_delivered(); }, 20), "an update of the overlap didn't come");
      std::map<int, int> connections;
      for (int i = 1; i <= 2; i++) {
        connections[i] = run.connection(i);
        run.dc.close_connection(run.bot.K[i], run.bot.S[i]);
        run.push(i);
      }
      ok = ok && run.check(driver.wait(
                               [&] {
                                 return run.connection(1) != 0 && run.connection(1) != connections[1] &&
                                        run.connection(2) != 0 && run.connection(2) != connections[2] &&
                                        run.all_delivered();
                               },
                               60),
                           "an update sent to a session of the old instance is lost");
    }
  }) && ok;
  for (int i = 0; ok && i < 3; i++) {
    run.push(i);
  }
  ok = run.check_updates() && ok;
  fix(ok && given_up() == 0 && opened().empty() &&
          sessions == std::set<uint64>{run.session_id(0), run.session_id(1), run.session_id(2)},
      "C14: the next instance continued the same sessions after 3 more closed connections in the overlap, and all " +
          td::to_string(run.pushed.size()) + " updates were delivered once" +
          (run.failure.empty() ? string() : ": " + run.failure));
}

// C15: the network is bad right after the handover
void run_silent_connections(Driver &driver, Context context) {
  const int COUNT = 5;
  std::printf("C15 after the handover the first %d connections of every session are closed, before anything is "
              "received\n",
              COUNT);
  ContinuedBot run(driver, context, "c15");
  bool ok = run.start([&] {
    // the old instance closed; the updates are queued for its sessions; #0 runs in the next instance already
    for (int i = 0; i < 3; i++) {
      run.dc.lose_connections(run.bot.K[i], COUNT);
      run.dc.close_connection(run.bot.K[i], run.bot.S[i]);
      run.push(i);
    }
  });
  auto from_time = run.continued_at;
  auto left = [&] {
    int result = 0;
    for (int i = 0; i < 3; i++) {
      result = std::max(result, run.dc.lost_connections_left(run.bot.K[i]));
    }
    return result;
  };
  // TDLib opens the next connection without a delay, because the network type is set again
  int last = 0;
  ok = ok && run.check(driver.wait(
                           [&] {
                             auto count = left();
                             if (count != 0 && count == last) {
                               driver.pump(0.02);
                               set_network(driver, *run.bot.a, true);
                             }
                             last = count;
                             return count == 0;
                           },
                           60),
                       "the connections weren't lost");
  set_network(driver, *run.bot.a, true);
  ok = ok && run.check(driver.wait([&] { return run.all_live() && run.all_delivered(); }, 30),
                       "a session has no connection again");
  ok = run.check_updates() && ok;
  fix(ok && log_with("Give up continued", from_time - 5).empty(),
      "C15: every session stays after " + td::to_string(COUNT) + " connections without an answer, " +
          td::to_string(static_cast<int>(now() - from_time)) + " seconds after the continuation, and the updates " +
          "queued for it came once" + (run.failure.empty() ? string() : ": " + run.failure));
}

// C16: the server refuses the state of a session
void run_strict_server(Driver &driver, Context context) {
  std::printf("C16 a strict server ignores the messages of a continued session\n");
  ContinuedBot run(driver, context, "c16");
  bool ok = run.start();
  // the session #1 is refused from its continuation on, while the other ones work
  for (int code : {32, 33}) {
    for (bool has_traffic : {false, true}) {
      auto t_start = now();
      auto log_start = log_size();
      auto S = run.session_id(1);
      auto K = run.bot.K[1];
      ok = ok && run.hand_over(nullptr, [&] { run.dc.reject_session(K, S, code, has_traffic); });
      size_t update_count = 0;
      auto give_up = "Give up continued session_id " + str(S) + " after 3 refused messages: ";
      ok = ok && run.check(driver.wait(
                               [&] {
                                 // the pongs and two updates come between the three refusals; what the server sends
                                 // after the last one is lost with the session
                                 auto refusals = run.bot.server->events("bad_msg", S, t_start).size();
                                 if (has_traffic && update_count < refusals && update_count < 2) {
                                   run.push(1);
                                   update_count++;
                                 }
                                 return !log_with(give_up, t_start).empty();
                               },
                               40),
                           "the refused session wasn't given up");
      auto refusals = run.bot.server->events("bad_msg", S, t_start).size();
      set_network(driver, *run.bot.a, true);  // without a delay before the next connection
      ok = ok && run.take_replacement(1, t_start);
      // exactly the third connection: neither an update nor a pong lets the count begin again
      auto closed = run.closed_count(log_start, 1);
      ok = ok && run.play("uuu") && run.play("aaa");
      fix(ok && log_with("Give up continued", t_start).size() == 1 && refusals >= 3 && closed == 3 &&
              update_count == (has_traffic ? 2 : 0),
          "C16: the server ignored the messages of S_1 with bad_msg_notification " + td::to_string(code) +
              (has_traffic ? ", but sent pongs and " + td::to_string(update_count) + " updates" : string()) +
              ", and it was given up with its connection #" + td::to_string(closed) + " (the server refused " +
              td::to_string(refusals) + " messages); its replacement and the other sessions work" +
              (run.failure.empty() ? string() : ": " + run.failure));
    }
  }
  // the server accepts a message of S_1 first
  ok = ok && run.hand_over() && run.play("aaa");
  auto S = run.session_id(1);
  auto t_reject = now();
  run.dc.reject_session(run.bot.K[1], S, 32, true);
  ok = ok && run.check(driver.wait(
                           [&] {
                             return !log_with("Give up continued session_id " + str(S) + " after 3 refused ", t_reject)
                                         .empty();
                           },
                           60),
                       "the session refused later wasn't given up");
  set_network(driver, *run.bot.a, true);
  ok = ok && run.take_replacement(1, t_reject);
  ok = ok && run.play("uuu") && run.play("aaa");
  fix(ok, "C16: a session, which the server refuses after its first answer, is given up, too" +
              (run.failure.empty() ? string() : ": " + run.failure));
  // the notifications, after which TDLib sends the message again on the same connection
  ok = ok && run.hand_over();
  auto t_resend = now();
  for (int n = 0; ok && n < 10; n++) {
    for (int i = 0; i < 3; i++) {
      run.dc.refuse_last_message(run.bot.K[i], run.bot.S[i], n % 2 == 0 ? 16 : 20);
    }
    ok = run.play("uuu");
  }
  ok = run.check_updates() && ok;
  fix(ok && log_with("Give up continued", t_resend).empty(),
      "C16: 10 notifications 16 and 20 don't give a session up, and all " + td::to_string(run.pushed.size()) +
          " updates were delivered once" + (run.failure.empty() ? string() : ": " + run.failure));
}

// C17: every sequence of the events up to a length
void run_event_sequences(Driver &driver, Context context, size_t length) {
  const string events = "caoupb";
  vector<string> words{string()};
  for (size_t i = 0; i < length; i++) {
    vector<string> next;
    for (auto &word : words) {
      for (auto c : events) {
        next.push_back(word + c);
      }
    }
    words = std::move(next);
  }
  std::printf("C17 every sequence of %zu of the events: a closed connection, an answer, an answer to a query of the "
              "closed Session, an update, a pong, a refusal\n",
              length);
  std::fflush(stdout);
  auto t_start = now();
  if (std::getenv("XTEST_PRINT_LOG") != nullptr) {
    // the way of every connection is printed, if a session doesn't come back
    for (auto tag : {"connections", "dc", "proxy"}) {
      td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>(tag, 2));
    }
  }
  ContinuedBot run(driver, context, "c17");
  bool ok = run.start();
  run.hold_other_queries(true);
  size_t next_word = 0;
  size_t given_up_count = 0;
  double max_age = 0;
  string word[3];
  size_t pos[3] = {0, 0, 0};
  int refusals[3] = {0, 0, 0};
  bool is_replaced[3] = {false, false, false};
  while (ok) {
    string step = "   ";
    for (int i = 0; i < 3; i++) {
      if (is_replaced[i]) {
        continue;
      }
      if (pos[i] == word[i].size()) {
        if (next_word == words.size()) {
          continue;
        }
        word[i] = words[next_word++] + "a";
        pos[i] = 0;
        refusals[i] = 0;
      }
      step[i] = word[i][pos[i]++];
    }
    if (step == "   ") {
      if (next_word == words.size()) {
        break;
      }
      // the replacements of the given up sessions are continued by the next instance
      ok = run.hand_over();
      run.hold_other_queries(true);
      std::fill(is_replaced, is_replaced + 3, false);
      continue;
    }
    auto t_step = now();
    bool is_restarted = false;
    ok = run.play(step);
    for (int i = 0; ok && i < 3; i++) {
      if (step[i] == ' ') {
        continue;
      }
      // the reference: 3 refusals without an answer to a query of this Session between them
      refusals[i] = step[i] == 'a' ? 0 : refusals[i] + (step[i] == 'b' ? 1 : 0);
      bool is_expected = refusals[i] == 3;
      ok = run.check(run.is_given_up(i) == is_expected,
                     "after the events '" + word[i].substr(0, pos[i]) + "' the session was " +
                         (is_expected ? "not given up" : "given up"));
      if (ok && is_expected) {
        ok = run.take_replacement(i, t_step);
        is_replaced[i] = true;
        is_restarted = true;
        pos[i] = word[i].size();
        given_up_count++;
        max_age = std::max(max_age, now() - run.continued_at);
      }
    }
    if (ok && is_restarted) {
      // a new session starts a getDifference, which can go through the other sessions, so their sequences begin again
      // after it; an update, which comes in the new session after new_session_created, is delivered after its end
      run.hold_other_queries(false);
      for (int i = 0; i < 3; i++) {
        if (is_replaced[i]) {
          run.push(i);
        }
      }
      ok = run.check(driver.wait([&] { return run.all_delivered(); }, 15), "an update of a new session didn't come");
      // new_session_created comes again on every connection and starts another getDifference, until it is acknowledged,
      // which the next query of the new session does
      ok = ok && run.acknowledge(is_replaced);
      run.hold_other_queries(true);
      step = "   ";
      for (int i = 0; i < 3; i++) {
        if (!is_replaced[i] && pos[i] != word[i].size()) {
          step[i] = 'a';
          pos[i] = 0;
          refusals[i] = 0;
        }
      }
      ok = ok && run.play(step);
    }
  }
  run.hold_other_queries(false);
  ok = run.check_updates() && ok;
  bool is_complete = next_word == words.size() && (given_up_count != 0) == (length >= 3);
  fix(ok && is_complete,
      "C17: " + td::to_string(next_word) + " of " + td::to_string(words.size()) + " sequences, " +
          td::to_string(given_up_count) + " given up sessions, the last ones " +
          td::to_string(static_cast<int>(max_age)) + " seconds after their continuation, " +
          td::to_string(run.handover_count) + " handovers, " + td::to_string(run.pushed.size()) +
          " updates delivered once, " + td::to_string(static_cast<int>(now() - t_start)) + " seconds" +
          (run.failure.empty() ? string() : ": " + run.failure));
}

}  // namespace

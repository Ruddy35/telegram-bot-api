// The wire level of report RC2, 6.6: the scenarios W1-W40 (and the variants W1b, W1c, W3b, W11b, W18b, W23b, W26b,
// W31b, W32b, W32c, W35b, W35c, W36b, W36c, W36d, W37b, W37c, W38b, W38c, W40b),
// each played in every order of its held events, with the real TDLib against the fake DC (included by
// continuation_test.cpp, --only=orders or --only=W1,...); each one fails under a mutation of the mechanism, which it
// covers (VERIFICATION.md, "The wire level of hot handovers: a killing mutation per scenario").
//
// The hold points of handover/0090-test-only-hold-hooks.patch (H1a, H1b, H3s, H3r, H5, H6, H7td, H7s, H8, H8w; H2 and
// H4 by their options) keep an event of TDLib, as if it were still in flight, until the test releases it; the fake DC
// holds its own events (H9): the answers of getDifference, the acknowledgements of the client, the re-send of an outbox
// on a new connection. A scenario is a list of steps: a held event, which the driver releases, or an action of the test
// (a push, a start, a close, an option), each with the steps, which come before it in every order (its causes), and the
// fact, which completes it. The driver plays every order, which the causes allow (every linear extension), by running
// the scenario again with each prefix of choices, as a model checker explores states, but on the real code: a run
// follows its prefix, and at every later choice it takes the first step and records the others as new prefixes. Before
// every choice it waits, until every held event, whose causes ran, was reached (the line "Test hold #<id> at ...", or
// the fake DC holds it), and after every step it waits for the fact of the step (the line "Test hold #<id> resumed",
// the answer of the fake DC was handled, a line of the instance); nothing waits for any time, and a timeout is only a
// logged failure of the run. The oracle of every order: every update reaches the bot exactly once by its identity (no
// instance delivers it twice, at least one does; an update without an identity at most as the documented residue),
// checked after the instances were closed, so that nothing can come later.
//
// A hook holds only events, whose order the code doesn't fix (a push before the Session parses it, a marker on its way,
// the creation of a Session, a registration with the watchdog, a close request), so no order is impossible in
// production (P14 of the report); every instance runs in one ConcurrentScheduler, as in the server.

namespace td {
// handover/0090-test-only-hold-hooks.patch (Td.cpp)
void test_hold_arm(const string &point, int32 count, const string &match);
vector<std::tuple<uint64, string, string>> test_hold_list();
bool test_hold_release(uint64 id);
bool test_hold_is_resumed(uint64 id);
// handover/0090-test-only-hold-hooks.patch (Session.cpp)
void test_shift_handed_over_clock(double seconds);
void test_renew_tmp_auth_key(uint64 auth_key_id);
}  // namespace td

namespace {

const char *const HOLD_POINTS[] = {"H1a", "H1b", "H3s", "H3r", "H5", "H6", "H7td", "H7s", "H8", "H8w"};

// the lines of the log since the index, which contain all parts; client 0: of any instance
vector<string> lines_since(size_t from, int client, std::initializer_list<string> parts) {
  string tag = "[#" + td::to_string(client) + "]";
  std::lock_guard<std::mutex> guard(log_mutex);
  vector<string> result;
  for (size_t i = from; i < log_lines.size(); i++) {
    auto &text = log_lines[i].text;
    bool ok = client == 0 || text.find(tag) != string::npos;
    for (auto &part : parts) {
      ok = ok && text.find(part) != string::npos;
    }
    if (ok) {
      result.push_back(text);
    }
  }
  return result;
}
// the index of the first such line since the index, or -1
int64 line_index_since(size_t from, int client, std::initializer_list<string> parts) {
  string tag = "[#" + td::to_string(client) + "]";
  std::lock_guard<std::mutex> guard(log_mutex);
  for (size_t i = from; i < log_lines.size(); i++) {
    auto &text = log_lines[i].text;
    bool ok = client == 0 || text.find(tag) != string::npos;
    for (auto &part : parts) {
      ok = ok && text.find(part) != string::npos;
    }
    if (ok) {
      return static_cast<int64>(i);
    }
  }
  return -1;
}

// the index of the first line about a handled answer to a repair of one PTS (UpdatesManager::on_get_pts_update), or -1:
// TDLib logs the line of the result at most 10 times a second on a thread, but the line of the tag get_difference about
// its update always
int64 repair_index_since(size_t from, int client) {
  auto index = line_index_since(from, client, {"Receive the result of the repair"});
  return index >= 0 ? index : line_index_since(from, client, {"Repair update with PTS"});
}

struct Step {
  string name;
  vector<string> after;                 // the steps, which come before it in every order
  vector<string> after_any;             // and at least one of these
  std::function<bool()> reached;        // a held event: it was reached; empty for an action
  std::function<void()> run;            // the action, or the release of the held event
  std::function<bool()> done;           // the fact, which completes the step; empty: none
  std::shared_ptr<size_t> released_at;  // a held event of TDLib: the size of the log, when the test released it
  double timeout = 30;                  // the safety net of the waits for its event and its fact, a failure of the run
};

struct Run {
  Driver &driver;
  vector<string> prefix;
  vector<string> order;
  vector<vector<string>> alternatives;
  string failure;
  string note;  // printed with the result

  Run(Driver &driver, vector<string> prefix) : driver(driver), prefix(std::move(prefix)) {
  }
  bool check(bool ok, const string &text) {
    if (!ok && failure.empty()) {
      failure = text;
    }
    return ok;
  }
  bool ok() const {
    return failure.empty();
  }

  // plays the steps in the order of the prefix and then of their declaration
  bool play(vector<Step> &steps) {
    std::set<string> done;
    auto is_available = [&](const Step &step) {
      if (done.count(step.name) != 0) {
        return false;
      }
      for (auto &name : step.after) {
        if (done.count(name) == 0) {
          return false;
        }
      }
      if (step.after_any.empty()) {
        return true;
      }
      for (auto &name : step.after_any) {
        if (done.count(name) != 0) {
          return true;
        }
      }
      return false;
    };
    while (done.size() < steps.size()) {
      vector<Step *> available;
      for (auto &step : steps) {
        if (is_available(step)) {
          available.push_back(&step);
        }
      }
      if (available.empty()) {
        return check(false, "no step can run after " + td::to_string(done.size()) + " steps");
      }
      // every held event, whose causes ran, is reached before the choice; a step, whose event isn't reached within
      // its safety net (30 seconds by default), is a failure of the run
      string missing;
      double limit = 0;
      for (auto *step : available) {
        limit = std::max(limit, step->timeout);
      }
      bool reached = driver.wait(
          [&] {
            missing.clear();
            for (auto *step : available) {
              if (step->reached && !step->reached()) {
                missing += (missing.empty() ? "" : ", ") + step->name;
              }
            }
            return missing.empty();
          },
          limit);
      if (!reached) {
        return check(false, "not reached: " + missing);
      }
      Step *chosen = nullptr;
      auto position = order.size();
      if (position < prefix.size()) {
        for (auto *step : available) {
          if (step->name == prefix[position]) {
            chosen = step;
          }
        }
        if (chosen == nullptr) {
          return check(false, "the step " + prefix[position] + " of the prefix can't run");
        }
        alternatives.emplace_back();
      } else {
        chosen = available[0];
        vector<string> others;
        for (size_t i = 1; i < available.size(); i++) {
          others.push_back(available[i]->name);
        }
        alternatives.push_back(std::move(others));
      }
      order.push_back(chosen->name);
      if (chosen->run) {
        chosen->run();
      }
      if (chosen->done && !driver.wait(chosen->done, chosen->timeout)) {
        return check(false, "the step " + chosen->name + " didn't complete");
      }
      done.insert(chosen->name);
    }
    return true;
  }
};

// the clean point came after the test released the relay marker held by H3s (I4 (a): the clean point waits for
// every marker); the log index of the release is before the send of the marker
bool clean_after_marker(const vector<Step> &steps, size_t from, int client) {
  auto reached = line_index_since(from, client, {"Reach the clean point"});
  for (auto &step : steps) {
    if (step.name == "marker sent") {
      return step.released_at != nullptr && *step.released_at != 0 && reached >= 0 &&
             static_cast<size_t>(reached) >= *step.released_at;
    }
  }
  return false;
}

string join_order(const vector<string> &order) {
  string result;
  for (auto &name : order) {
    result += (result.empty() ? "" : " > ") + name;
  }
  return result;
}

// the explored scenarios: name -> number of orders, number of failed orders
std::map<string, std::pair<size_t, size_t>> explored;

// plays the scenario in every order of its steps
void explore(const string &name, const string &title, Driver &driver, const std::function<void(Run &)> &scenario) {
  std::printf("%s (all orders) %s\n", name.c_str(), title.c_str());
  std::fflush(stdout);
  vector<vector<string>> todo{{}};
  size_t orders = 0;
  size_t failed_orders = 0;
  while (!todo.empty()) {
    auto prefix = std::move(todo.back());
    todo.pop_back();
    Run run(driver, prefix);
    scenario(run);
    orders++;
    if (!run.ok()) {
      failed_orders++;
    }
    std::printf("  %s #%zu %s: %s\n", name.c_str(), orders, join_order(run.order).c_str(),
                ((run.ok() ? "ok" : "FAIL " + run.failure) + (run.note.empty() ? "" : "; " + run.note)).c_str());
    std::fflush(stdout);
    for (size_t i = prefix.size(); i < run.order.size() && i < run.alternatives.size(); i++) {
      for (auto &other : run.alternatives[i]) {
        vector<string> next(run.order.begin(), run.order.begin() + i);
        next.push_back(other);
        todo.push_back(std::move(next));
      }
    }
  }
  explored[name] = {orders, failed_orders};
  fix(failed_orders == 0 && orders > 0,
      name + ": " + td::to_string(orders) + " orders explored, " + td::to_string(failed_orders) + " failed");
}

// ---------------------------------------------------------------- the steps
// a held event of TDLib: the first held event of the point, whose description contains match, not taken by another step
Step hold_step(Driver &driver, const string &name, vector<string> after, const string &point, const string &match,
               std::set<uint64> &taken) {
  auto id = std::make_shared<uint64>(0);
  Step step;
  step.name = name;
  step.after = std::move(after);
  step.reached = [point, match, id, &taken] {
    if (*id != 0) {
      return true;
    }
    for (auto &event : td::test_hold_list()) {
      if (std::get<1>(event) == point && std::get<2>(event).find(match) != string::npos &&
          taken.count(std::get<0>(event)) == 0) {
        *id = std::get<0>(event);
        taken.insert(*id);
        return true;
      }
    }
    return false;
  };
  step.released_at = std::make_shared<size_t>(0);
  step.run = [&driver, id, released_at = step.released_at] {
    *released_at = log_size();
    driver.in_main([&] { td::test_hold_release(*id); });
  };
  step.done = [id] {
    return td::test_hold_is_resumed(*id);
  };
  return step;
}

Step action_step(const string &name, vector<string> after, std::function<void()> run,
                 std::function<bool()> done = nullptr) {
  Step step;
  step.name = name;
  step.after = std::move(after);
  step.run = std::move(run);
  step.done = std::move(done);
  return step;
}

// ---------------------------------------------------------------- a bot of one run
struct Context {
  const TestRsaKey &rsa;
  int64 fingerprint;
  string work_dir;
};

int next_orders_bot = 100;

struct Bot {
  Driver &driver;
  int bot = 0;
  int64 relay_id = 0;
  td::unique_ptr<Server> server;
  FakeDc *dc = nullptr;
  uint64 K[3] = {0, 0, 0};
  uint64 S[3] = {0, 0, 0};
  string dir;
  size_t log_start = 0;
  td::unique_ptr<Instance> a;
  td::unique_ptr<Instance> b;
  td::unique_ptr<Instance> b2;
  std::set<uint64> taken;  // the held events taken by steps
  bool continue_sessions = true;

  Bot(Driver &driver, Context &context, const string &name) : driver(driver) {
    bot = next_orders_bot++;
    relay_id = 7100000 + bot;
    server = create_server(context.rsa, context.fingerprint, bot);
    dc = server->dc.get();
    for (int i = 0; i < 3; i++) {
      K[i] = tmp_key(i, bot).id;
    }
    dir = context.work_dir + "/orders/" + name + "-" + td::to_string(bot);
    log_start = log_size();
  }
  Bot(const Bot &) = delete;
  Bot &operator=(const Bot &) = delete;

  ~Bot() {
    // nothing stays held: every point is disarmed and every held event of TDLib is resumed, before the instances close
    for (auto point : HOLD_POINTS) {
      td::test_hold_arm(point, 0, string());
    }
    vector<uint64> released;
    for (auto &event : td::test_hold_list()) {
      driver.in_main([&] { td::test_hold_release(std::get<0>(event)); });
      released.push_back(std::get<0>(event));
    }
    // the resumed events went on, before the instances close (a Session created during the close of its Td would
    // read the watchdog, while Td::clear resets it)
    driver.wait(
        [&] {
          for (auto id : released) {
            if (!td::test_hold_is_resumed(id)) {
              return false;
            }
          }
          return true;
        },
        30);
    release_queries(true);
    dc->hold_acks(false);
    dc->release_acks();
    dc->hold_resends(false);
    dc->release_resends();
    for (auto *instance : {a.get(), b.get(), b2.get()}) {
      if (instance != nullptr && !instance->closed) {
        close_instance(driver, *instance);
      }
    }
    dc->stop();
  }

  vector<Opt> options(bool is_successor) const {
    auto result = start_options(is_successor, continue_sessions);
    result.push_back({"xupdate_relay_id", 'i', relay_id});
    return result;
  }

  // the fake DC follows the rules of the real server about the temporary keys (Server::real_key_rules)
  void use_real_key_rules() {
    server->set_real_key_rules({K[0], K[1], K[2], tmp_key(3, bot).id});
  }

  // A with its main sessions S_0-S_2 on the saved keys, after it received its update state
  bool start_a() {
    a = open_instance(driver, *server, dir + "-a", true, options(false), bot);
    auto start = a->start;
    bool ok =
        a->ready && driver.wait(
                        [&] {
                          for (int i = 0; i < 3; i++) {
                            if (opened_sessions(K[i], start).size() != 1) {
                              return false;
                            }
                          }
                          // the update state, which A received without a saved one
                          return !lines_since(log_start, a->client, {"Receive the update state with PTS"}).empty();
                        },
                        15);
    for (int i = 0; i < 3; i++) {
      S[i] = first_of(opened_sessions(K[i], start));
      ok &= S[i] != 0;
    }
    return ok;
  }
  // every main session of A makes a query outside of invokeWithoutUpdates, as in a bot, which works for some time, so
  // that the server sends the updates of its key to it (FakeDc::update_session)
  bool query_in_all_sessions() {
    for (int i = 0; i < 100; i++) {
      if (std::all_of(K, K + 3, [&](uint64 key_id) { return dc->update_session(key_id) != 0; })) {
        return true;
      }
      // queries sent at once spread over the main sessions
      vector<uint64> requests;
      for (int j = 0; j < 3; j++) {
        vector<td_api::object_ptr<td_api::botCommand>> commands;
        commands.push_back(td_api::make_object<td_api::botCommand>("c" + td::to_string(3 * i + j), "command", false));
        requests.push_back(
            driver.send(a->client, td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands))));
      }
      for (auto request : requests) {
        driver.wait_response(request, 15);
      }
    }
    return false;
  }
  // the start of the relay; answered at the clean point
  bool relay_on() {
    return is_ok(driver.call(a->client, set_option({"xrelay_updates", 'b'}), 15));
  }
  // the cut by facts: #0 idle, A offline, the keys kept, #0 released and published, the database copied, A online
  bool cut() {
    std::set<uint64> sessions{S[0], S[1], S[2]};
    bool idle = exclude_first_session(driver, *a) != 0;
    bool off = set_network(driver, *a, false) && driver.wait([&] { return !server->any_live(sessions); }, 10);
    driver.call(a->client, set_option({"xkeep_temp_auth_keys", 'b'}));
    driver.call(a->client, set_option({"xinvoke_without_updates", 'b'}));
    bool released = is_ok(driver.call(a->client, set_option({"xrelease_first_main_session", 'b'}), 15));
    copy_database(driver, *a, dir + "-b");
    bool on = set_network(driver, *a, true);
    return idle && off && released && on;
  }
  // B starts with A's database and the relay; it isn't waited for
  Instance &start_b_async(td::unique_ptr<Instance> &instance, const string &instance_dir) {
    instance = td::make_unique<Instance>();
    instance->dir = instance_dir;
    instance->client = driver.create();
    for (auto &option : options(true)) {
      driver.send(instance->client, set_option(option));
    }
    auto parameters = td_api::make_object<td_api::setTdlibParameters>();
    parameters->database_directory_ = instance_dir;
    parameters->files_directory_ = instance_dir + "/files";
    parameters->use_message_database_ = false;
    parameters->api_id_ = 1;
    parameters->api_hash_ = "0123456789abcdef0123456789abcdef";
    parameters->system_language_code_ = "en";
    parameters->device_model_ = "server";
    parameters->application_version_ = "continuation-test";
    instance->start = now();
    driver.send(instance->client, std::move(parameters));
    return *instance;
  }
  bool is_ready(const td::unique_ptr<Instance> &instance) {
    return instance != nullptr && driver.auth_state(instance->client) == td_api::authorizationStateReady::ID;
  }
  bool subscribed(const td::unique_ptr<Instance> &instance) {
    return instance != nullptr &&
           !lines_since(log_start, instance->client, {"Subscribe to the relay of updates of the bot: take "}).empty();
  }
  void close_async(Instance &instance) {
    instance.closed = true;
    driver.send(instance.client, td_api::make_object<td_api::close>());
  }
  bool is_closed(const td::unique_ptr<Instance> &instance) {
    return instance != nullptr && driver.auth_state(instance->client) == td_api::authorizationStateClosed::ID;
  }
  // after the close of A the server stops the relay of B, B grows to 3 main sessions, and then its watchdog may drop
  // the keys, which it doesn't use (Client::on_successor_single_session_cleared)
  void grow(Instance &instance) {
    driver.send(instance.client, set_option({"xrelay_updates", 'e'}));
    driver.send(instance.client, set_option({"xsingle_main_session", 'e'}));
    driver.send(instance.client, set_option({"xkeep_temp_auth_keys", 'e'}));
  }
  // A starts the relay and is cut, B starts with the relay and subscribes; the server authorizes B, unless a scenario
  // does it in its steps
  bool handover_until_b(bool authorize = true, const std::function<void()> &before_b = nullptr) {
    if (!start_a() || !relay_on() || !cut()) {
      return false;
    }
    if (before_b) {
      before_b();
    }
    start_b_async(b, dir + "-b");
    return driver.wait([&] { return is_ready(b) && subscribed(b); }, 15) &&
           (!authorize || is_ok(driver.call(b->client, set_option({"xsuccessor_authorized", 'b'}))));
  }
  // the server authorizes the next instance, as soon as it is ready (Client.cpp, authorizationStateReady): TDLib saves
  // its update state and stops copying its own pushes
  Step authorize_step(const string &name, vector<string> after, td::unique_ptr<Instance> &instance) {
    auto request = std::make_shared<uint64>(0);
    return action_step(
        name, std::move(after),
        [this, &instance, request] {
          driver.wait([&] { return is_ready(instance); }, 15);
          *request = driver.send(instance->client, set_option({"xsuccessor_authorized", 'b'}));
        },
        [this, request] { return driver.has_response(*request); });
  }
  bool close_a() {
    return close_instance(driver, *a);
  }

  // whether the instance handled the result of every getDifference, which it started; TDLib starts none, while one runs,
  // also none for a session continued during it
  bool runs_no_get_difference(const Instance &instance) {
    return lines_since(log_start, instance.client, {"Run getDifference #"}).size() ==
           lines_since(log_start, instance.client, {"Receive the result of getDifference #"}).size();
  }
  // updatesTooLong on the session starts a getDifference, when none runs, and it ends
  bool run_get_difference(const Instance &instance, int session) {
    if (!driver.wait([&] { return runs_no_get_difference(instance); }, 15)) {
      return false;
    }
    auto from = log_size();
    dc->push_to_session(K[session], S[session], tl_updates_too_long());
    return driver.wait(
        [&] {
          return line_index_since(from, instance.client, {"Receive the result of getDifference #"}) >= 0 &&
                 runs_no_get_difference(instance);
        },
        15);
  }
  // the seq of the last container, which the server created: the answers of getDifference have it
  void set_state_seq(int32 seq) {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->state_seq = seq;
  }

  // the fake DC holds the queries with the name until release_queries
  void hold_queries(const string &name) {
    std::lock_guard<std::mutex> guard(server->mutex);
    server->hold_name = name;
    server->held.clear();
  }
  size_t held_query_count() {
    std::lock_guard<std::mutex> guard(server->mutex);
    return server->held.size();
  }
  // answers the held queries; stop: the following ones aren't held
  void release_queries(bool stop) {
    vector<WireMessage> held;
    {
      std::lock_guard<std::mutex> guard(server->mutex);
      if (stop) {
        server->hold_name.clear();
      }
      held = std::move(server->held);
      server->held.clear();
    }
    for (auto &m : held) {
      server->handle(*dc, m, false);  // answered, also if the queries with the name are still held
    }
  }
  // the step, which answers the held getDifferences of the instance; done, when the instance handled the results
  Step get_difference_step(const string &name, vector<string> after, const td::unique_ptr<Instance> &instance,
                           bool stop) {
    auto count = std::make_shared<size_t>(0);
    Step step;
    step.name = name;
    step.after = std::move(after);
    step.reached = [this] {
      return held_query_count() > 0;
    };
    // a getDifference or a repair of td-patch 0005 (a getDifference of one PTS)
    auto results = [this, &instance] {
      return lines_since(log_start, instance->client, {"Receive the result of getDifference"}).size() +
             std::max(lines_since(log_start, instance->client, {"Receive the result of the repair"}).size(),
                      lines_since(log_start, instance->client, {"Repair update with PTS"}).size());
    };
    step.run = [this, count, stop, results] {
      *count = results() + held_query_count();
      release_queries(stop);
    };
    step.done = [count, results] {
      return results() >= *count;
    };
    return step;
  }

  // every update reaches the bot exactly once by its identity: no instance delivers it twice, at least one does
  void once(Run &run, char kind, int64 id) {
    size_t total = 0;
    string counts;
    for (auto *instance : {a.get(), b.get(), b2.get()}) {
      if (instance == nullptr) {
        continue;
      }
      auto count = kind == 'm' ? driver.new_message_count(instance->client, static_cast<int32>(id))
                               : driver.callback_query_count(instance->client, id);
      total += count;
      counts += " " + td::to_string(count);
      run.check(count <= 1, string(1, kind) + td::to_string(id) + " delivered twice by an instance:" + counts);
    }
    run.check(total >= 1, string(1, kind) + td::to_string(id) + " lost:" + counts);
  }
  size_t count(Instance *instance, char kind, int64 id) {
    if (instance == nullptr) {
      return 0;
    }
    return kind == 'm' ? driver.new_message_count(instance->client, static_cast<int32>(id))
                       : driver.callback_query_count(instance->client, id);
  }
  // waits until every update was delivered by some instance (the safety net is a failure of the oracle afterwards)
  void wait_delivered(std::initializer_list<std::pair<char, int64>> updates) {
    driver.wait(
        [&] {
          for (auto &update : updates) {
            if (count(a.get(), update.first, update.second) + count(b.get(), update.first, update.second) +
                    count(b2.get(), update.first, update.second) ==
                0) {
              return false;
            }
          }
          return true;
        },
        20);
  }
  // closes every instance and waits, until each is closed: nothing can be delivered later
  bool close_all() {
    bool ok = true;
    for (auto *instance : {b2.get(), b.get(), a.get()}) {
      if (instance != nullptr) {
        if (!instance->closed) {
          close_async(*instance);
        }
        ok &= driver.wait_auth_state(instance->client, td_api::authorizationStateClosed::ID, 30);
      }
    }
    return ok;
  }
};

// a push of new messages with the next PTS each, in one container
string new_messages(Server &server, std::initializer_list<int32> message_ids) {
  std::lock_guard<std::mutex> guard(server.mutex);
  vector<string> updates;
  for (auto message_id : message_ids) {
    server.pts_log.push_back({message_id, ++server.state_pts, false});
    updates.push_back(tl_update_new_message(server.message(message_id), server.state_pts));
  }
  return tl_updates(updates, server.date, {tl_user(USER_ID)});
}

// ---------------------------------------------------------------- W1: a push held in a gap at the start of the relay
// A holds M2 (W1b: a container of M2 and M3) in a PTS gap, whose getDifference the fake DC holds, when the relay
// starts: the clean point comes after the gap is filled, in every order of the answer of getDifference and of the send
// and the arrival of the relay marker of the main sessions (H3s, H3r): no cancel, and every message once
void w1(Run &run, Context &context, bool is_container) {
  Bot bot(run.driver, context, is_container ? "w1b" : "w1");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &a = *bot.a;
  bot.hold_queries("updates.getDifference");
  bot.server->new_message(1, false);  // logged for getDifference, never pushed
  bot.dc->push_to_session(bot.K[1], bot.S[1],
                          is_container ? new_messages(*bot.server, {2, 3}) : bot.server->new_message(2, false));
  if (!run.check(run.driver.wait([&] { return bot.held_query_count() == 1; }, 15), "A's getDifference wasn't held")) {
    return;
  }
  td::test_hold_arm("H3s", 1, ":main");
  td::test_hold_arm("H3r", 1, "");
  uint64 relay = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "relay on", {}, [&] { relay = run.driver.send(a.client, set_option({"xrelay_updates", 'b'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Relay updates of the bot; wait for "}).empty(); }));
  steps.push_back(hold_step(run.driver, "marker sent", {"relay on"}, "H3s", ":main", bot.taken));
  steps.push_back(hold_step(run.driver, "marker arrives", {"relay on"}, "H3r", "", bot.taken));
  steps.push_back(bot.get_difference_step("getDifference answered", {}, bot.a, true));
  if (!run.play(steps)) {
    return;
  }
  auto clean = run.driver.wait_response(relay, 15);
  run.check(is_ok(clean), "xrelay_updates: " + describe(clean));
  run.check(clean_after_marker(steps, bot.log_start, a.client),
            "the clean point came before the held relay marker (TM22)");
  // the repair of the missing PTS or a getDifference
  auto result = std::max(line_index_since(bot.log_start, a.client, {"Receive the result of getDifference"}),
                         repair_index_since(bot.log_start, a.client));
  auto reached = line_index_since(bot.log_start, a.client, {"Reach the clean point"});
  run.check(result >= 0 && reached > result, "the clean point wasn't reached after the gap was filled");
  run.check(lines_since(bot.log_start, a.client, {"Cancel"}).empty(), "a cancel");
  bot.wait_delivered({{'m', 1}, {'m', 2}});
  run.driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 1);
  bot.once(run, 'm', 2);
  if (is_container) {
    bot.once(run, 'm', 3);
  }
}

// ---------------------------------------------------------------- W1c: a push on its way to UpdatesManager
// A's S_1 parsed M5 before the relay started, and Td holds it (H2), as if it were still on its way to UpdatesManager;
// the relay starts, the relay marker of the main sessions is sent (H3s), and Td passes M5 on, in every order: the clean
// point comes only after M5 was handled, because the marker comes behind it (I4 (a), TM22)
void w1c(Run &run, Context &context) {
  Bot bot(run.driver, context, "w1c");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  driver.call(a.client, set_option({"xtest_hold_updates", 'b'}));
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(5, false));
  if (!run.check(driver.wait([&] { return !lines_since(bot.log_start, a.client, {"Hold an update because of"}).empty(); },
                             15),
                 "Td didn't hold M5 (H2)")) {
    return;
  }
  td::test_hold_arm("H3s", 1, ":main");
  uint64 relay = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "relay on", {}, [&] { relay = driver.send(a.client, set_option({"xrelay_updates", 'b'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Relay updates of the bot; wait for "}).empty(); }));
  steps.push_back(hold_step(driver, "marker sent (H3s)", {"relay on"}, "H3s", ":main", bot.taken));
  steps.push_back(action_step(
      "Td passes M5 on (H2)", {}, [&] { driver.send(a.client, set_option({"xtest_hold_updates", 'e'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"held updates because of a test hook"}).empty(); }));
  if (!run.play(steps)) {
    return;
  }
  auto clean = driver.wait_response(relay, 15);
  run.check(is_ok(clean), "xrelay_updates: " + describe(clean));
  auto passed = line_index_since(bot.log_start, a.client, {"held updates because of a test hook"});
  auto reached = line_index_since(bot.log_start, a.client, {"Reach the clean point"});
  run.check(passed >= 0 && reached > passed, "the clean point came, while Td held M5 (TM22)");
  bot.wait_delivered({{'m', 5}});
  driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 5);
}

// ---------------------------------------------------------------- W2: a push parked on #0 at the cut
// M43, omitted by getDifference, is parked on S_0 after the pause, while A's getDifference passed its PTS; in every
// order of its push, of the release of #0 (H4), of B's start and of the re-send of S_0 to B (H9), B receives it once
void w2(Run &run, Context &context) {
  Bot bot(run.driver, context, "w2");
  if (!run.check(bot.start_a() && bot.relay_on(), "A didn't start the relay")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  std::set<uint64> sessions{bot.S[0], bot.S[1], bot.S[2]};
  bool idle = exclude_first_session(driver, a) != 0;
  auto m43 = bot.server->new_message(43, true);
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(44, false));
  bool got44 = driver.wait([&] { return driver.new_message_count(a.client, 44) == 1; }, 15);
  bool off = set_network(driver, a, false) && driver.wait([&] { return !bot.server->any_live(sessions); }, 10);
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));
  hold_release(driver, a, true);
  auto release = driver.send(a.client, set_option({"xrelease_first_main_session", 'b'}));
  bool held = driver.wait(
      [&] { return !lines_since(bot.log_start, a.client, {"Hold the release of the first main session"}).empty(); },
      15);
  if (!run.check(idle && got44 && off && held, "the cut before the release failed")) {
    return;
  }
  bot.dc->hold_resends(true);
  vector<Step> steps;
  steps.push_back(action_step("push M43 to S_0", {}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], m43); }));
  steps.push_back(action_step(
      "release #0 (H4)", {}, [&] { driver.send(a.client, set_option({"xtest_hold_first_main_session_release", 'e'})); },
      [&] { return driver.has_response(release); }));
  steps.push_back(action_step("copy, A online", {"release #0 (H4)"}, [&] {
    copy_database(driver, a, bot.dir + "-b");
    set_network(driver, a, true);
  }));
  steps.push_back(action_step("B starts", {"copy, A online"}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(bot.authorize_step("B authorized", {"B starts"}, bot.b));
  Step resend;
  resend.name = "re-send of S_0 to B (H9)";
  resend.after = {"B starts"};
  resend.reached = [&] {
    return bot.dc->held_resend_count() > 0;
  };
  resend.run = [&] {
    bot.dc->hold_resends(false);
    bot.dc->release_resends();
  };
  steps.push_back(std::move(resend));
  if (!run.play(steps)) {
    return;
  }
  run.check(is_ok(driver.wait_response(release, 15)), "the release wasn't answered");
  bot.wait_delivered({{'m', 43}});
  run.check(bot.is_ready(bot.b), "B isn't ready");
  run.check(lines_since(bot.log_start, bot.b->client, {"Generate new session_id"}).empty() &&
                !lines_since(bot.log_start, bot.b->client, {"Continue session_id " + str(bot.S[0])}).empty(),
            "B's #0 didn't continue S_0");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 43);
  bot.once(run, 'm', 44);
  run.check(bot.count(bot.a.get(), 'm', 43) == 0, "A delivered M43, whose PTS its getDifference passed");
}

// a step, which waits for the fact, that the instance closed, and lets B grow
Step grow_step(Bot &bot, const string &name, vector<string> after) {
  return action_step(name, std::move(after), [&bot] {
    bot.driver.wait_auth_state(bot.a->client, td_api::authorizationStateClosed::ID, 30);
    bot.grow(*bot.b);
  });
}

// the re-send of an outbox on a new connection, held by the fake DC (H9)
Step resend_step(Bot &bot, const string &name, vector<string> after) {
  Step step;
  step.name = name;
  step.after = std::move(after);
  step.reached = [&bot] {
    return bot.dc->held_resend_count() > 0;
  };
  step.run = [&bot] {
    bot.dc->hold_resends(false);
    bot.dc->release_resends();
  };
  return step;
}

// the server closes the instance: its td_api::close is held in Td, before Td handles it (H7td); the step close_step
// releases it in the order of the scenario
bool hold_close(Bot &bot, Instance &instance) {
  td::test_hold_arm("H7td", 1, "close of the instance");
  bot.close_async(instance);
  return bot.driver.wait(
      [&] {
        for (auto &event : td::test_hold_list()) {
          if (std::get<1>(event) == "H7td" && bot.taken.count(std::get<0>(event)) == 0) {
            return true;
          }
        }
        return false;
      },
      15);
}
Step close_step(Bot &bot, const string &name, vector<string> after) {
  return hold_step(bot.driver, name, std::move(after), "H7td", "close of the instance", bot.taken);
}

// whether the message is still in the outbox of the session of the fake DC: the server would re-send it
bool in_outbox(Bot &bot, uint64 key_id, uint64 session_id, uint64 msg_id) {
  for (auto &info : bot.dc->sessions()) {
    if (info.key_id == key_id && info.session_id == session_id) {
      return std::find(info.unacked.begin(), info.unacked.end(), msg_id) != info.unacked.end();
    }
  }
  return false;
}

// the acknowledgements, which the fake DC holds (H9), reach it; done, when the push left the outbox of its session, so
// that the server never sends it again
Step ack_step(Bot &bot, const string &name, vector<string> after, uint64 key_id, uint64 session_id,
              std::shared_ptr<uint64> msg_id) {
  Step step;
  step.name = name;
  step.after = std::move(after);
  step.reached = [&bot] {
    return bot.dc->held_ack_count() > 0;
  };
  step.run = [&bot] {
    bot.dc->hold_acks(false);
    bot.dc->release_acks();
  };
  step.done = [&bot, key_id, session_id, msg_id] {
    return *msg_id != 0 && !in_outbox(bot, key_id, session_id, *msg_id);
  };
  // a Session acknowledges a push with its next packet, or without one after ACK_DELAY (30 seconds,
  // td/mtproto/SessionConnection.h), for example while its instance closes: the safety net is longer
  step.timeout = 60;
  return step;
}

// ---------------------------------------------------------------- W3: a push parsed by A after it began to close
// the server closes A: Td holds td_api::close (H7td) and handles it in the order of the scenario; M30 reaches S_1 of A
// before or after Td handled the close, while S_1 closes (its close held, H7s) or after it closed: copied by the relay
// and delivered by B, or re-sent to B's continued S_1, once in every order
void w3(Run &run, Context &context) {
  Bot bot(run.driver, context, "w3");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &a = *bot.a;
  auto m30 = bot.server->new_message(30, true);  // getDifference doesn't return it: B gets it only through the relay
  td::test_hold_arm("H7s", 1, "session_id " + str(bot.S[1]));
  if (!run.check(hold_close(bot, a), "Td of A didn't hold td_api::close (H7td)")) {
    return;
  }
  vector<Step> steps;
  steps.push_back(close_step(bot, "Td of A handles the close (H7td)", {}));
  steps.push_back(hold_step(run.driver, "S_1 of A closes (H7s)", {"Td of A handles the close (H7td)"}, "H7s",
                            "session_id " + str(bot.S[1]), bot.taken));
  steps.push_back(action_step("push M30 to S_1", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], m30); }));
  steps.push_back(grow_step(bot, "B grows", {"S_1 of A closes (H7s)"}));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 30}});
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 30);
}

// W3b: the copy is the only cover: A's S_1 parses M31 before or after Td of A handled the close (H7td), and A's
// acknowledgement of M31 reaches the fake DC (H9) before S_1 of A closes (H7s), so the server never re-sends M31 to B's
// continued S_1; the relay copies M31 whatever the close flag of A is (TM44), and B delivers it once in every order
void w3b(Run &run, Context &context) {
  Bot bot(run.driver, context, "w3b");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &a = *bot.a;
  auto m31 = bot.server->new_message(31, true);  // getDifference doesn't return it: B gets it only through the relay
  td::test_hold_arm("H7s", 1, "session_id " + str(bot.S[1]));
  bot.dc->hold_acks(true);
  if (!run.check(hold_close(bot, a), "Td of A didn't hold td_api::close (H7td)")) {
    return;
  }
  auto m31_id = std::make_shared<uint64>(0);
  vector<Step> steps;
  steps.push_back(close_step(bot, "Td of A handles the close (H7td)", {}));
  steps.push_back(action_step("push M31 to S_1", {}, [&] { *m31_id = bot.dc->push_to_session(bot.K[1], bot.S[1], m31); }));
  steps.push_back(ack_step(bot, "A's ack of M31 reaches the fake DC (H9)", {"push M31 to S_1"}, bot.K[1], bot.S[1], m31_id));
  steps.push_back(hold_step(run.driver, "S_1 of A closes (H7s)",
                            {"Td of A handles the close (H7td)", "A's ack of M31 reaches the fake DC (H9)"}, "H7s",
                            "session_id " + str(bot.S[1]), bot.taken));
  steps.push_back(grow_step(bot, "B grows", {"S_1 of A closes (H7s)"}));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 31}});
  run.check(bot.count(bot.b.get(), 'm', 31) == 1, "B didn't deliver the copy of M31 (TM44)");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 31);
}

// ---------------------------------------------------------------- W4: the ack of a held push left with the repair
// A holds M41 in a gap (M40 is missing), its getDifference is held, and its acknowledgement of M41 is held by the fake DC
// (H9); getDifference doesn't return M41, so that the copy covers it, if the ack reached the server; Td of A handles
// the close (H7td), the ack arrives, before S_1 of A closes (H7s: a closing Session may never send its ack), and A's
// getDifference is answered in every order: B covers M40 and M41 once
void w4(Run &run, Context &context) {
  Bot bot(run.driver, context, "w4");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &a = *bot.a;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->hold_sessions = {bot.S[1], bot.S[2]};
  }
  bot.hold_queries("updates.getDifference");
  bot.dc->hold_acks(true);
  td::test_hold_arm("H7s", 1, "session_id " + str(bot.S[1]));
  bot.server->new_message(40, false);
  auto m41_id = std::make_shared<uint64>(
      bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(41, true)));  // only the copy covers it
  if (!run.check(run.driver.wait([&] { return bot.held_query_count() == 1; }, 15), "A's getDifference wasn't held") ||
      !run.check(hold_close(bot, a), "Td of A didn't hold td_api::close (H7td)")) {
    return;
  }
  vector<Step> steps;
  steps.push_back(ack_step(bot, "A's ack of M41 reaches the fake DC (H9)", {}, bot.K[1], bot.S[1], m41_id));
  steps.push_back(close_step(bot, "Td of A handles the close (H7td)", {}));
  steps.push_back(bot.get_difference_step("A's getDifference answered", {}, bot.a, true));
  steps.back().done = nullptr;  // after the close of A nothing handles it
  steps.push_back(hold_step(run.driver, "S_1 of A closes (H7s)",
                            {"Td of A handles the close (H7td)", "A's ack of M41 reaches the fake DC (H9)"}, "H7s",
                            "session_id " + str(bot.S[1]), bot.taken));
  steps.push_back(grow_step(bot, "B grows", {"S_1 of A closes (H7s)"}));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 40}, {'m', 41}});
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 40);
  bot.once(run, 'm', 41);
}

// ---------------------------------------------------------------- W5, W6: B continues the parked pushes
// W5: the PTS of M50 is taken before B starts, so that B's first getDifference passes it without returning it (the
// server omits it), and M50 is parked on S_2 of A, which closed without it; Q51 is parked on S_1. B grows: in every
// order of the creation of #1 and #2 (H8), of the answer of the forced getDifference, which starts after the PTS of
// M50 (H9; R12b holds it across a continuation), and of the re-sends of S_1 and S_2 to B (H9): each reaches B once (the
// former rule "PTS up to the start of getDifference" drops M50: TM8). W6: Q52 in a container with the old seq 1 on S_1
// after A's close, in every order of the creation of #1 and #2 and the answer of the forced getDifference
void w5(Run &run, Context &context, bool is_old_seq) {
  Bot bot(run.driver, context, is_old_seq ? "w6" : "w5");
  string m50;
  bool is_handed_over = bot.handover_until_b(true, [&] {
    if (!is_old_seq) {
      m50 = bot.server->new_message(50, true);
    }
  });
  if (!run.check(is_handed_over && bot.close_a(), "the handover until A's close failed")) {
    return;
  }
  auto &b = *bot.b;
  if (is_old_seq) {
    bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->callback_query(1052, 1));
  } else {
    bot.dc->push_to_session(bot.K[2], bot.S[2], m50);
    bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->callback_query(1051));
    bot.dc->hold_resends(true);
  }
  // the getDifference forced by the first continuation starts, if none runs
  if (!run.check(run.driver.wait([&] { return bot.runs_no_get_difference(b); }, 15), "a getDifference didn't end")) {
    return;
  }
  td::test_hold_arm("H8", -1, "main#");
  bot.hold_queries("updates.getDifference");
  vector<Step> steps;
  steps.push_back(action_step("B grows", {}, [&] { bot.grow(b); }));
  steps.push_back(hold_step(run.driver, "#1 created (H8)", {"B grows"}, "H8", "main#1", bot.taken));
  steps.push_back(hold_step(run.driver, "#2 created (H8)", {"B grows"}, "H8", "main#2", bot.taken));
  // a query, which B sends meanwhile, may wait for the creation of the other Session, so the answer comes after both
  steps.push_back(
      bot.get_difference_step("getDifference answered", {"#1 created (H8)", "#2 created (H8)"}, bot.b, true));
  if (!is_old_seq) {
    steps.push_back(resend_step(bot, "re-sends of S_1 and S_2 to B (H9)", {"#1 created (H8)", "#2 created (H8)"}));
  }
  if (!run.play(steps)) {
    return;
  }
  if (is_old_seq) {
    bot.wait_delivered({{'q', 1052}});
  } else {
    bot.wait_delivered({{'m', 50}, {'q', 1051}});
  }
  run.check(bot.close_all(), "an instance didn't close");
  if (is_old_seq) {
    bot.once(run, 'q', 1052);
  } else {
    bot.once(run, 'm', 50);
    bot.once(run, 'q', 1051);
  }
}

// ---------------------------------------------------------------- W7: copies during B's first getDifference
// M70, pushed to A, is copied before, during or after B's subscription (H5) and B's first getDifference (H9): B
// postpones the copy during the getDifference and delivers it once
void w7(Run &run, Context &context) {
  Bot bot(run.driver, context, "w7");
  if (!run.check(bot.start_a() && bot.relay_on() && bot.cut(), "the cut failed")) {
    return;
  }
  auto &a = *bot.a;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->hold_sessions = {bot.S[0]};  // B's #0 continues S_0
  }
  bot.hold_queries("updates.getDifference");
  td::test_hold_arm("H5", 1, "");
  auto m70 = bot.server->new_message(70, true);  // getDifference doesn't return it: B gets it only through the relay
  vector<Step> steps;
  steps.push_back(action_step("B starts", {}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(bot.get_difference_step("B's first getDifference answered", {"B starts"}, bot.b, true));
  steps.push_back(hold_step(run.driver, "B subscribes (H5)", {"B starts"}, "H5", "", bot.taken));
  steps.push_back(bot.authorize_step("B authorized", {"B subscribes (H5)"}, bot.b));
  steps.push_back(action_step(
      "push M70 to A", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], m70); },
      [&] { return run.driver.new_message_count(a.client, 70) == 1; }));
  if (!run.play(steps)) {
    return;
  }
  run.driver.wait([&] { return run.driver.new_message_count(bot.b->client, 70) == 1; }, 15);
  run.check(run.driver.new_message_count(bot.b->client, 70) == 1, "B didn't deliver the copy of M70");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 70);
}

// ---------------------------------------------------------------- W8: a cancel after the release of #0
// the release of S_0 is held (H4); Q80 is pushed to the released S_0 (parked); the cancel comes during or after the
// release (the held release mustn't let a new #0 open before S_0 is published: TM17); A's new #0 (H6) continues
// the released S_0 (TM46) and gets the re-send (H9): Q80 reaches A once in every order
void w8(Run &run, Context &context) {
  Bot bot(run.driver, context, "w8");
  if (!run.check(bot.start_a() && bot.relay_on(), "A didn't start the relay")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bool idle = exclude_first_session(driver, a) != 0;
  hold_release(driver, a, true);
  auto release = driver.send(a.client, set_option({"xrelease_first_main_session", 'b'}));
  bool held = driver.wait(
      [&] { return !lines_since(bot.log_start, a.client, {"Hold the release of the first main session"}).empty(); },
      15);
  if (!run.check(idle && held, "the release of #0 wasn't held")) {
    return;
  }
  td::test_hold_arm("H6", 1, "main#0");
  bot.dc->hold_resends(true);
  auto q80 = bot.server->callback_query(1080);
  vector<Step> steps;
  steps.push_back(action_step(
      "release #0 (H4)", {}, [&] { driver.send(a.client, set_option({"xtest_hold_first_main_session_release", 'e'})); },
      [&] { return driver.has_response(release); }));
  steps.push_back(action_step("push Q80 to S_0", {"release #0 (H4)"}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], q80); }));
  steps.push_back(action_step(
      "cancel", {}, [&] { driver.send(a.client, set_option({"xfirst_main_session", 'e'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Send queries to the first main session again"}).empty(); }));
  steps.push_back(hold_step(driver, "A's new #0 created (H6)", {"cancel", "push Q80 to S_0"}, "H6", "main#0", bot.taken));
  steps.push_back(resend_step(bot, "re-send of S_0 to A (H9)", {"A's new #0 created (H6)"}));
  if (!run.play(steps)) {
    return;
  }
  run.check(is_ok(driver.wait_response(release, 15)), "the release wasn't answered");
  // A's new #0 was created only after the release went on, also when the cancel came during the release (TM17)
  auto created = line_index_since(bot.log_start, 0, {"Test hold #", " at H6"});
  auto continued = line_index_since(bot.log_start, a.client, {"Continue the held release of the first main session"});
  run.check(created >= 0 && continued >= 0 && created > continued,
            "A's new #0 was created, before the held release went on (TM17)");
  bot.wait_delivered({{'q', 1080}});
  run.check(lines_since(bot.log_start, a.client, {"Continue session_id " + str(bot.S[0])}).size() == 1 &&
                generated_sessions(bot.K[0], a.start).size() == 1,
            "A's new #0 didn't continue S_0 (TM17, TM46)");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'q', 1080);
}

// ---------------------------------------------------------------- W9: the next instance fails after the subscription
// M90 (which getDifference doesn't return) is pushed to A before B, during its subscription (H5), after it, or after B
// failed, and B receives its own Q91 on S_0 before it fails, unauthorized; the second attempt B' gets the whole
// journal and delivers M90 and B's copy of Q91 once
void w9(Run &run, Context &context) {
  Bot bot(run.driver, context, "w9");
  if (!run.check(bot.start_a() && bot.relay_on() && bot.cut(), "the cut failed")) {
    return;
  }
  td::mkpath(bot.dir + "-b2/").ensure();
  td::write_file(bot.dir + "-b2/td.binlog", td::read_file_str(bot.dir + "-b/td.binlog").move_as_ok()).ensure();
  auto &a = *bot.a;
  td::test_hold_arm("H5", 1, "");
  auto m90 = bot.server->new_message(90, true);  // getDifference doesn't return it: B gets it only through the relay
  vector<Step> steps;
  steps.push_back(action_step("B starts", {}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(hold_step(run.driver, "B subscribes (H5)", {"B starts"}, "H5", "", bot.taken));
  steps.push_back(action_step(
      "push M90 to A", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], m90); },
      [&] { return run.driver.new_message_count(a.client, 90) == 1; }));
  // B's own push: B copies it to the journal for a second attempt (K2), which gets it only from there
  steps.push_back(action_step(
      "push Q91 to B's S_0", {"B subscribes (H5)"},
      [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->callback_query(1091)); },
      [&] { return run.driver.callback_query_count(bot.b->client, 1091) == 1; }));
  steps.push_back(action_step(
      "B fails", {"push Q91 to B's S_0"}, [&] { bot.close_async(*bot.b); }, [&] { return bot.is_closed(bot.b); }));
  steps.push_back(action_step(
      "B' starts", {"B fails"}, [&] { bot.start_b_async(bot.b2, bot.dir + "-b2"); },
      [&] { return bot.is_ready(bot.b2) && bot.subscribed(bot.b2); }));
  steps.push_back(bot.authorize_step("B' authorized", {"B' starts"}, bot.b2));
  if (!run.play(steps)) {
    return;
  }
  run.driver.wait([&] { return run.driver.new_message_count(bot.b2->client, 90) == 1; }, 15);
  run.driver.wait([&] { return run.driver.callback_query_count(bot.b2->client, 1091) == 1; }, 15);
  run.check(run.driver.new_message_count(bot.b2->client, 90) == 1, "B' didn't deliver the copy of M90");
  run.check(run.driver.callback_query_count(bot.b2->client, 1091) == 1, "B' didn't deliver B's own copy of Q91 (TM23)");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 90);
  run.check(run.driver.callback_query_count(bot.b2->client, 1091) <= 1, "B' delivered Q91 twice");
}

// ---------------------------------------------------------------- W10: A never reaches the clean point
// after the commit A holds M101 in a gap (M100 missing), whose getDifference is held; getDifference doesn't return
// M101, so that the copy covers it. The gate of the server asks A for the clean point again, which A mustn't answer
// while the gap is open (TM21, TM47), and closes A by its lifetime (here td_api::close, held in Td: H7td): the request,
// the answer of getDifference and the close in every order; B grows and has both once
void w10(Run &run, Context &context) {
  Bot bot(run.driver, context, "w10");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->hold_sessions = {bot.S[1], bot.S[2]};
  }
  bot.hold_queries("updates.getDifference");
  bot.server->new_message(100, false);
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(101, true));  // only the copy covers it
  if (!run.check(driver.wait([&] { return bot.held_query_count() == 1; }, 15), "A's getDifference wasn't held")) {
    return;
  }
  auto held_at = log_size();
  if (!run.check(hold_close(bot, a), "Td of A didn't hold td_api::close (H7td)")) {
    return;
  }
  uint64 clean = 0;
  size_t asked_at = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "the gate asks A for the clean point", {},
      [&] {
        asked_at = log_size();
        clean = driver.send(a.client, set_option({"xrelay_updates", 'b'}));
      },
      [&] {
        return driver.has_response(clean) ||
               !lines_since(asked_at, a.client, {"Relay updates of the bot; wait for "}).empty();
      }));
  steps.push_back(close_step(bot, "Td of A handles the close by its lifetime (H7td)", {}));
  steps.push_back(bot.get_difference_step("A's getDifference answered", {}, bot.a, true));
  steps.back().done = nullptr;  // after the close of A nothing handles it
  steps.push_back(grow_step(bot, "B grows", {"Td of A handles the close by its lifetime (H7td)"}));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 100}, {'m', 101}});
  run.check(bot.close_all(), "an instance didn't close");
  // the clean point is answered only after the gap was filled: A handled the answer of its getDifference before
  auto answer = driver.wait_response(clean, 15);
  if (is_ok(answer)) {
    auto filled = std::max(line_index_since(held_at, a.client, {"Receive the result of getDifference"}),
                           repair_index_since(held_at, a.client));
    auto reached = line_index_since(asked_at, a.client, {"Reach the clean point"});
    run.check(filled >= 0 && reached > filled, "A answered the clean point, while its gap was open (TM21, TM47)");
  }
  bot.once(run, 'm', 100);
  bot.once(run, 'm', 101);
}

// ---------------------------------------------------------------- W11: a query in flight on #0 at the pause
// the answers of setCommands are held by the fake DC, one of them in flight on S_0; the pause excludes #0: the fact
// "#0 is idle" comes only after the answer, and no new query goes to S_0, in every order
void w11(Run &run, Context &context) {
  Bot bot(run.driver, context, "w11");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.hold_queries("bots.setBotCommands");
  auto set_commands = [&](int i) {
    auto commands = vector<td_api::object_ptr<td_api::botCommand>>();
    commands.push_back(td_api::make_object<td_api::botCommand>("c" + td::to_string(i), "command", false));
    driver.send(a.client, td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands)));
  };
  for (int i = 0; i < 6; i++) {
    set_commands(i);
  }
  bool on_s0 = driver.wait(
      [&] {
        std::lock_guard<std::mutex> guard(bot.server->mutex);
        for (auto &m : bot.server->held) {
          if (m.session_id == bot.S[0]) {
            return bot.server->held.size() == 6;
          }
        }
        return false;
      },
      15);
  if (!run.check(on_s0, "no query in flight on S_0")) {
    return;
  }
  double t_exclude = 0;
  bool idle_while_held = false;
  vector<Step> steps;
  steps.push_back(action_step("exclude #0", {}, [&] {
    t_exclude = now();
    driver.send(a.client, set_option({"xfirst_main_session", 'b'}));
  }));
  // 6 new queries: a mutation, which sends to #0 again (TM11), sends one of them to #0, whatever the load of the others
  steps.push_back(action_step(
      "new queries", {"exclude #0"},
      [&] {
        for (int i = 6; i < 12; i++) {
          set_commands(i);
        }
      },
      [&] { return bot.server->answered_since("bots.setBotCommands", t_exclude) >= 6; }));
  steps.push_back(action_step("answer the held queries", {}, [&] {
    if (t_exclude != 0) {
      driver.call(a.client, td_api::make_object<td_api::getOption>("version"));  // the barrier of the updates
      idle_while_held = driver.option_true_count(a.client, "xfirst_main_session_idle", t_exclude) != 0;
    }
    bot.release_queries(true);
  }));
  if (!run.play(steps)) {
    return;
  }
  auto t_idle = driver.wait_option_true(a.client, "xfirst_main_session_idle", t_exclude, 15);
  run.check(!idle_while_held && t_idle != 0, "#0 was idle while its query was in flight, or never");
  run.check(bot.server->queries(bot.K[0], bot.S[0], t_exclude).empty(), "a new query went to S_0 (TM11)");
  run.check(bot.close_all(), "an instance didn't close");
}

// W11b: the queries of #0, which it hasn't sent yet, at the pause: A is offline, 6 queries wait in its main sessions,
// some of them in #0; the pause excludes #0 before or after A is online again: #0 gives its unsent queries to the other
// sessions (TM19), and no query goes to S_0 after the exclusion, in every order
void w11b(Run &run, Context &context) {
  Bot bot(run.driver, context, "w11b");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  std::set<uint64> sessions{bot.S[0], bot.S[1], bot.S[2]};
  bool off = set_network(driver, a, false) && driver.wait([&] { return !bot.server->any_live(sessions); }, 10);
  if (!run.check(off, "A didn't go offline")) {
    return;
  }
  auto t_queries = now();
  for (int i = 0; i < 6; i++) {
    auto commands = vector<td_api::object_ptr<td_api::botCommand>>();
    commands.push_back(td_api::make_object<td_api::botCommand>("c" + td::to_string(i), "command", false));
    driver.send(a.client, td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands)));
  }
  double t_exclude = 0;
  vector<Step> steps;
  steps.push_back(action_step("exclude #0", {}, [&] {
    t_exclude = now();
    driver.send(a.client, set_option({"xfirst_main_session", 'b'}));
  }));
  steps.push_back(action_step(
      "A online", {}, [&] { set_network(driver, a, true); },
      [&] { return t_exclude != 0 || bot.server->answered_since("bots.setBotCommands", t_queries) >= 6; }));
  if (!run.play(steps)) {
    return;
  }
  run.check(driver.wait([&] { return bot.server->answered_since("bots.setBotCommands", t_queries) >= 6; }, 15),
            "a query wasn't sent");
  run.check(driver.wait_option_true(a.client, "xfirst_main_session_idle", t_exclude, 15) != 0, "#0 was never idle");
  run.check(bot.server->queries(bot.K[0], bot.S[0], t_exclude).empty(), "a query went to S_0 after the exclusion (TM19)");
  run.check(bot.close_all(), "an instance didn't close");
}

// ---------------------------------------------------------------- W13: one message delivered by A and by B
// M130 is pushed to A after the relay, while B subscribes (H5) and while A's Session passes it to Td (H1b): A and B
// deliver it, each once, and the guard of the server removes one (by its identity; end to end: continuation_test.py)
void w13(Run &run, Context &context) {
  Bot bot(run.driver, context, "w13");
  if (!run.check(bot.start_a() && bot.relay_on() && bot.cut(), "the cut failed")) {
    return;
  }
  td::test_hold_arm("H5", 1, "");
  td::test_hold_arm("H1b", 1, "session_id " + str(bot.S[1]));
  auto m130 = bot.server->new_message(130, true);  // getDifference doesn't return it: B gets it only through the relay
  vector<Step> steps;
  steps.push_back(action_step("B starts", {}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(hold_step(run.driver, "B subscribes (H5)", {"B starts"}, "H5", "", bot.taken));
  steps.push_back(bot.authorize_step("B authorized", {"B subscribes (H5)"}, bot.b));
  steps.push_back(action_step("push M130 to A", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], m130); }));
  steps.push_back(hold_step(run.driver, "A's Session passes M130 to Td (H1b)", {"push M130 to A"}, "H1b",
                            "session_id " + str(bot.S[1]), bot.taken));
  if (!run.play(steps)) {
    return;
  }
  run.driver.wait(
      [&] {
        return run.driver.new_message_count(bot.a->client, 130) == 1 &&
               run.driver.new_message_count(bot.b->client, 130) == 1;
      },
      15);
  run.check(
      run.driver.new_message_count(bot.a->client, 130) == 1 && run.driver.new_message_count(bot.b->client, 130) == 1,
      "M130 wasn't delivered by both A and B, as the guard of the server expects");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 130);
}

// ---------------------------------------------------------------- W14: the copies are in order
// M140 is copied to the journal before B; M141 and M142 are pushed before, during or after B's subscription (H5): B
// delivers M140, M141 and M142 once each and in this order
void w14(Run &run, Context &context) {
  Bot bot(run.driver, context, "w14");
  if (!run.check(bot.start_a() && bot.relay_on() && bot.cut(), "the cut failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  // getDifference returns none of M140-M142: B gets them only through the relay
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(140, true));
  if (!run.check(driver.wait([&] { return driver.new_message_count(a.client, 140) == 1; }, 15), "A missed M140")) {
    return;
  }
  td::test_hold_arm("H5", 1, "");
  auto m141 = bot.server->new_message(141, true);
  auto m142 = bot.server->new_message(142, true);
  vector<Step> steps;
  steps.push_back(action_step("B starts", {}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(hold_step(driver, "B subscribes (H5)", {"B starts"}, "H5", "", bot.taken));
  steps.push_back(bot.authorize_step("B authorized", {"B subscribes (H5)"}, bot.b));
  steps.push_back(action_step(
      "push M141 to A", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], m141); },
      [&] { return driver.new_message_count(a.client, 141) == 1; }));
  steps.push_back(action_step(
      "push M142 to A", {"push M141 to A"}, [&] { bot.dc->push_to_session(bot.K[2], bot.S[2], m142); },
      [&] { return driver.new_message_count(a.client, 142) == 1; }));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 140}, {'m', 141}, {'m', 142}});
  driver.wait([&] { return driver.new_message_count(bot.b->client, 142) == 1; }, 15);
  vector<int64> order;
  for (auto &update : driver.received(bot.b->client)) {
    if (update.first == 'm') {
      order.push_back(update.second);
    }
  }
  run.check(order == vector<int64>{140, 141, 142}, "B didn't deliver M140, M141, M142 in order");
  run.check(bot.close_all(), "an instance didn't close");
  for (int64 id : {140, 141, 142}) {
    bot.once(run, 'm', id);
  }
}

// ---------------------------------------------------------------- W15: two bots in one process
// the bots X and Y hand over at once; the callback query Q150 is pushed to X's A, Q151 to Y's A, before or after the
// subscriptions of their next instances (H5): getDifference never returns them, so each next instance gets the copy of
// its bot only through its relay, and every relay copies only its bot's pushes (TM48)
void w15(Run &run, Context &context) {
  Bot x(run.driver, context, "w15x");
  Bot y(run.driver, context, "w15y");
  auto &driver = run.driver;
  if (!run.check(x.start_a() && x.relay_on() && x.cut() && y.start_a() && y.relay_on() && y.cut(), "a cut failed")) {
    return;
  }
  td::test_hold_arm("H5", 2, "");
  x.start_b_async(x.b, x.dir + "-b");
  y.start_b_async(y.b, y.dir + "-b");
  auto q150 = x.server->callback_query(1150);
  auto q151 = y.server->callback_query(1151);
  vector<Step> steps;
  steps.push_back(hold_step(driver, "X's B subscribes (H5)", {}, "H5", "relay " + td::to_string(x.relay_id), x.taken));
  steps.push_back(hold_step(driver, "Y's B subscribes (H5)", {}, "H5", "relay " + td::to_string(y.relay_id), y.taken));
  // the server authorizes them after their subscriptions (TDLib subscribes, when it loads the state, before)
  steps.push_back(action_step("both B authorized", {"X's B subscribes (H5)", "Y's B subscribes (H5)"}, [&] {
    driver.wait([&] { return x.is_ready(x.b) && y.is_ready(y.b); }, 15);
    driver.call(x.b->client, set_option({"xsuccessor_authorized", 'b'}));
    driver.call(y.b->client, set_option({"xsuccessor_authorized", 'b'}));
  }));
  steps.push_back(action_step(
      "push Q150 to X's A", {}, [&] { x.dc->push_to_session(x.K[1], x.S[1], q150); },
      [&] { return driver.callback_query_count(x.a->client, 1150) == 1; }));
  steps.push_back(action_step(
      "push Q151 to Y's A", {}, [&] { y.dc->push_to_session(y.K[1], y.S[1], q151); },
      [&] { return driver.callback_query_count(y.a->client, 1151) == 1; }));
  if (!run.play(steps)) {
    return;
  }
  driver.wait(
      [&] {
        return driver.callback_query_count(x.b->client, 1150) == 1 && driver.callback_query_count(y.b->client, 1151) == 1;
      },
      15);
  run.check(driver.callback_query_count(x.b->client, 1150) == 1 && driver.callback_query_count(y.b->client, 1151) == 1,
            "a next instance didn't get its bot's copy (TM48)");
  run.check(driver.callback_query_count(x.b->client, 1151) == 0 && driver.callback_query_count(y.b->client, 1150) == 0 &&
                driver.callback_query_count(x.a->client, 1151) == 0 &&
                driver.callback_query_count(y.a->client, 1150) == 0,
            "a copy reached the other bot (TM48)");
  run.check(x.close_all() && y.close_all(), "an instance didn't close");
  x.once(run, 'q', 1150);
  y.once(run, 'q', 1151);
}

// ---------------------------------------------------------------- W22: the release of #0 is held
// the release of S_0 is held (H4) while Q220 is parked on S_0 and B's #0 is created (H6): the commit waits for the
// answer, and B's #0 continues S_0 without a new session_id; Q220 reaches B once in every order
void w22(Run &run, Context &context) {
  Bot bot(run.driver, context, "w22");
  if (!run.check(bot.start_a() && bot.relay_on(), "A didn't start the relay")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  std::set<uint64> sessions{bot.S[0], bot.S[1], bot.S[2]};
  bool idle = exclude_first_session(driver, a) != 0;
  bool off = set_network(driver, a, false) && driver.wait([&] { return !bot.server->any_live(sessions); }, 10);
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));
  hold_release(driver, a, true);
  auto release = driver.send(a.client, set_option({"xrelease_first_main_session", 'b'}));
  bool held = driver.wait(
      [&] { return !lines_since(bot.log_start, a.client, {"Hold the release of the first main session"}).empty(); },
      15);
  if (!run.check(idle && off && held, "the cut before the release failed")) {
    return;
  }
  td::test_hold_arm("H6", 1, "main#0");
  auto q220 = bot.server->callback_query(1220);
  vector<Step> steps;
  steps.push_back(action_step(
      "release #0 (H4)", {}, [&] { driver.send(a.client, set_option({"xtest_hold_first_main_session_release", 'e'})); },
      [&] { return driver.has_response(release); }));
  steps.push_back(action_step("copy, A online", {"release #0 (H4)"}, [&] {
    copy_database(driver, a, bot.dir + "-b");
    set_network(driver, a, true);
  }));
  steps.push_back(action_step("B starts", {"copy, A online"}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(bot.authorize_step("B authorized", {"B starts"}, bot.b));
  steps.push_back(hold_step(driver, "B's #0 created (H6)", {"B starts"}, "H6", "main#0", bot.taken));
  steps.push_back(action_step("push Q220 to S_0", {}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], q220); }));
  if (!run.play(steps)) {
    return;
  }
  auto answer = driver.wait_response(release, 15);
  auto published = line_index_since(bot.log_start, a.client,
                                    {"Hand over session_id " + str(bot.S[0]), "released by the running instance"});
  run.check(is_ok(answer) && published >= 0 && static_cast<size_t>(published) < driver.response_log_index(release),
            "the release was answered before S_0 was published");
  bot.wait_delivered({{'q', 1220}});
  run.check(!lines_since(bot.log_start, bot.b->client, {"Continue session_id " + str(bot.S[0])}).empty() &&
                lines_since(bot.log_start, bot.b->client, {"Generate new session_id"}).empty(),
            "B's #0 didn't continue S_0");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'q', 1220);
}

// ---------------------------------------------------------------- W23: the records live by events
// W23: B's #0 is created (H6) before or after another bot synced its keys (the code, which dropped old records before):
// every auth.dropTempAuthKeys keeps K_0, and B's #0 continues S_0 without a new key and gets Q230 parked there once.
// W23b, TM18: after A's close B grows, the creation of #1 and #2 (H8) and the registrations of K_1 and K_2 with the
// watchdog (H8w) in every order; after each registration the watchdog syncs: while a continued key isn't registered
// yet, its record keeps it in the except list of auth.dropTempAuthKeys
void w23(Run &run, Context &context, bool is_growth) {
  Bot bot(run.driver, context, is_growth ? "w23b" : "w23");
  auto &driver = run.driver;
  auto keeps = [&](double since, std::initializer_list<uint64> keys) {
    for (auto &except : bot.server->drops(since)) {
      for (auto key : keys) {
        if (std::find(except.begin(), except.end(), static_cast<int64>(key)) == except.end()) {
          return false;
        }
      }
    }
    return true;
  };
  if (!is_growth) {
    if (!run.check(bot.start_a() && bot.relay_on() && bot.cut(), "the cut failed")) {
      return;
    }
    td::test_hold_arm("H6", 1, "main#0");
    bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->callback_query(1230));  // parked on the released S_0
    double t_b = 0;
    vector<Step> steps;
    steps.push_back(action_step("B starts", {}, [&] {
      t_b = now();
      bot.start_b_async(bot.b, bot.dir + "-b");
    }));
    // the clock of the table passes the former limit of 10 seconds (a hook of the test erases the records, which
    // expired by then: TM15 drops every record older than 10 seconds), and another bot starts: its watchdog syncs its
    // keys and erases the expired records of the table of every bot
    Bot other(driver, context, "w23-other");
    struct ClockShift {
      ~ClockShift() {
        td::test_shift_handed_over_clock(0);
      }
    } clock_shift;
    steps.push_back(action_step(
        "10 seconds pass, another bot syncs its keys", {},
        [&] {
          td::test_shift_handed_over_clock(11);
          other.start_a();
        },
        [&] {
          return other.a != nullptr &&
                 !lines_since(other.log_start, other.a->client, {"Start auth_dropTempAuthKeys except keys"}).empty();
        }));
    steps.push_back(bot.authorize_step("B authorized", {"B starts"}, bot.b));
    steps.push_back(hold_step(driver, "B's #0 created (H6)", {"B starts"}, "H6", "main#0", bot.taken));
    if (!run.play(steps)) {
      return;
    }
    driver.wait([&] { return bot.is_ready(bot.b); }, 15);
    run.check(keeps(t_b, {bot.K[0]}), "an auth.dropTempAuthKeys dropped K_0");
    run.check(!lines_since(bot.log_start, bot.b->client, {"Continue session_id " + str(bot.S[0])}).empty() &&
                  lines_since(bot.log_start, bot.b->client, {"Don't continue"}).empty() &&
                  bot.server->answered_since("auth.bindTempAuthKey", t_b) == 0,
              "B's #0 didn't continue S_0 with K_0");
    bot.wait_delivered({{'q', 1230}});
    run.check(bot.close_all(), "an instance didn't close");
    bot.once(run, 'q', 1230);
    return;
  }
  if (!run.check(bot.handover_until_b() && bot.close_a(), "the handover until A's close failed")) {
    return;
  }
  auto k1 = str(bot.K[1]);
  auto k2 = str(bot.K[2]);
  td::test_hold_arm("H8", -1, "main#");
  td::test_hold_arm("H8w", -1, "");
  auto t_grow = now();
  auto registration = [&](const string &name, const string &after, const string &key) {
    auto step = hold_step(driver, name, {after}, "H8w", "temp auth key " + key, bot.taken);
    auto resumed = step.done;
    auto t_release = std::make_shared<double>(0);
    auto release = step.run;
    step.run = [release, t_release] {
      *t_release = now();
      release();
    };
    // the watchdog synced after the registration: an auth.dropTempAuthKeys arrived
    step.done = [&bot, resumed, t_release] {
      return resumed() && !bot.server->drops(*t_release).empty();
    };
    return step;
  };
  vector<Step> steps;
  steps.push_back(action_step("B grows", {}, [&] { bot.grow(*bot.b); }));
  steps.push_back(hold_step(driver, "#1 created (H8)", {"B grows"}, "H8", "main#1", bot.taken));
  steps.push_back(hold_step(driver, "#2 created (H8)", {"B grows"}, "H8", "main#2", bot.taken));
  steps.push_back(registration("K_1 registered (H8w)", "#1 created (H8)", k1));
  steps.push_back(registration("K_2 registered (H8w)", "#2 created (H8)", k2));
  if (!run.play(steps)) {
    return;
  }
  run.check(keeps(t_grow, {bot.K[1], bot.K[2]}),
            "an auth.dropTempAuthKeys didn't keep the key of a continued session (TM18)");
  run.check(lines_since(bot.log_start, bot.b->client, {"Continue session_id"}).size() >= 3,
            "B didn't continue S_1 and S_2");
  run.check(bot.close_all(), "an instance didn't close");
}

// ---------------------------------------------------------------- W25: a resize and use_pfs of A in the overlap
// A changes the number of its main sessions and use_pfs, while Q250 is pushed to B's continued S_0: A never opens #0
// again, and Q250 reaches B once, in every order
void w25(Run &run, Context &context) {
  Bot bot(run.driver, context, "w25");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  auto t_overlap = now();
  auto q250 = bot.server->callback_query(1250);
  vector<Step> steps;
  steps.push_back(
      action_step("A's resize", {}, [&] { driver.call(a.client, set_option({"xreserved_main_session_count", 'e'})); }));
  steps.push_back(
      action_step("A's use_pfs", {}, [&] { driver.call(a.client, set_integer_option("xtest_session_count", 1)); }));
  steps.push_back(action_step(
      "push Q250 to S_0", {}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], q250); },
      [&] { return driver.callback_query_count(bot.b->client, 1250) == 1; }));
  if (!run.play(steps)) {
    return;
  }
  driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
  run.check(generated_sessions(bot.K[0], t_overlap).empty() &&
                lines_since(bot.log_start, a.client, {"Continue session_id " + str(bot.S[0])}).empty() &&
                bot.server->events("duplicate").empty(),
            "A opened #0 again");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'q', 1250);
}

// ---------------------------------------------------------------- more kinds of updates (as test/restart/fake_dc.cpp)
const int64 CHANNEL_ID = 1100000001;

// what the fake DC of a run answers beside Server::handle: the channel with its PTS log, updates.getChannelDifference
// (or CHANNEL_PRIVATE), messages.getMessages with a reply target, and getDifference with QTS updates
struct Extra {
  struct Post {
    int32 message_id;
    int32 pts;
  };
  vector<Post> channel_log;
  int32 channel_pts = 10;  // TDLib refuses a channel update with a PTS up to its pts_count
  bool channel_private = false;
  vector<std::pair<int32, string>> qts_log;  // qts -> the update
  int32 qts = 50;
  string reply_target;  // the message returned by messages.getMessages
};

string tl_channel(Server &server) {
  return Tl()
      .i32(0xd49f34c6)
      .i32((1u << 5) | (1u << 13))
      .i32(0)
      .i64(static_cast<uint64>(CHANNEL_ID))
      .i64(0x4321)
      .raw(tl_string("Channel"))
      .i32(0x37c1011c)
      .i32(static_cast<uint32>(server.date))
      .s;
}
// message#7600b9d3 of the channel: a post
string tl_channel_post(Server &server, int32 message_id) {
  return Tl()
      .i32(0x7600b9d3)
      .i32(1u << 14)
      .i32(0)
      .i32(static_cast<uint32>(message_id))
      .i32(0xa2a5371e)
      .i64(static_cast<uint64>(CHANNEL_ID))
      .i32(static_cast<uint32>(server.date))
      .raw(tl_string("post " + td::to_string(message_id)))
      .s;
}
// updates#74ae4240 with one update, the user and the chats
string tl_one_update(Server &server, const string &update, const vector<string> &chats = {}) {
  return Tl()
      .i32(0x74ae4240)
      .vec({update})
      .vec({tl_user(USER_ID), tl_user(USER_ID + 1)})
      .vec(chats)
      .i32(static_cast<uint32>(server.date))
      .i32(0)
      .s;
}
// a new post with the next PTS of the channel, logged for getChannelDifference; push: the push of it
string new_post(Server &server, Extra &extra, int32 message_id) {
  std::lock_guard<std::mutex> guard(server.mutex);
  extra.channel_log.push_back({message_id, ++extra.channel_pts});
  return tl_one_update(server,
                       Tl().i32(0x62ba04d9)
                           .raw(tl_channel_post(server, message_id))
                           .i32(static_cast<uint32>(extra.channel_pts))
                           .i32(1)
                           .s,
                       {tl_channel(server)});
}
// updateEditMessage#e40370a3 of the message of the user in the private chat, with the next PTS
string new_edit(Server &server, int32 message_id, int32 edit_date) {
  std::lock_guard<std::mutex> guard(server.mutex);
  server.pts_log.push_back({message_id, ++server.state_pts, true});  // getDifference doesn't return the edit
  auto message = Tl().i32(0x7600b9d3)
                     .i32(1u << 15)
                     .i32(0)
                     .i32(static_cast<uint32>(message_id))
                     .i32(0x59511722)
                     .i64(static_cast<uint64>(USER_ID))
                     .i32(static_cast<uint32>(server.date))
                     .raw(tl_string("edit " + td::to_string(edit_date)))
                     .i32(static_cast<uint32>(edit_date))
                     .s;
  return tl_one_update(server, Tl().i32(0xe40370a3).raw(message).i32(static_cast<uint32>(server.state_pts)).i32(1).s);
}
// updateBotInlineSend#12f12a07: a chosen inline result, an update without a sequence and without an identity, which
// TDLib could check
string inline_result(Server &server, int64 id, int32 seq = 0) {
  auto update = Tl().i32(0x12f12a07)
                    .i32(0)
                    .i64(static_cast<uint64>(USER_ID))
                    .raw(tl_string("query"))
                    .raw(tl_string("r" + td::to_string(id)))
                    .s;
  return tl_updates({update}, server.date, {tl_user(USER_ID)}, seq);
}
// updateMessagePoll#d64c522b: the state of a poll of two answers
string poll_state(Server &server, int64 poll_id) {
  auto text = [](const string &x) {
    return Tl().i32(0x751f3146).raw(tl_string(x)).vec({}).s;
  };
  auto answer = [&](const string &x, const string &option) {
    return Tl().i32(0x4b7d786a).i32(0).raw(text(x)).raw(tl_bytes(option)).s;
  };
  auto poll = Tl().i32(0x966e2dbf)
                  .i64(static_cast<uint64>(poll_id))
                  .i32(0)
                  .raw(text("Poll " + td::to_string(poll_id)))
                  .vec({answer("yes", "0"), answer("no", "1")})
                  .i64(0)
                  .s;
  auto results = Tl().i32(0xba7bb15e).i32(1u << 2).i32(1).s;
  return tl_one_update(server, Tl().i32(0xd64c522b).i32(1).i64(static_cast<uint64>(poll_id)).raw(poll).raw(results).s);
}
// a message of the user, which replies to another one (messageReplyHeader#1b97dd66 with reply_to_msg_id), with the next
// PTS
string new_reply(Server &server, int32 message_id, int32 reply_to) {
  std::lock_guard<std::mutex> guard(server.mutex);
  server.pts_log.push_back({message_id, ++server.state_pts, false});
  auto message = Tl().i32(0x7600b9d3)
                     .i32(1u << 3)
                     .i32(0)
                     .i32(static_cast<uint32>(message_id))
                     .i32(0x59511722)
                     .i64(static_cast<uint64>(USER_ID))
                     .i32(0x1b97dd66)
                     .i32(1u << 4)
                     .i32(static_cast<uint32>(reply_to))
                     .i32(static_cast<uint32>(server.date))
                     .raw(tl_string("reply " + td::to_string(message_id)))
                     .s;
  return tl_updates({tl_update_new_message(message, server.state_pts)}, server.date, {tl_user(USER_ID)});
}

// replaces the extra answers of the fake DC, whose threads read them under the mutex
void set_extra(Server &server, std::function<bool(FakeDc &, const WireMessage &)> extra) {
  std::lock_guard<std::mutex> guard(server.mutex);
  server.extra = std::move(extra);
}

// the extra answers of the fake DC of the bot
std::shared_ptr<Extra> add_extra(Server &server) {
  auto extra = std::make_shared<Extra>();
  auto *raw = &server;
  set_extra(server, [raw, extra](FakeDc &dc, const WireMessage &m) {
    auto &s = *raw;
    if (m.name == "updates.getChannelDifference") {
      if (extra->channel_private) {
        dc.send_result_to_session(m.session_id, m.msg_id, tl_rpc_error(400, "CHANNEL_PRIVATE"));
        return true;
      }
      int32 pts = m.int_args.empty() ? 0 : m.int_args[0];
      vector<string> posts;
      for (auto &post : extra->channel_log) {
        if (post.pts > pts) {
          posts.push_back(tl_channel_post(s, post.message_id));
        }
      }
      auto answer = extra->channel_pts > pts ? Tl().i32(0x2064674e)
                                                   .i32(3)
                                                   .i32(static_cast<uint32>(extra->channel_pts))
                                                   .i32(30)
                                                   .vec(posts)
                                                   .vec({})
                                                   .vec({tl_channel(s)})
                                                   .vec({tl_user(USER_ID)})
                                                   .s
                                             : Tl().i32(0x3e11affb).i32(3).i32(static_cast<uint32>(pts)).i32(30).s;
      dc.send_result_to_session(m.session_id, m.msg_id, answer);
      return true;
    }
    if (m.name == "messages.getMessages" && !extra->reply_target.empty()) {
      dc.send_result_to_session(
          m.session_id, m.msg_id,
          Tl().i32(0x1d73e7ea).vec({extra->reply_target}).vec({}).vec({}).vec({tl_user(USER_ID)}).s);
      return true;
    }
    if (m.name == "updates.getDifference" && !extra->qts_log.empty()) {
      int32 pts = m.int_args.empty() ? 0 : m.int_args[0];
      int32 qts = m.int_args.size() < 3 ? 0 : m.int_args[2];
      vector<string> messages;
      vector<string> others;
      for (auto &logged : s.pts_log) {
        if (logged.pts > pts && !logged.omit) {
          messages.push_back(s.message(logged.message_id));
        }
      }
      for (auto &logged : extra->qts_log) {
        if (logged.first > qts) {
          others.push_back(logged.second);
        }
      }
      auto state = tl_updates_state(s.state_pts, extra->qts, s.date);
      auto answer = s.state_pts > pts || extra->qts > qts ? Tl().i32(0x00f49ca0)
                                                                .vec(messages)
                                                                .vec({})
                                                                .vec(others)
                                                                .vec({})
                                                                .vec({tl_user(USER_ID), tl_user(USER_ID + 1)})
                                                                .raw(state)
                                                                .s
                                                          : tl_difference_empty(s.date, 1);
      dc.send_result_to_session(m.session_id, m.msg_id, answer);
      return true;
    }
    return false;
  });
  return extra;
}

size_t other_total(Bot &bot, const string &key, string &counts) {
  size_t total = 0;
  for (auto *instance : {bot.a.get(), bot.b.get(), bot.b2.get()}) {
    if (instance != nullptr) {
      auto count = bot.driver.other_count(instance->client, key);
      total += count;
      counts += " " + td::to_string(count);
    }
  }
  return total;
}
// the oracle for the other kinds: no instance delivers it twice, at least one does
void once_other(Run &run, Bot &bot, const string &key) {
  string counts;
  auto total = other_total(bot, key, counts);
  for (auto *instance : {bot.a.get(), bot.b.get(), bot.b2.get()}) {
    if (instance != nullptr) {
      run.check(bot.driver.other_count(instance->client, key) <= 1, key + " delivered twice by an instance:" + counts);
    }
  }
  run.check(total >= 1, key + " lost:" + counts);
}
void wait_other(Bot &bot, std::initializer_list<string> keys) {
  bot.driver.wait(
      [&] {
        for (auto &key : keys) {
          string counts;
          if (other_total(bot, key, counts) == 0) {
            return false;
          }
        }
        return true;
      },
      20);
}

// ---------------------------------------------------------------- W12: an edit and a channel post held at the relay
// A knows M120; its edit (getDifference doesn't return edits) and the channel post C1202 arrive in gaps (M121 and C1201
// are missing), so A holds both, while their getDifference and getChannelDifference are held; the relay starts: the
// clean point comes after both gaps are filled, in every order of the answers and of the marker (H3s), and A delivers
// the edit and C1201, C1202 once
void w12(Run &run, Context &context) {
  Bot bot(run.driver, context, "w12");
  auto extra = add_extra(*bot.server);
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(120, false));
  bot.dc->push_to_session(bot.K[2], bot.S[2], new_post(*bot.server, *extra, 1200));
  if (!run.check(driver.wait(
                     [&] {
                       return driver.new_message_count(a.client, 120) == 1 &&
                              driver.new_message_count(a.client, 1200) == 1;
                     },
                     15),
                 "A missed M120 or C1200")) {
    return;
  }
  bot.hold_queries("updates.getDifference");
  bot.server->new_message(121, false);
  bot.dc->push_to_session(bot.K[1], bot.S[1], new_edit(*bot.server, 120, bot.server->date + 1));
  vector<WireMessage> held_channel;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    extra->channel_log.push_back({1201, ++extra->channel_pts});  // C1201 is never pushed
  }
  // the fake DC holds getChannelDifference in its own list
  auto channel_held = std::make_shared<vector<WireMessage>>();
  auto previous = bot.server->extra;
  set_extra(*bot.server, [previous, channel_held](FakeDc &dc, const WireMessage &m) {
    if (m.name == "updates.getChannelDifference" && channel_held->empty()) {
      channel_held->push_back(m);
      return true;
    }
    return previous(dc, m);
  });
  bot.dc->push_to_session(bot.K[2], bot.S[2], new_post(*bot.server, *extra, 1202));
  auto channel_count = [&] {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    return channel_held->size();
  };
  if (!run.check(driver.wait([&] { return bot.held_query_count() == 1 && channel_count() == 1; }, 15),
                 "A's getDifference and getChannelDifference weren't held")) {
    return;
  }
  td::test_hold_arm("H3s", 1, ":main");
  uint64 relay = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "relay on", {}, [&] { relay = driver.send(a.client, set_option({"xrelay_updates", 'b'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Relay updates of the bot; wait for "}).empty(); }));
  steps.push_back(hold_step(driver, "marker sent", {"relay on"}, "H3s", ":main", bot.taken));
  steps.push_back(bot.get_difference_step("getDifference answered", {}, bot.a, true));
  steps.push_back(action_step(
      "getChannelDifference answered", {},
      [&] {
        WireMessage m;
        {
          std::lock_guard<std::mutex> guard(bot.server->mutex);
          m = channel_held->back();
          channel_held->push_back(m);  // the next ones aren't held
        }
        bot.server->handle(*bot.dc, m);
      },
      [&] { return driver.new_message_count(a.client, 1202) == 1; }));
  if (!run.play(steps)) {
    return;
  }
  auto clean = driver.wait_response(relay, 15);
  run.check(is_ok(clean), "xrelay_updates: " + describe(clean));
  run.check(clean_after_marker(steps, bot.log_start, a.client),
            "the clean point came before the held relay marker (TM22)");
  run.check(lines_since(bot.log_start, a.client, {"Cancel"}).empty(), "a cancel");
  driver.wait([&] { return driver.other_count(a.client, "e120") == 1; }, 15);
  run.check(driver.other_count(a.client, "e120") == 1 && driver.new_message_count(a.client, 1201) == 1 &&
                driver.new_message_count(a.client, 1202) == 1 && driver.new_message_count(a.client, 121) == 1,
            "A didn't deliver the edit, M121, C1201 and C1202 before the clean point");
  driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  run.check(bot.close_all(), "an instance didn't close");
  for (int64 id : {121, 1201, 1202}) {
    bot.once(run, 'm', id);
  }
  once_other(run, bot, "e120");
}

// ---------------------------------------------------------------- W16: a strict server refuses the continued #0
// Q160 is parked on the released S_0; the server refuses S_0 with bad_msg_notification 17 before or after B starts and
// before B's #0 is created (H6): B's #0 continues S_0, fails and opens a new session_id; Q160 is delivered at most
// once, and if not, the line about the failed continued session counts it as unacknowledged (the logged risk of a loss)
void w16(Run &run, Context &context) {
  Bot bot(run.driver, context, "w16");
  bot.use_real_key_rules();
  if (!run.check(bot.start_a() && bot.relay_on() && bot.cut(), "the cut failed")) {
    return;
  }
  auto &driver = run.driver;
  bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->callback_query(1160));
  td::test_hold_arm("H6", 1, "main#0");
  vector<Step> steps;
  steps.push_back(action_step("the server refuses S_0", {}, [&] { bot.dc->reject_session(bot.K[0], bot.S[0], 17); }));
  steps.push_back(action_step("B starts", {}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); }));
  steps.push_back(bot.authorize_step("B authorized", {"B starts"}, bot.b));
  // the server refuses the continuation, before B's #0 attaches S_0
  steps.push_back(
      hold_step(driver, "B's #0 created (H6)", {"B starts", "the server refuses S_0"}, "H6", "main#0", bot.taken));
  if (!run.play(steps)) {
    return;
  }
  bool failed = driver.wait(
      [&] {
        return !lines_since(bot.log_start, bot.b->client, {"Close continued main session_id " + str(bot.S[0])})
                    .empty() &&
               !lines_since(bot.log_start, bot.b->client, {"Generate new session_id"}).empty();
      },
      20);
  run.check(failed, "B's continued S_0 didn't fail and open a new session_id");
  run.check(bot.server->has_key(bot.K[0]),
            "auth.dropTempAuthKeys dropped the key of the failed session, which the new one uses");
  run.check(bot.close_all(), "an instance didn't close");
  run.check(bot.count(bot.b.get(), 'q', 1160) + bot.count(bot.a.get(), 'q', 1160) <= 1, "Q160 delivered twice");
}

// ---------------------------------------------------------------- W17: the server forgot a continued session
// after A's close M170 is pushed to S_1 before or after the server forgets S_1, and before or after B's #1 (H8) is
// created: B's #1 gets new_session_created ("created anew"), runs getDifference and delivers M170 once. B grows, when
// no getDifference of it runs, so the getDifference, which brings M170, has only the two causes of a continued session,
// which the server forgot: the
// updatesTooLong of new_session_created (vanilla TDLib) and the one forced after the continuation of a session of a
// closed instance (td-patch 0008); TM50 removes both, TM50a only the first
void w17(Run &run, Context &context) {
  Bot bot(run.driver, context, "w17");
  if (!run.check(bot.handover_until_b() && bot.close_a(), "the handover until A's close failed")) {
    return;
  }
  auto &driver = run.driver;
  auto m170 = bot.server->new_message(170, false);
  if (!run.check(driver.wait([&] { return bot.runs_no_get_difference(*bot.b); }, 15),
                 "a getDifference of B didn't end")) {
    return;
  }
  td::test_hold_arm("H8", 1, "main#1");
  vector<Step> steps;
  steps.push_back(action_step("push M170 to S_1", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], m170); }));
  steps.push_back(action_step("the server forgets S_1", {}, [&] { bot.dc->forget_session(bot.K[1], bot.S[1]); }));
  steps.push_back(action_step("B grows", {}, [&] { bot.grow(*bot.b); }));
  steps.push_back(hold_step(driver, "#1 created (H8)", {"B grows"}, "H8", "main#1", bot.taken));
  steps.back().after.push_back("the server forgets S_1");
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 170}});
  run.check(!lines_since(bot.log_start, bot.b->client, {"Continue session_id " + str(bot.S[1])}).empty(),
            "B's #1 didn't continue S_1");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 170);
}

// ---------------------------------------------------------------- W18: updates without an identity at A's close
// W18: A receives the chosen inline result I180 on S_1 and the poll state P181 on S_2 after the relay started, and its
// acknowledgements are held (H9), so the fake DC keeps them; A closes, and B's continued S_1 and S_2 get them again:
// B drops the repeats (the seeded sessions), so every instance delivers each once, before or after A's close
void w18(Run &run, Context &context) {
  Bot bot(run.driver, context, "w18");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.dc->hold_acks(true);
  auto i180 = inline_result(*bot.server, 180);
  auto p181 = poll_state(*bot.server, 181);
  vector<Step> steps;
  steps.push_back(action_step(
      "push I180 to A's S_1", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], i180); },
      [&] { return driver.other_count(a.client, "ir180") == 1 || a.closed; }));
  steps.push_back(action_step(
      "push P181 to A's S_2", {}, [&] { bot.dc->push_to_session(bot.K[2], bot.S[2], p181); },
      [&] { return driver.other_count(a.client, "p181") == 1 || a.closed; }));
  steps.push_back(action_step("close A", {}, [&] { bot.close_async(a); }));
  steps.push_back(grow_step(bot, "B grows", {"close A"}));
  if (!run.play(steps)) {
    return;
  }
  wait_other(bot, {"ir180", "p181"});
  run.check(bot.close_all(), "an instance didn't close");
  once_other(run, bot, "ir180");
  once_other(run, bot, "p181");
}

// W18b: about 100 callback queries, which A received on #0 before the pause and didn't acknowledge, and a message,
// are kept by the fake DC for S_0; B's #0 continues S_0 (H6) before or after the release is answered (H4 ends) and the
// re-send (H9), and Q183 is pushed to S_0 at any point: B drops every repeat by its msg_id (seeded from A's session),
// so each is delivered once
void w18b(Run &run, Context &context) {
  Bot bot(run.driver, context, "w18b");
  if (!run.check(bot.start_a() && bot.relay_on(), "A didn't start the relay")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.dc->hold_acks(true);
  for (int i = 0; i < 100; i++) {
    bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->callback_query(18000 + i));
  }
  bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->new_message(182, false));
  bool got = driver.wait(
      [&] { return driver.callback_query_count(a.client, 18099) == 1 && driver.new_message_count(a.client, 182) == 1; },
      15);
  std::set<uint64> sessions{bot.S[0], bot.S[1], bot.S[2]};
  bool idle = exclude_first_session(driver, a) != 0;
  bool off = set_network(driver, a, false) && driver.wait([&] { return !bot.server->any_live(sessions); }, 10);
  driver.call(a.client, set_option({"xkeep_temp_auth_keys", 'b'}));
  driver.call(a.client, set_option({"xinvoke_without_updates", 'b'}));
  hold_release(driver, a, true);
  auto release = driver.send(a.client, set_option({"xrelease_first_main_session", 'b'}));
  bool held = driver.wait(
      [&] { return !lines_since(bot.log_start, a.client, {"Hold the release of the first main session"}).empty(); },
      15);
  if (!run.check(got && idle && off && held, "A didn't receive the queries on S_0 or the cut failed")) {
    return;
  }
  td::test_hold_arm("H6", 1, "main#0");
  bot.dc->hold_resends(true);
  vector<Step> steps;
  steps.push_back(action_step(
      "release #0 (H4)", {}, [&] { driver.send(a.client, set_option({"xtest_hold_first_main_session_release", 'e'})); },
      [&] { return driver.has_response(release); }));
  steps.push_back(action_step("copy, A online, B starts", {"release #0 (H4)"}, [&] {
    copy_database(driver, a, bot.dir + "-b");
    set_network(driver, a, true);
    bot.start_b_async(bot.b, bot.dir + "-b");
  }));
  steps.push_back(bot.authorize_step("B authorized", {"copy, A online, B starts"}, bot.b));
  steps.push_back(hold_step(driver, "B's #0 created (H6)", {"copy, A online, B starts"}, "H6", "main#0", bot.taken));
  steps.push_back(resend_step(bot, "re-send of S_0 to B (H9)", {"B's #0 created (H6)"}));
  auto q183 = bot.server->callback_query(1183);
  steps.push_back(action_step("push Q183 to S_0", {}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], q183); }));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'q', 1183}});
  driver.wait([&] { return bot.is_ready(bot.b); }, 15);
  // the fact, that B handled the re-sent container: the line about the repeats, which its S_0 dropped, at its close
  run.check(bot.close_all(), "an instance didn't close");
  for (int i = 0; i < 100; i++) {
    bot.once(run, 'q', 18000 + i);
  }
  bot.once(run, 'm', 182);
  bot.once(run, 'q', 1183);
}

// ---------------------------------------------------------------- W19: an update without an identity on two routes
// the server routes the chosen inline result I190 to A's S_1 and to B's S_0 (the dual routing of the overlap): each
// instance delivers it at most once; two deliveries are the documented residue R4 (K3), which the server's guard can't
// remove; the count is printed. The server authorizes B before, between or after the pushes: until then B copies its
// own pushes for a second attempt, but never takes them back (TM51), so B delivers I190 at most twice (its own push and
// A's copy)
void w19(Run &run, Context &context) {
  Bot bot(run.driver, context, "w19");
  if (!run.check(bot.handover_until_b(false), "the handover until B failed")) {
    return;
  }
  auto &driver = run.driver;
  auto i190 = inline_result(*bot.server, 190);
  vector<Step> steps;
  steps.push_back(action_step(
      "push I190 to A's S_1", {}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], i190); },
      [&] { return driver.other_count(bot.a->client, "ir190") == 1; }));
  steps.push_back(action_step(
      "push I190 to B's S_0", {}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], i190); },
      [&] { return driver.other_count(bot.b->client, "ir190") >= 1; }));
  steps.push_back(bot.authorize_step("B authorized", {}, bot.b));
  if (!run.play(steps)) {
    return;
  }
  run.check(bot.close_all(), "an instance didn't close");
  string counts;
  auto total = other_total(bot, "ir190", counts);
  run.check(total >= 1 && total <= 3, "I190:" + counts);
  run.check(driver.other_count(bot.a->client, "ir190") <= 1, "A delivered I190 twice");
  run.check(driver.other_count(bot.b->client, "ir190") <= 2, "B delivered I190 more than twice (TM51)");
  std::printf("    W19: I190 delivered%s (A, B): the residue R4 is %d\n", counts.c_str(), static_cast<int>(total) - 1);
}

// ---------------------------------------------------------------- W20: the channel becomes private in the pause
// A holds C2002 in a channel gap (C2001 is missing) at the start of the relay; getChannelDifference answers
// CHANNEL_PRIVATE: the pending update of C2002 is removed with the warning of td-patch 0008 (report 6.6: the removal is
// in the log; vanilla TDLib logs it only at verbosity 3; TM43), the clean point comes, in every order of the answer and
// of the marker (H3s), and no post is delivered twice
void w20(Run &run, Context &context) {
  Bot bot(run.driver, context, "w20");
  auto extra = add_extra(*bot.server);
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.dc->push_to_session(bot.K[2], bot.S[2], new_post(*bot.server, *extra, 2000));
  if (!run.check(driver.wait([&] { return driver.new_message_count(a.client, 2000) == 1; }, 15), "A missed C2000")) {
    return;
  }
  auto channel_held = std::make_shared<vector<WireMessage>>();
  auto previous = bot.server->extra;
  set_extra(*bot.server, [previous, channel_held](FakeDc &dc, const WireMessage &m) {
    if (m.name == "updates.getChannelDifference" && channel_held->empty()) {
      channel_held->push_back(m);
      return true;
    }
    return previous(dc, m);
  });
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    extra->channel_log.push_back({2001, ++extra->channel_pts});
  }
  bot.dc->push_to_session(bot.K[2], bot.S[2], new_post(*bot.server, *extra, 2002));
  if (!run.check(driver.wait(
                     [&] {
                       std::lock_guard<std::mutex> guard(bot.server->mutex);
                       return channel_held->size() == 1;
                     },
                     15),
                 "A's getChannelDifference wasn't held")) {
    return;
  }
  td::test_hold_arm("H3s", 1, ":main");
  uint64 relay = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "relay on", {}, [&] { relay = driver.send(a.client, set_option({"xrelay_updates", 'b'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Relay updates of the bot; wait for "}).empty(); }));
  steps.push_back(hold_step(driver, "marker sent", {"relay on"}, "H3s", ":main", bot.taken));
  steps.push_back(action_step("getChannelDifference answers CHANNEL_PRIVATE", {}, [&] {
    WireMessage m;
    {
      std::lock_guard<std::mutex> guard(bot.server->mutex);
      extra->channel_private = true;
      m = channel_held->back();
      channel_held->push_back(m);
    }
    bot.server->handle(*bot.dc, m);
  }));
  if (!run.play(steps)) {
    return;
  }
  auto clean = driver.wait_response(relay, 15);
  run.check(is_ok(clean), "xrelay_updates: " + describe(clean));
  run.check(clean_after_marker(steps, bot.log_start, a.client),
            "the clean point came before the held relay marker (TM22)");
  run.check(!lines_since(bot.log_start, a.client,
                         {"Drop postponed update ", " of server message 2002 in chat ", ", which the bot can't access"})
                 .empty(),
            "the pending update of C2002 wasn't removed with a line after CHANNEL_PRIVATE (P4)");
  driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  run.check(bot.close_all(), "an instance didn't close");
  run.check(driver.new_message_count(a.client, 2001) <= 1 && driver.new_message_count(a.client, 2002) <= 1,
            "a post delivered twice");
}

// ---------------------------------------------------------------- W21: a callback query postponed during getDifference
// A runs getDifference for a gap of two PTS, which no repair of one PTS fills (held); the callback query Q212 in a
// container with seq 0 arrives during it and is postponed; the relay starts: in every order of the push, the answer and
// the marker (H3s), the clean point comes after the getDifference, and Q212, M209, M210, M211 are delivered once
void w21(Run &run, Context &context) {
  Bot bot(run.driver, context, "w21");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.hold_queries("updates.getDifference");
  bot.server->new_message(209, false);
  bot.server->new_message(210, false);
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(211, false));
  if (!run.check(driver.wait([&] { return bot.held_query_count() == 1; }, 15), "A's getDifference wasn't held")) {
    return;
  }
  td::test_hold_arm("H3s", 1, ":main");
  auto q212 = bot.server->callback_query(1212);
  uint64 relay = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "relay on", {}, [&] { relay = driver.send(a.client, set_option({"xrelay_updates", 'b'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Relay updates of the bot; wait for "}).empty(); }));
  steps.push_back(hold_step(driver, "marker sent", {"relay on"}, "H3s", ":main", bot.taken));
  steps.push_back(action_step("push Q212 to S_2", {}, [&] { bot.dc->push_to_session(bot.K[2], bot.S[2], q212); }));
  steps.push_back(bot.get_difference_step("getDifference answered", {}, bot.a, true));
  if (!run.play(steps)) {
    return;
  }
  auto clean = driver.wait_response(relay, 15);
  run.check(is_ok(clean), "xrelay_updates: " + describe(clean));
  run.check(clean_after_marker(steps, bot.log_start, a.client),
            "the clean point came before the held relay marker (TM22)");
  auto result = line_index_since(bot.log_start, a.client, {"Receive the result of getDifference"});
  auto reached = line_index_since(bot.log_start, a.client, {"Reach the clean point"});
  run.check(result >= 0 && reached > result, "the clean point wasn't reached after the getDifference");
  bot.wait_delivered({{'q', 1212}, {'m', 209}, {'m', 210}, {'m', 211}});
  driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'q', 1212);
  bot.once(run, 'm', 209);
  bot.once(run, 'm', 210);
  bot.once(run, 'm', 211);
}

// ---------------------------------------------------------------- W24: a reply target loaded by B (P7)
// A closes, while its S_1 is held open (H7s); R240 is pushed to S_1 and copied to B (or, if S_1 has no connection
// anymore, re-sent to B's continued S_1, when B grows), while B receives S241, which replies to R240, and loads R240 as
// its reply target (messages.getMessages): in every order B delivers R240 once, although it has the message already
void w24(Run &run, Context &context) {
  Bot bot(run.driver, context, "w24");
  auto extra = add_extra(*bot.server);
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  auto &b = *bot.b;
  auto r240 = bot.server->new_message(240, true);  // getDifference doesn't return it: B gets it only through the relay
  extra->reply_target = bot.server->message(240);
  auto s241 = new_reply(*bot.server, 241, 240);
  td::test_hold_arm("H7s", 1, "session_id " + str(bot.S[1]));
  uint64 load = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "close A", {}, [&] { bot.close_async(a); },
      [&] { return !lines_since(bot.log_start, a.client, {"Close Td in state"}).empty(); }));
  steps.push_back(
      action_step("push R240 to A's S_1", {"close A"}, [&] { bot.dc->push_to_session(bot.K[1], bot.S[1], r240); }));
  steps.push_back(hold_step(driver, "S_1 of A closes (H7s)", {"push R240 to A's S_1"}, "H7s",
                            "session_id " + str(bot.S[1]), bot.taken));
  // a push, which reached S_1 without a connection, is re-sent to B's continued S_1
  steps.push_back(grow_step(bot, "B grows", {"S_1 of A closes (H7s)"}));
  steps.push_back(action_step(
      "push S241 to B's S_0", {}, [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], s241); },
      [&] { return driver.new_message_count(b.client, 241) == 1; }));
  steps.push_back(action_step(
      "B loads R240 as the reply target of S241", {"push S241 to B's S_0"},
      [&] {
        load = driver.send(b.client,
                           td_api::make_object<td_api::getRepliedMessage>(USER_ID, static_cast<int64>(241) << 20));
      },
      [&] { return driver.has_response(load); }));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 240}});
  driver.wait([&] { return bot.count(bot.b.get(), 'm', 240) == 1; }, 15);
  run.check(bot.count(bot.b.get(), 'm', 240) == 1, "B didn't deliver R240, which it loaded as a reply target");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 240);
  bot.once(run, 'm', 241);
}

// ---------------------------------------------------------------- W26: a QTS update held at the relay
// A holds the bot-stopped update of user 2 (QTS 52) in a QTS gap (QTS 51, user 1, is missing), whose getDifference is
// held; Td of A handles its close (H7td) before or after the answer; B gets the copy, fills the gap with getDifference
// by QTS and delivers both once: it skips the copy of QTS 52, which it applied from the difference (TM52)
void w26(Run &run, Context &context) {
  Bot bot(run.driver, context, "w26");
  auto extra = add_extra(*bot.server);
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &a = *bot.a;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->hold_sessions = {bot.S[1], bot.S[2]};
    extra->qts_log.push_back({51, tl_update_bot_stopped(USER_ID, bot.server->date, 51)});
    extra->qts_log.push_back({52, tl_update_bot_stopped(USER_ID + 1, bot.server->date, 52)});
    extra->qts = 52;
  }
  bot.hold_queries("updates.getDifference");
  bot.dc->push_to_session(bot.K[1], bot.S[1], tl_one_update(*bot.server, extra->qts_log[1].second));
  if (!run.check(run.driver.wait([&] { return bot.held_query_count() == 1; }, 15), "A's getDifference wasn't held") ||
      !run.check(hold_close(bot, a), "Td of A didn't hold td_api::close (H7td)")) {
    return;
  }
  vector<Step> steps;
  steps.push_back(close_step(bot, "Td of A handles the close (H7td)", {}));
  steps.push_back(bot.get_difference_step("A's getDifference answered", {}, bot.a, true));
  steps.back().done = nullptr;
  steps.push_back(grow_step(bot, "B grows", {"Td of A handles the close (H7td)"}));
  if (!run.play(steps)) {
    return;
  }
  wait_other(bot, {"s" + td::to_string(USER_ID), "s" + td::to_string(USER_ID + 1)});
  run.check(bot.close_all(), "an instance didn't close");
  once_other(run, bot, "s" + td::to_string(USER_ID));
  once_other(run, bot, "s" + td::to_string(USER_ID + 1));
}

// ---------------------------------------------------------------- W26b: a QTS update fetched again before authorization
// B isn't authorized yet: it requests every getDifference from the QTS of the cut state (td-patch 0008), so that a
// second attempt of it would get again what it never delivered. The bot-stopped update of user 2 (QTS 52) comes to B's
// S_0 in a QTS gap (QTS 51 of user 1 is missing); the getDifference, which the fake DC holds, brings both; then M263
// comes after a PTS gap of two (M261, M262: no repair of one PTS of td-patch 0005), and the next getDifference brings
// QTS 51 and 52 again. The server authorizes B in every
// order, also while that getDifference is held: B delivers each update once, because it skips the updates with QTS,
// which it applied before (TM40 restores the code before)
void w26b(Run &run, Context &context) {
  Bot bot(run.driver, context, "w26b");
  auto extra = add_extra(*bot.server);
  if (!run.check(bot.handover_until_b(false), "the handover until B failed")) {
    return;
  }
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    extra->qts_log.push_back({51, tl_update_bot_stopped(USER_ID, bot.server->date, 51)});
    extra->qts_log.push_back({52, tl_update_bot_stopped(USER_ID + 1, bot.server->date, 52)});
    extra->qts = 52;
  }
  bot.hold_queries("updates.getDifference");
  vector<Step> steps;
  steps.push_back(action_step("push QTS 52 to S_0", {}, [&] {
    bot.dc->push_to_session(bot.K[0], bot.S[0], tl_one_update(*bot.server, extra->qts_log[1].second));
  }));
  steps.push_back(bot.get_difference_step("B's getDifference answered", {"push QTS 52 to S_0"}, bot.b, false));
  steps.push_back(action_step("push M263 after a PTS gap", {"B's getDifference answered"}, [&] {
    bot.server->new_message(261, false);
    bot.server->new_message(262, false);
    bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->new_message(263, false));
  }));
  steps.push_back(bot.get_difference_step("B's next getDifference answered", {"push M263 after a PTS gap"}, bot.b, true));
  steps.push_back(bot.authorize_step("B authorized", {}, bot.b));
  if (!run.play(steps)) {
    return;
  }
  bot.wait_delivered({{'m', 261}, {'m', 262}, {'m', 263}});
  wait_other(bot, {"s" + td::to_string(USER_ID), "s" + td::to_string(USER_ID + 1)});
  run.check(bot.close_all(), "an instance didn't close");
  once_other(run, bot, "s" + td::to_string(USER_ID));
  once_other(run, bot, "s" + td::to_string(USER_ID + 1));
  for (int32 id = 261; id <= 263; id++) {
    bot.once(run, 'm', id);
  }
}

// ---------------------------------------------------------------- W30: PTS of a channel of a failed next instance
// A knows the channel with C3000. After the cut the post C3001 is never pushed; C3002 comes to B's S_0 in a channel
// gap, so that B gets both by its getChannelDifference, and B fails, unauthorized (its Client never delivers them).
// The second attempt B' opens the same database, as the server creates it (ClientManager::on_closed), and takes B's copy
// of C3002 from the journal: B' must start from PTS of the channel of the cut state and get C3001 by its own
// getChannelDifference, because B saves PTS of a channel beyond the cut state only when it is authorized, as the common
// PTS and QTS (review of round 3, L1; TM54 saves it, as before: C3001 reaches no instance). So does the date: B's first
// getDifference receives a later one, and B' requests its first getDifference with the date of the cut state (TM54b
// saves it). The server authorizes B' before or after the answer of this getChannelDifference, which the fake DC holds.
// The authorization saves, what B' kept until then: a cold start C on the database of B', after every instance was
// closed, delivers neither post again (TM67: the kept PTS of the channel isn't saved; killed, when B' got the answer
// before), and its first getDifference has the date, which B' received (TM68: the kept date isn't saved)
void w30(Run &run, Context &context) {
  Bot bot(run.driver, context, "w30");
  auto extra = add_extra(*bot.server);
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  bot.dc->push_to_session(bot.K[1], bot.S[1], new_post(*bot.server, *extra, 3000));
  if (!run.check(driver.wait([&] { return driver.new_message_count(bot.a->client, 3000) == 1; }, 15),
                 "A missed C3000") ||
      !run.check(bot.relay_on() && bot.cut(), "the cut failed")) {
    return;
  }
  int32 cut_date = 0;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    extra->channel_log.push_back({3001, ++extra->channel_pts});  // C3001 is never pushed
    cut_date = bot.server->date;
    bot.server->date += 100;
  }
  // the dates of the getDifferences of B and B' in their order: only they use the key of #0 after the cut
  auto dates = std::make_shared<vector<int32>>();
  size_t b2_first = 0;
  // the first getChannelDifference of B' is held in its own list
  auto need_hold = std::make_shared<bool>(false);
  auto channel_held = std::make_shared<vector<WireMessage>>();
  auto previous = bot.server->extra;
  set_extra(*bot.server, [previous, dates, need_hold, channel_held, k0 = bot.K[0]](FakeDc &dc, const WireMessage &m) {
    if (m.name == "updates.getDifference" && m.key_id == k0 && m.int_args.size() >= 2) {
      dates->push_back(m.int_args[1]);
    }
    if (m.name == "updates.getChannelDifference" && *need_hold) {
      *need_hold = false;
      channel_held->push_back(m);
      return true;
    }
    return previous(dc, m);
  });
  vector<Step> steps;
  steps.push_back(action_step(
      "B starts", {}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); },
      [&] { return bot.is_ready(bot.b) && bot.subscribed(bot.b); }));
  // B's own push: B copies it to the journal for a second attempt (K2) and fills the gap by getChannelDifference
  steps.push_back(action_step(
      "push C3002 to B's S_0", {"B starts"},
      [&] { bot.dc->push_to_session(bot.K[0], bot.S[0], new_post(*bot.server, *extra, 3002)); },
      [&] {
        return driver.new_message_count(bot.b->client, 3001) == 1 && driver.new_message_count(bot.b->client, 3002) == 1;
      }));
  steps.push_back(action_step(
      "B fails", {"push C3002 to B's S_0"}, [&] { bot.close_async(*bot.b); }, [&] { return bot.is_closed(bot.b); }));
  steps.push_back(action_step(
      "B' starts", {"B fails"},
      [&] {
        {
          std::lock_guard<std::mutex> guard(bot.server->mutex);
          b2_first = dates->size();
          *need_hold = true;
        }
        bot.start_b_async(bot.b2, bot.dir + "-b");
      },
      [&] {  // the first getDifference brought the date
        return bot.is_ready(bot.b2) && bot.subscribed(bot.b2) &&
               !lines_since(bot.log_start, bot.b2->client, {"Receive the result of getDifference #"}).empty();
      }));
  steps.push_back(action_step(
      "getChannelDifference of B' answered", {"B' starts"},
      [&] {
        vector<WireMessage> held;
        {
          std::lock_guard<std::mutex> guard(bot.server->mutex);
          held = *channel_held;
        }
        for (auto &m : held) {
          bot.server->handle(*bot.dc, m);
        }
      },
      [&] { return driver.new_message_count(bot.b2->client, 3002) == 1; }));
  steps.back().reached = [&] {
    if (driver.new_message_count(bot.b2->client, 3002) == 1) {
      return true;  // without a gap, so there is nothing to answer (TM54)
    }
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    return !channel_held->empty();
  };
  steps.push_back(bot.authorize_step("B' authorized", {"B' starts"}, bot.b2));
  if (!run.play(steps)) {
    return;
  }
  driver.wait([&] { return driver.new_message_count(bot.b2->client, 3001) == 1; }, 15);
  run.check(driver.new_message_count(bot.b2->client, 3001) == 1,
            "B' didn't deliver C3001, which the failed B got only by its getChannelDifference (TM54)");
  run.check(driver.new_message_count(bot.b2->client, 3002) == 1, "B' didn't deliver B's copy of C3002");
  int32 b_date = 0;
  int32 b2_date = 0;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    b_date = dates->empty() ? 0 : dates->back();
    b2_date = dates->size() > b2_first ? (*dates)[b2_first] : 0;
  }
  run.check(b2_first > 0 && b2_date == cut_date,
            "B' requested its first getDifference with the date " + td::to_string(b2_date) +
                " instead of the date of the cut state " + td::to_string(cut_date) + " (TM54b); B's last one: " +
                td::to_string(b_date));
  run.check(bot.close_all(), "an instance didn't close");
  for (int32 id : {3001, 3002}) {
    bot.once(run, 'm', id);
  }
  // a cold start on the state, which B' saved at its authorization; only C sends queries now
  auto c_dates = std::make_shared<vector<int32>>();
  int32 last_date = 0;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    last_date = bot.server->date;
  }
  set_extra(*bot.server, [previous, c_dates](FakeDc &dc, const WireMessage &m) {
    if (m.name == "updates.getDifference" && m.int_args.size() >= 2) {
      c_dates->push_back(m.int_args[1]);
    }
    return previous(dc, m);
  });
  auto c = open_instance(driver, *bot.server, bot.dir + "-b", false, start_options(false, true), bot.bot);
  auto c_date = [&] {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    return c_dates->empty() ? 0 : c_dates->front();
  };
  if (run.check(c->ready && driver.wait([&] { return !opened_sessions(bot.K[1], c->start).empty(); }, 15),
                "C didn't start") &&
      run.check(driver.wait([&] { return c_date() != 0; }, 15), "C didn't request a getDifference")) {
    // C3003 has the next PTS, so that it reaches C without a gap, if C knows PTS of B'
    bot.dc->push_to_session(bot.K[1], first_of(opened_sessions(bot.K[1], c->start)),
                            new_post(*bot.server, *extra, 3003));
    run.check(driver.wait([&] { return driver.new_message_count(c->client, 3003) == 1; }, 15),
              "C didn't deliver C3003");
    run.check(c_date() == last_date, "C requested its first getDifference with the date " + td::to_string(c_date()) +
                                         " instead of the date " + td::to_string(last_date) +
                                         ", which B' received before its authorization (TM68)");
  }
  run.check(close_instance(driver, *c), "C didn't close");
  for (int32 id : {3001, 3002}) {
    run.check(driver.new_message_count(c->client, id) == 0,
              "C delivered C" + td::to_string(id) + " again: PTS of the channel wasn't saved (TM67)");
  }
}

// ---------------------------------------------------------------- W29: a broken journal of the relay after the commit
// The journal of the relay of A keeps at most 1 byte (the test option xtest_relay_journal_bytes of handover/0090), so
// it is empty at the release of #0, and after the cut it doesn't keep the copy of M290, which A receives on S_1 before
// B exists: the journal is broken. The check of A before its close (xrelay_updates again, Client::check_retired_close)
// fails with the error 409, so that the server keeps A, also after B subscribed, until B is authorized; then it is
// answered at the clean point, and M290 is delivered once, by A (report RC2, 4.8 row 8; TM41 and TM42)
void w29(Run &run, Context &context) {
  Bot bot(run.driver, context, "w29");
  auto &driver = run.driver;
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &a = *bot.a;
  driver.call(a.client, set_option({"xtest_relay_journal_bytes", 'i', 1}));
  if (!run.check(bot.relay_on() && bot.cut(), "the relay or the cut of A failed")) {
    return;
  }
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(290, false));
  bool got = driver.wait([&] { return driver.new_message_count(a.client, 290) == 1; }, 15);
  bool full = driver.wait(
      [&] { return !lines_since(bot.log_start, a.client, {"The journal of the relay of updates of the bot is full"}).empty(); },
      15);
  if (!run.check(got && full, "A didn't deliver M290 or its journal didn't drop its copy")) {
    return;
  }
  auto is_broken = [](const td_api::object_ptr<td_api::Object> &result) {
    return result != nullptr && result->get_id() == td_api::error::ID &&
           static_cast<const td_api::error &>(*result).code_ == 409;
  };
  auto check = driver.call(a.client, set_option({"xrelay_updates", 'b'}), 15);
  run.check(is_broken(check), "the check of A before its close with a broken journal before B: " + describe(check));
  bot.start_b_async(bot.b, bot.dir + "-b");
  run.check(driver.wait([&] { return bot.is_ready(bot.b) && bot.subscribed(bot.b); }, 15), "B didn't subscribe");
  check = driver.call(a.client, set_option({"xrelay_updates", 'b'}), 15);
  run.check(is_broken(check),
            "the check of A before its close with a broken journal after B's subscription: " + describe(check));
  run.check(is_ok(driver.call(bot.b->client, set_option({"xsuccessor_authorized", 'b'}))), "B wasn't authorized");
  check = driver.call(a.client, set_option({"xrelay_updates", 'b'}), 15);
  run.check(is_ok(check), "the check of A before its close after B's authorization: " + describe(check));
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 290);
}

// ---------------------------------------------------------------- W27: a cold restart
// A delivers M270 and closes; A2 starts with its database (no handover); the server pushes M270 again with its old
// PTS before or after A2's first getDifference is answered: A2 doesn't deliver it
void w27(Run &run, Context &context) {
  Bot bot(run.driver, context, "w27");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto m270 = bot.server->new_message(270, false);
  bot.dc->push_to_session(bot.K[1], bot.S[1], m270);
  bool got = driver.wait([&] { return driver.new_message_count(bot.a->client, 270) == 1; }, 15);
  if (!run.check(got && bot.close_a(), "A didn't deliver M270 or close")) {
    return;
  }
  bot.hold_queries("updates.getDifference");
  bot.b = open_instance(driver, *bot.server, bot.dir + "-a", false, start_options(false, true), bot.bot);
  if (!run.check(bot.b->ready, "A2 didn't start")) {
    return;
  }
  auto t_b = bot.b->start;
  vector<Step> steps;
  steps.push_back(bot.get_difference_step("A2's first getDifference answered", {}, bot.b, true));
  steps.push_back(action_step("push M270 again", {}, [&] {
    driver.wait([&] { return !opened_sessions(bot.K[2], t_b).empty(); }, 15);
    bot.dc->push_to_session(bot.K[2], first_of(opened_sessions(bot.K[2], t_b)), m270);
  }));
  if (!run.play(steps)) {
    return;
  }
  driver.call(bot.b->client, td_api::make_object<td_api::getOption>("version"));
  run.check(bot.close_all(), "an instance didn't close");
  run.check(driver.new_message_count(bot.b->client, 270) == 0, "A2 delivered the old M270 again");
  bot.once(run, 'm', 270);
}

// ---------------------------------------------------------------- W28: an old seq in normal work
// the chosen inline result I280 arrives in a container with seq 2 and again with the same seq (the server's repeat
// in a new message); both are held in A's Session before it parses them (H1a) and released in both orders: A
// delivers I280 once (the second container has an old seq)
void w28(Run &run, Context &context) {
  Bot bot(run.driver, context, "w28");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto i280 = inline_result(*bot.server, 280, 2);
  td::test_hold_arm("H1a", 2, "session_id " + str(bot.S[1]));
  bot.dc->push_to_session(bot.K[1], bot.S[1], i280);
  bot.dc->push_to_session(bot.K[1], bot.S[1], i280);
  vector<Step> steps;
  steps.push_back(hold_step(driver, "the first container (H1a)", {}, "H1a", "session_id " + str(bot.S[1]), bot.taken));
  steps.push_back(hold_step(driver, "the second container (H1a)", {}, "H1a", "session_id " + str(bot.S[1]), bot.taken));
  if (!run.play(steps)) {
    return;
  }
  wait_other(bot, {"ir280"});
  driver.call(bot.a->client, td_api::make_object<td_api::getOption>("version"));
  run.check(bot.close_all(), "an instance didn't close");
  once_other(run, bot, "ir280");
}

// ---------------------------------------------------------------- W31: a session of B, which continues nothing
// W31: the server forgot the key of S_1, so B's #1, which continues S_1, creates a new key and a new session S', which
// continues nothing; when no getDifference runs, B continues S_2, which forces one. W31b: the closed A didn't hand over
// S_1 (its record is erased), so B's #1 opens a new session S', whose new_session_created forces a getDifference; the
// limit of I6 was known before. The fake DC holds this getDifference; the callback query Q1310 is sent to S' in a
// container with seq 2, and the chosen inline result I311, which has no identity, to S' and to a continued session in a
// container with seq 3 (R4), before or after the answer, which has the seq of the containers created before it. It
// doesn't return them, so a container, which it passed, is processed once, whatever session it came from (I6, review
// finding F4: TM5, TM57, W31b: TM58), and the second copy of I311 is dropped (TM6, TM56)
void w31(Run &run, Context &context, bool is_refused) {
  Bot bot(run.driver, context, is_refused ? "w31" : "w31b");
  if (!run.check(bot.handover_until_b() && bot.close_a(), "the handover until A's close failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &b = *bot.b;
  // the limit of I6 is known after a getDifference, which updatesTooLong starts, when none runs
  auto wait_limit = [&] {
    return bot.run_get_difference(b, 0) && driver.wait(
                                               [&] {
                                                 return !lines_since(bot.log_start, b.client,
                                                                     {"Drop the containers with an old seq above 1 "})
                                                             .empty();
                                               },
                                               15);
  };
  driver.call(b.client, set_option({"xrelay_updates", 'e'}));  // the server stops the relay
  if (!run.check(wait_limit(), "the limit isn't known")) {
    return;
  }
  uint64 new_key = bot.K[1];
  uint64 new_session = 0;
  auto is_opened = [&] {
    if (is_refused) {
      auto keys = bot.dc->created_keys();
      new_key = keys.empty() ? 0 : keys.back().id;
      new_session = bot.S[1];
    } else {
      new_session = first_of(generated_sessions(bot.K[1], b.start));
    }
    return new_key != 0 && new_session != 0 &&
           !bot.server->events("new_session", new_session, b.start).empty();
  };
  driver.call(b.client, set_integer_option("xtest_session_count", 3));  // test-only 0006: 2 main sessions
  if (is_refused) {
    bot.dc->forget_key(bot.K[1]);
    // B grows to 2 main sessions first; xkeep_temp_auth_keys stays set, so that S_2, which has no main session yet, waits
    // in the table for the third one (a grown instance drops a session, which it isn't going to continue: W37)
    driver.send(b.client, set_option({"xsingle_main_session", 'e'}));
    bool ok = driver.wait(
        [&] {
          return is_opened() && !lines_since(bot.log_start, b.client,
                                             {"session_id " + str(bot.S[1]) + " was created anew"}).empty();
        },
        30);
    if (!run.check(ok && wait_limit(), "B didn't replace S_1 by a session with a new key")) {
      return;
    }
    bot.hold_queries("updates.getDifference");
    driver.call(b.client, set_integer_option("xtest_session_count", 4));  // 3 main sessions: B continues S_2
  } else {
    // the temporary keys expire in at most 24 hours
    td::test_shift_handed_over_clock(26 * 3600.0);
    td::test_shift_handed_over_clock(0.0);
    bot.hold_queries("updates.getDifference");
    bot.grow(b);
    if (!run.check(driver.wait(is_opened, 15), "B didn't open a new session in place of S_1")) {
      return;
    }
  }
  auto other = is_refused ? 2 : 0;  // the continued session, which gets the other copy of I311
  if (!run.check(driver.wait(
                     [&] {
                       return bot.held_query_count() == 1 &&
                              !lines_since(bot.log_start, b.client,
                                           {"Continue session_id " + str(bot.S[other])}).empty();
                     },
                     15),
                 "the getDifference wasn't held")) {
    return;
  }
  vector<Step> steps;
  steps.push_back(action_step("Q1310 to S'", {}, [&] {
    bot.set_state_seq(2);
    bot.dc->push_to_session(new_key, new_session, bot.server->callback_query(1310, 2));
  }));
  steps.push_back(action_step("I311 to S' and a continued session", {"Q1310 to S'"}, [&] {
    bot.set_state_seq(3);
    auto i311 = inline_result(*bot.server, 311, 3);
    bot.dc->push_to_session(new_key, new_session, i311);
    bot.dc->push_to_session(bot.K[other], bot.S[other], i311);
  }));
  steps.push_back(bot.get_difference_step("the answer of getDifference", {}, bot.b, false));
  if (!run.play(steps)) {
    return;
  }
  bot.release_queries(true);
  // the next containers of both sessions are the fact, that B handled both copies of I311
  bot.set_state_seq(5);
  bot.dc->push_to_session(new_key, new_session, bot.server->callback_query(1312, 4));
  bot.dc->push_to_session(bot.K[other], bot.S[other], bot.server->callback_query(1313, 5));
  bot.wait_delivered({{'q', 1312}, {'q', 1313}});
  run.check(lines_since(bot.log_start, b.client, {"Continue session_id " + str(bot.S[1])}).empty() != is_refused,
            "S_1 wasn't refused or not handed over");
  run.check(bot.close_all(), "an instance didn't close");
  for (int64 id : {1310, 1312, 1313}) {
    bot.once(run, 'q', id);
  }
  once_other(run, bot, "ir311");
}

// ---------------------------------------------------------------- W32: a getDifference of the overlap
// B, whose S_0 continues A's (W32), or A, which is then cancelled (W32b), has a gap of two PTS during the relay, and
// the fake DC holds the getDifference, which fills it; the callback query in a container with seq 2 is created before
// the answer, but still on its way: the Session of S_0 (A: S_1) parses it (H1a) before or after the answer with seq 2;
// W32b: and before or after the cancel, which stops the relay; W32c: the relay of A starts before or after the answer,
// and the container is parsed after it. The container is processed once in every order (I6: a getDifference passed it,
// and it came in the switch; TM5, TM59, TM60)
enum class Overlap { NextInstance, Cancel, StartOfRelay };
void w32(Run &run, Context &context, Overlap overlap) {
  bool is_cancel = overlap == Overlap::Cancel;
  bool is_next = overlap == Overlap::NextInstance;
  Bot bot(run.driver, context, is_next ? "w32" : is_cancel ? "w32b" : "w32c");
  bool is_started = is_next ? bot.handover_until_b() : bot.start_a() && (!is_cancel || bot.relay_on());
  if (!run.check(is_started, "the start of the relay failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &instance = is_next ? bot.b : bot.a;
  auto session = is_next ? 0 : 1;
  // a getDifference of the overlap ends before, which doesn't end the scope of I6, because the relay is on (TM59)
  if (!run.check(bot.run_get_difference(*instance, session), "a getDifference didn't end")) {
    return;
  }
  bot.hold_queries("updates.getDifference");
  bot.server->new_message(320, false);
  bot.server->new_message(321, false);
  bot.dc->push_to_session(bot.K[session], bot.S[session], bot.server->new_message(322, false));
  if (!run.check(driver.wait([&] { return bot.held_query_count() == 1; }, 15), "the getDifference wasn't held")) {
    return;
  }
  auto parsed = "session_id " + str(bot.S[session]);
  td::test_hold_arm("H1a", 1, parsed);
  bot.set_state_seq(2);
  bot.dc->push_to_session(bot.K[session], bot.S[session], bot.server->callback_query(1323, 2));
  vector<Step> steps;
  if (overlap == Overlap::StartOfRelay) {
    steps.push_back(action_step(
        "the relay starts", {}, [&] { driver.send(instance->client, set_option({"xrelay_updates", 'b'})); },
        [&] { return !lines_since(bot.log_start, instance->client, {"Relay updates of the bot; wait for"}).empty(); }));
  }
  steps.push_back(hold_step(driver, "Q1323 parsed (H1a)", {}, "H1a", parsed, bot.taken));
  if (overlap == Overlap::StartOfRelay) {
    steps.back().after.push_back("the relay starts");
  }
  steps.push_back(bot.get_difference_step("the answer of getDifference", {}, instance, false));
  if (is_cancel) {
    steps.push_back(action_step(
        "cancel", {}, [&] { driver.send(instance->client, set_option({"xrelay_updates", 'e'})); },
        [&] {
          return !lines_since(bot.log_start, instance->client, {"Stop the relay of updates of the bot"}).empty();
        }));
  }
  if (!run.play(steps)) {
    return;
  }
  bot.release_queries(true);
  // the next container of the session is the fact, that the instance handled Q1323
  bot.set_state_seq(3);
  bot.dc->push_to_session(bot.K[session], bot.S[session], bot.server->callback_query(1324, 3));
  bot.wait_delivered({{'q', 1324}, {'m', 320}, {'m', 321}, {'m', 322}});
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'q', 1323);
  bot.once(run, 'q', 1324);
  for (int64 id : {320, 321, 322}) {
    bot.once(run, 'm', id);
  }
}

// ---------------------------------------------------------------- W33: a container held in a gap of seq
// the server creates the containers with seq 2 (the callback query Q1332) and 3 (Q1333) in the overlap; Q1333 comes to
// B's S_0 first, so that B holds it in a gap of seq (pending_seq_updates_) and requests getDifference, which the fake DC
// holds. The answer has seq 3 and doesn't return the queries: it passes the held container too, which B must process
// then as one, whose seq was passed (I6 in process_pending_seq_updates; TM66 drops it, as vanilla TDLib does). Q1332 is
// sent to B's S_0 and to A's S_1, whose Sessions parse it (H1a) before or after the answer: the first copy, which B
// handles, is processed, the second one is dropped
void w33(Run &run, Context &context) {
  Bot bot(run.driver, context, "w33");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  // the getDifferences of A, which its sessions S_1 and S_2 force after the cut, end before the fake DC holds B's; one
  // of B in the overlap ends too, which doesn't end the scope of I6, because the relay is on (TM59)
  if (!run.check(
          bot.run_get_difference(*bot.a, 1) && bot.run_get_difference(*bot.a, 2) && bot.run_get_difference(*bot.b, 0),
          "a getDifference didn't end")) {
    return;
  }
  auto &driver = run.driver;
  auto &b = *bot.b;
  bot.hold_queries("updates.getDifference");
  bot.set_state_seq(3);
  bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->callback_query(1333, 3));
  if (!run.check(driver.wait([&] { return bot.held_query_count() == 1; }, 15), "the getDifference wasn't held")) {
    return;
  }
  td::test_hold_arm("H1a", 2, "session_id ");
  auto q1332 = bot.server->callback_query(1332, 2);
  bot.dc->push_to_session(bot.K[0], bot.S[0], q1332);
  bot.dc->push_to_session(bot.K[1], bot.S[1], q1332);
  vector<Step> steps;
  steps.push_back(bot.get_difference_step("the answer of getDifference", {}, bot.b, false));
  steps.push_back(hold_step(driver, "Q1332 parsed by B (H1a)", {}, "H1a", "session_id " + str(bot.S[0]), bot.taken));
  steps.push_back(hold_step(driver, "Q1332 parsed by A (H1a)", {}, "H1a", "session_id " + str(bot.S[1]), bot.taken));
  if (!run.play(steps)) {
    return;
  }
  bot.release_queries(true);
  // the next containers of both sessions are the fact, that B handled both copies of Q1332
  bot.set_state_seq(5);
  bot.dc->push_to_session(bot.K[0], bot.S[0], bot.server->callback_query(1334, 4));
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->callback_query(1335, 5));
  driver.wait([&] { return bot.count(&b, 'q', 1334) >= 1 && bot.count(&b, 'q', 1335) >= 1; }, 20);
  run.check(bot.close_all(), "an instance didn't close");
  for (int64 id : {1332, 1333, 1334, 1335}) {
    bot.once(run, 'q', id);
    run.check(bot.count(&b, 'q', id) == 1, "B didn't deliver Q" + td::to_string(id));
  }
}

// ---------------------------------------------------------------- W34: the session #0 of B, which continues nothing
// the record of S_0 expired, before B was created, so B's #0 creates a new key and a new session S' and continues
// nothing: the scope of I6 is open only since the start of B's relay (start_successor_update_relay; TM69). The fake DC
// holds B's first getDifference, and the server sends the callback query Q1340 to S' in a container with seq 2: B's Session parses it
// (H1a) before or after the answer, which has seq 2 and doesn't return it, and before or after A is closed and the
// server stops the relay. No other instance gets Q1340, so B must deliver it in every order
void w34(Run &run, Context &context) {
  Bot bot(run.driver, context, "w34");
  auto &driver = run.driver;
  bool is_idle = false;
  bool is_started = bot.handover_until_b(true, [&] {
    // the getDifferences of A, which its sessions S_1 and S_2 force after the cut, end before
    is_idle = bot.run_get_difference(*bot.a, 1) && bot.run_get_difference(*bot.a, 2);
    // the temporary keys expire in at most 24 hours
    td::test_shift_handed_over_clock(26 * 3600.0);
    td::test_shift_handed_over_clock(0.0);
    bot.hold_queries("updates.getDifference");
  });
  if (!run.check(is_started && is_idle, "the handover until B failed")) {
    return;
  }
  auto &b = *bot.b;
  uint64 new_key = 0;
  uint64 new_session = 0;
  if (!run.check(driver.wait(
                     [&] {
                       auto keys = bot.dc->created_keys();
                       new_key = keys.empty() ? 0 : keys.back().id;
                       new_session = first_of(generated_sessions(0, b.start));
                       return new_key != 0 && new_session != 0 &&
                              !bot.server->events("new_session", new_session, b.start).empty() &&
                              bot.held_query_count() == 1;
                     },
                     15),
                 "B's #0 didn't open a new session or its getDifference wasn't held")) {
    return;
  }
  auto parsed = "session_id " + str(new_session);
  td::test_hold_arm("H1a", 1, parsed);
  bot.set_state_seq(2);
  bot.dc->push_to_session(new_key, new_session, bot.server->callback_query(1340, 2));
  vector<Step> steps;
  steps.push_back(bot.get_difference_step("the answer of getDifference", {}, bot.b, false));
  steps.push_back(hold_step(driver, "Q1340 parsed (H1a)", {}, "H1a", parsed, bot.taken));
  steps.push_back(action_step(
      "A is closed and the relay stops", {},
      [&] {
        bot.close_async(*bot.a);
        driver.wait([&] { return bot.is_closed(bot.a); }, 15);
        driver.send(b.client, set_option({"xrelay_updates", 'e'}));
      },
      [&] { return !lines_since(bot.log_start, b.client, {"Stop the relay of updates of the bot"}).empty(); }));
  if (!run.play(steps)) {
    return;
  }
  bot.release_queries(true);
  // the next container of the session is the fact, that B handled Q1340
  bot.set_state_seq(3);
  bot.dc->push_to_session(new_key, new_session, bot.server->callback_query(1341, 3));
  bot.wait_delivered({{'q', 1341}});
  run.check(lines_since(bot.log_start, b.client, {"Continue session_id "}).empty(), "B continued a session");
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'q', 1340);
  bot.once(run, 'q', 1341);
}

// ---------------------------------------------------------------- W35-W37: the keys, which go out of use
// The defect of v10.3.6: TDLib renews the temporary key of every main session once in 23-24 hours, 2 minutes before it
// expires, and v10.3.6 kept the old key of a continued session in the except list of auth.dropTempAuthKeys, so the
// server kept the old session, which nobody reads, and assigned updates to it. The fake DC follows the rules of the real
// server (Server::real_key_rules). An update, which the server assigned to the session of the old key after the first
// request, which followed the end of its use, mustn't exist: the server has no such key anymore. One, which it assigned
// before, is lost in every TDLib, if it is a callback query or a getDifference passed it, before the key was dropped;
// such a loss is allowed and printed ("the window of vanilla TDLib").
struct OldKey {
  Bot &bot;
  Run &run;
  int slot;                    // the main session
  uint64 session_id = 0;
  uint64 key_id = 0;           // the key, which goes out of use
  double since = 0;            // the time, from which the server gets the requests made without the key
  uint64 former_key_id = 0;                // W37: the key of the session, which nobody continues
  bool is_request_missing = false;         // the running instance made no such request
  size_t log_from = 0;                     // the size of the log before the renewal
  vector<std::pair<char, int64>> strict;   // the updates, which must be delivered
  vector<std::pair<char, int64>> window;   // those assigned to the old key before the first request after its use

  OldKey(Bot &bot, Run &run, int slot) : bot(bot), run(run), slot(slot) {
    session_id = bot.S[slot];
    key_id = bot.K[slot];
  }
  bool is_kept() const {
    return bot.server->has_key(key_id);
  }
  // the key, with which the client uses the session of the slot now
  uint64 current_key(int other_slot) const {
    return bot.server->last_bind(bot.S[other_slot], bot.K[other_slot]).first;
  }
  // the step, in which a running Session renews its key: until the server bound the new one, and the Session knows it
  Step renew_step(const string &name, vector<string> after) {
    return action_step(
        name, std::move(after),
        [this] {
          log_from = log_size();
          key_id = current_key(slot);
          td::test_renew_tmp_auth_key(key_id);
          bot.dc->push_to_session(key_id, session_id, tl_updates({}, bot.server->date));  // wakes the Session
        },
        [this] {
          auto bind = bot.server->last_bind(session_id, key_id);
          if (bind.first == key_id ||
              lines_since(log_from, 0, {"Test: bound temp auth key " + str(bind.first), "session_id " + str(session_id)})
                  .empty()) {
            return false;
          }
          since = bind.second;
          return true;
        });
  }
  // the server assigns new messages and a callback query to the session of the old key, while it keeps the key,
  // otherwise to that of the current one, and messages to another session, which show the gaps of PTS: one message
  // before the first of them, for which TDLib requests a repair, and two before the second one, so that only
  // getDifference can return them (8 of the 21 gaps, in which v10.3.6 lost messages in production, had no repair)
  void assign(int32 id, int other_slot) {
    bool is_old = is_kept();
    auto &updates = is_old && !is_request_missing && !bot.server->handled_drop_since(since) ? window : strict;
    auto key = is_old ? key_id : current_key(slot);
    auto push = [&](int32 message_id) {
      auto body = bot.server->new_message(message_id, false);
      bot.server->assign_message(message_id, key);
      run.check(bot.dc->push_to_session(key, session_id, body) != 0, "the server doesn't know the session");
      updates.emplace_back('m', message_id);
    };
    auto push_other = [&](int32 message_id) {
      auto body = bot.server->new_message(message_id, false);
      auto other_key = current_key(other_slot);
      bot.server->assign_message(message_id, other_key);
      bot.dc->push_to_session(other_key, bot.S[other_slot], body);
      strict.emplace_back('m', message_id);
    };
    push(id);
    bot.dc->push_to_session(key, session_id, bot.server->callback_query(1000 + id));
    updates.emplace_back('q', 1000 + id);
    push_other(id + 1);
    push(id + 2);
    push(id + 3);
    push_other(id + 4);
  }
  // waits for the first request, which arrived after the key went out of use; without one within the safety net the
  // updates assigned from now on must be delivered too: the key isn't dropped, while the instance runs
  void wait_first_request(double timeout) {
    if (!bot.driver.wait([this] { return bot.server->handled_drop_since(since); }, timeout)) {
      run.note += "no auth.dropTempAuthKeys after the end of the use of the key; ";
      is_request_missing = true;
    }
  }
  // the lines of the renewal in the log of the instance, as in the logs of the production bot, in their order: the key is
  // updated, the server creates the continued session anew, getDifference runs from updatesTooLong, and then
  // auth.dropTempAuthKeys keeps the new key, but not the former one (v10.3.6 kept both)
  void check_lines(const Instance &instance, bool is_continued) {
    auto new_key = str(current_key(slot));
    auto update = line_index_since(log_from, instance.client,
                                   {"Update auth key in session_id " + str(session_id) + " to " + new_key});
    auto anew = line_index_since(log_from, instance.client,
                                 {"Continued session_id " + str(session_id) + " was created anew by the server"});
    auto difference = line_index_since(log_from, instance.client, {"Run getDifference #", " from updatesTooLong"});
    auto lines = lines_since(log_from, instance.client, {"Start auth_dropTempAuthKeys except keys "});
    auto signed_id = [](uint64 key) {  // as in the list of the line
      return td::to_string(static_cast<int64>(key));
    };
    auto drop = line_index_since(log_from, instance.client,
                                 {"Start auth_dropTempAuthKeys except keys ", signed_id(current_key(slot))});
    run.check(update >= 0 && (is_continued ? anew > update : anew < 0) && difference > std::max(update, anew) &&
                  drop > update,
              "the lines of the renewal aren't as in production");
    run.check(!lines.empty() && lines.back().find(signed_id(key_id)) == string::npos,
              "auth.dropTempAuthKeys keeps the former key");
  }
  // the oracle after the steps
  void finish() {
    auto total = [this](char kind, int64 id) {
      return bot.count(bot.a.get(), kind, id) + bot.count(bot.b.get(), kind, id);
    };
    bot.driver.wait([this] { return !is_kept(); }, 10);
    bool is_dropped = !is_kept();
    bot.driver.wait(
        [&] {
          for (auto &update : strict) {
            if (total(update.first, update.second) == 0) {
              return false;
            }
          }
          for (auto &update : window) {
            if (update.first == 'm' && !bot.server->is_passed(static_cast<int32>(update.second)) &&
                total(update.first, update.second) == 0) {
              return false;
            }
          }
          return true;
        },
        is_dropped ? 15 : 5);
    run.check(bot.close_all(), "an instance didn't close");
    string lost;
    for (auto &update : strict) {
      if (total(update.first, update.second) == 0) {
        lost += " " + string(1, update.first) + td::to_string(update.second);
      }
    }
    run.check(lost.empty(), "lost:" + lost + (is_dropped ? "" : "; the server still keeps the old key"));
    run.check(is_dropped, "the server still keeps the old key");
    {
      // only the old key and the fourth key of the database, which no session uses, are ever dropped
      std::lock_guard<std::mutex> guard(bot.server->mutex);
      for (auto &drop : bot.server->handled_drops) {
        for (auto dropped : drop.dropped) {
          run.check(dropped == key_id || dropped == former_key_id || dropped == tmp_key(3, bot.bot).id,
                    "auth.dropTempAuthKeys dropped the key " + str(dropped) + ", which is in use");
        }
      }
    }
    for (auto &update : strict) {
      if (total(update.first, update.second) != 0) {
        bot.once(run, update.first, update.second);
      }
    }
    for (auto &update : window) {
      if (total(update.first, update.second) != 0) {
        bot.once(run, update.first, update.second);
        continue;
      }
      run.check(update.first == 'q' || bot.server->is_passed(static_cast<int32>(update.second)),
                "m" + td::to_string(update.second) + " lost, though no getDifference passed it");
      run.note += string(1, update.first) + td::to_string(update.second) + " lost in the window of vanilla TDLib; ";
    }
  }
};

// a normal instance: B after a whole handover, which continued all sessions (is_continued), or A, which continued none
bool start_normal(Bot &bot, bool is_continued) {
  auto &driver = bot.driver;
  double since = now();
  if (!is_continued) {
    if (!bot.start_a()) {
      return false;
    }
  } else {
    if (!bot.handover_until_b() || !bot.close_a()) {
      return false;
    }
    since = now();
    bot.grow(*bot.b);
    auto client = bot.b->client;
    if (!driver.wait(
            [&] {
              return !lines_since(bot.log_start, client, {"Continue session_id " + str(bot.S[1])}).empty() &&
                     !lines_since(bot.log_start, client, {"Continue session_id " + str(bot.S[2])}).empty();
            },
            15)) {
      return false;
    }
  }
  auto &instance = is_continued ? *bot.b : *bot.a;
  // the request of auth.dropTempAuthKeys after the start or the growth was handled, and no getDifference runs
  return driver.wait([&] { return bot.server->handled_drop_since(since); }, 15) &&
         driver.wait([&] { return bot.runs_no_get_difference(instance); }, 15) && bot.server->has_key(bot.K[0]) &&
         bot.server->has_key(bot.K[1]) && bot.server->has_key(bot.K[2]);
}

// W35: normal work after a handover: the continued S_1 (W35c: S_0, which A released at the cut) renews its key; in every
// order of auth.dropTempAuthKeys on its way to the server, of the answer of the getDifference, which the new session
// forces, and of the updates assigned to the old session. W35b: a session, which A opened itself: the same in TDLib
// without the continuation of sessions
void w35(Run &run, Context &context, int slot, bool is_continued) {
  Bot bot(run.driver, context, slot == 0 ? "w35c" : is_continued ? "w35" : "w35b");
  bot.use_real_key_rules();
  if (!run.check(start_normal(bot, is_continued), "the normal instance didn't start")) {
    return;
  }
  auto &instance = is_continued ? bot.b : bot.a;
  OldKey old_key(bot, run, slot);
  bot.hold_queries("updates.getDifference");
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->hold_drops = true;
  }
  vector<Step> steps;
  steps.push_back(old_key.renew_step("the Session renews its key", {}));
  Step drop;
  drop.name = "the server handles auth.dropTempAuthKeys";
  drop.after = {"the Session renews its key"};
  drop.reached = [&] {
    bot.server->release_drops(old_key.since);  // a repeated request made before the renewal
    return bot.server->held_drop_count(old_key.since) > 0;
  };
  drop.run = [&] {
    bot.server->release_drops();
  };
  steps.push_back(std::move(drop));
  steps.push_back(bot.get_difference_step("getDifference answered", {"the Session renews its key"}, instance, true));
  steps.push_back(action_step("updates for the old session", {"the Session renews its key"},
                              [&] { old_key.assign(350, 2); }));
  if (!run.play(steps)) {
    return;
  }
  old_key.finish();
  old_key.check_lines(*instance, is_continued);
}

// W36: the renewal in every phase of a handover, from the start of the relay to the growth of B, while both instances
// keep the keys (xkeep_temp_auth_keys): of S_1 in A before or after the cut and before or after the start of B, of S_0 in
// A before its release (W36b), of the continued S_0 in B before or after A's close and B's growth (W36c, and W36d, in
// which the first request after the renewal fails); the updates for the old session come at any time after the renewal
// and after the first request, if the instance still runs
void w36(Run &run, Context &context, bool is_a, int slot, bool is_request_failed = false) {
  Bot bot(run.driver, context, is_request_failed ? "w36d" : !is_a ? "w36c" : slot == 0 ? "w36b" : "w36");
  bot.use_real_key_rules();
  if (!run.check(is_a ? bot.start_a() && bot.relay_on() : bot.handover_until_b(), "A or B didn't start")) {
    return;
  }
  auto &driver = run.driver;
  OldKey old_key(bot, run, slot);
  vector<Step> steps;
  const string renewal = "the Session renews its key";
  if (is_a) {
    steps.push_back(action_step("cut", slot == 0 ? vector<string>{renewal} : vector<string>(), [&] {
      run.check(bot.cut(), "the cut failed");
    }));
    steps.push_back(action_step("B starts", {"cut"}, [&] {
      bot.start_b_async(bot.b, bot.dir + "-b");
      run.check(driver.wait([&] { return bot.is_ready(bot.b) && bot.subscribed(bot.b); }, 15) &&
                    is_ok(driver.call(bot.b->client, set_option({"xsuccessor_authorized", 'b'}))),
                "B didn't start");
    }));
  }
  steps.push_back(old_key.renew_step(renewal, {}));
  if (is_request_failed) {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->fail_drop_after_bind = old_key.session_id;
  }
  auto close_after = is_a ? vector<string>{"B starts", renewal} : vector<string>();
  steps.push_back(action_step("A closes", close_after, [&] { run.check(bot.close_a(), "A didn't close"); }));
  steps.push_back(action_step(
      "B grows", {"A closes"}, [&] { bot.grow(*bot.b); },
      [&] {
        return !lines_since(bot.log_start, bot.b->client, {"Continue session_id " + str(bot.S[1])}).empty() &&
               !lines_since(bot.log_start, bot.b->client, {"Continue session_id " + str(bot.S[2])}).empty();
      }));
  steps.push_back(action_step("updates for the old session", {renewal}, [&] {
    if (!is_a || !bot.a->closed || !lines_since(bot.log_start, bot.b->client, {"Change session_count"}).empty()) {
      old_key.wait_first_request(8);
    }
    old_key.assign(360, 2);
  }));
  if (!run.play(steps)) {
    return;
  }
  run.check(lines_since(bot.log_start, bot.b->client, {"Generate new session_id"}).empty(),
            "B didn't continue every session of A");
  old_key.finish();
  if (is_request_failed) {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    run.check(bot.server->failed_drop_count == 1, "the first request after the bind of the new key didn't fail");
  }
}

// W37: a session, which nobody continues: B may open one main session less than A had, so S_2 is never continued; its
// key is dropped after B's growth. W37b: the session, in which A prepared a key for a next instance (td-patch 0004), and
// the preparation is cancelled. W37c: as W37, but the watchdog of B postpones its request after the registration of the
// last key of B, because xkeep_temp_auth_keys is reset later, as on a loaded server; the reset is the last event, so it
// must cause the request: the poll of the option every 5 seconds, only a safety net, is off
void w37(Run &run, Context &context, bool is_successor_key, bool is_late_reset = false) {
  Bot bot(run.driver, context, is_successor_key ? "w37b" : is_late_reset ? "w37c" : "w37");
  bot.use_real_key_rules();
  auto &driver = run.driver;
  vector<Step> steps;
  OldKey old_key(bot, run, 2);
  string end_of_use;
  if (is_successor_key) {
    if (!run.check(bot.start_a() && bot.runs_no_get_difference(*bot.a), "A didn't start")) {
      return;
    }
    auto prepared = prepare(driver, *bot.server, *bot.a);
    old_key.slot = 1;
    old_key.key_id = prepared.key_id;
    old_key.session_id = prepared.session_id;
    if (!run.check(prepared.ready != 0 && prepared.key_id != 0, "A didn't prepare the key")) {
      return;
    }
    end_of_use = "A cancels the preparation";
    steps.push_back(action_step(end_of_use, {}, [&] {
      old_key.since = now();
      driver.call(bot.a->client, set_option({"xprepare_successor_key", 'e'}));
    }));
  } else {
    if (!run.check(bot.handover_until_b() && bot.close_a(), "the handover until A's close failed")) {
      return;
    }
    old_key.session_id = bot.S[2];
    old_key.key_id = bot.K[2];
    driver.call(bot.b->client, set_option({"xreserved_main_session_count", 'i', 2}));
    if (is_late_reset) {
      driver.call(bot.b->client, set_option({"xtest_no_key_poll", 'b'}));
      steps.push_back(action_step(
          "B opens 2 sessions", {},
          [&] {
            old_key.log_from = log_size();
            driver.send(bot.b->client, set_option({"xrelay_updates", 'e'}));
            driver.send(bot.b->client, set_option({"xsingle_main_session", 'e'}));
          },
          [&] {
            auto client = bot.b->client;
            auto continued = line_index_since(old_key.log_from, client, {"Continue session_id " + str(bot.S[1])});
            return continued >= 0 && line_index_since(static_cast<size_t>(continued), client,
                                                      {"Test: auth.dropTempAuthKeys is postponed"}) >= 0;
          }));
    }
    end_of_use = is_late_reset ? "xkeep_temp_auth_keys is reset" : "B grows to 2 sessions";
    steps.push_back(
        action_step(end_of_use, is_late_reset ? vector<string>{"B opens 2 sessions"} : vector<string>(), [&] {
          old_key.since = now();
          if (is_late_reset) {
            driver.send(bot.b->client, set_option({"xkeep_temp_auth_keys", 'e'}));
          } else {
            bot.grow(*bot.b);
          }
        }));
  }
  steps.push_back(action_step("updates for the session", {end_of_use}, [&] {
    old_key.wait_first_request(12);
    if (old_key.is_kept()) {
      old_key.assign(370, 1);
    } else {
      // the server has no such session anymore and assigns the update to another one
      old_key.former_key_id = old_key.key_id;
      old_key.slot = 1;
      old_key.session_id = bot.S[1];
      old_key.assign(370, 0);
    }
  }));
  if (!run.play(steps)) {
    return;
  }
  old_key.finish();
}

// ---------------------------------------------------------------- W38: the only copy of a message is in a repair
// after the commit A holds M382 (its push) and B holds it (the copy) after a gap of one PTS; both repair the gap
// (UpdatesManager::repair_pts_gap) and then run getDifference. Only the answer to the first repair, which the server
// handles, has M383. W38: M383 has the missing PTS, though its identifier is after the one of M382; W38b: it has the
// next PTS, and M381 the missing one. The answers to both repairs and to both getDifferences come in every order; the
// gate asks A for the clean point before them and closes A as soon as A reaches it, which waits for A's repair (TM82).
// W38c: only the answers to the repairs are held, so they mostly come before a getDifference, and a push of M383 comes
// before, between or after them
enum class RepairWorld { Missing, Next, InTime };
void w38(Run &run, Context &context, RepairWorld world) {
  Bot bot(run.driver, context, world == RepairWorld::Missing ? "w38" : world == RepairWorld::Next ? "w38b" : "w38c");
  if (!run.check(bot.handover_until_b(), "the handover until B failed")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  if (world == RepairWorld::InTime) {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    bot.server->hold_tag = "pts_limit";
  }
  bot.hold_queries("updates.getDifference");
  string m382;
  if (world == RepairWorld::Next) {
    bot.server->new_message(381, false);  // never pushed
    m382 = bot.server->new_message(382, false);
    bot.server->new_message_for_repair(383);
  } else {
    bot.server->new_message_for_repair(383);
    m382 = bot.server->new_message(382, false);
  }
  bot.dc->push_to_session(bot.K[1], bot.S[1], m382);

  // the held query of A or of B
  auto find_held = [&](bool is_a, bool is_repair) {
    auto &held = bot.server->held;
    return std::find_if(held.begin(), held.end(), [&](const WireMessage &m) {
      return (m.session_id == bot.S[1] || m.session_id == bot.S[2]) == is_a && (m.tag == "pts_limit") == is_repair;
    });
  };
  auto is_held = [&](bool is_a, bool is_repair) {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    return find_held(is_a, is_repair) != bot.server->held.end();
  };
  bool has_get_difference = world != RepairWorld::InTime;
  bool all_held = driver.wait(
      [&] {
        return is_held(true, true) && is_held(false, true) &&
               (!has_get_difference || (is_held(true, false) && is_held(false, false)));
      },
      15);
  if (!run.check(all_held, "the repairs or the getDifferences of A and B weren't held")) {
    return;
  }
  auto clean = driver.send(a.client, set_option({"xrelay_updates", 'b'}));
  // the gate closes A at once, when A reached the clean point; the calls are a barrier behind the check of the clean
  // point, which TDLib runs after the event of the previous step
  auto close_if_clean = [&] {
    if (a.closed) {
      return;
    }
    for (int i = 0; i < 2; i++) {
      driver.call(a.client, td_api::make_object<td_api::getOption>("version"));
    }
    if (driver.has_response(clean)) {
      bot.close_async(a);
      driver.wait_auth_state(a.client, td_api::authorizationStateClosed::ID, 30);
    }
  };
  auto answer_step = [&](const string &name, bool is_a, bool is_repair) {
    auto *instance = is_a ? bot.a.get() : bot.b.get();
    auto from = std::make_shared<size_t>(0);
    return action_step(
        name, {},
        [&, is_a, is_repair, from] {
          close_if_clean();
          *from = log_size();
          WireMessage query;
          {
            std::lock_guard<std::mutex> guard(bot.server->mutex);
            auto it = find_held(is_a, is_repair);
            query = *it;
            bot.server->held.erase(it);
          }
          bot.server->handle(*bot.dc, query, false);
        },
        [&, instance, is_repair, from] {
          return instance->closed ||
                 (is_repair ? repair_index_since(*from, instance->client)
                            : line_index_since(*from, instance->client, {"Receive the result of getDifference"})) >= 0;
        });
  };
  vector<Step> steps;
  steps.push_back(answer_step("A's repair answered", true, true));
  steps.push_back(answer_step("B's repair answered", false, true));
  if (has_get_difference) {
    steps.push_back(answer_step("A's getDifference answered", true, false));
    steps.push_back(answer_step("B's getDifference answered", false, false));
  } else {
    steps.push_back(action_step("push M383 to A", {}, [&] {
      bot.dc->push_to_session(bot.K[2], bot.S[2],
                              tl_updates({tl_update_new_message(bot.server->message(383), 101)}, bot.server->date,
                                         {tl_user(USER_ID)}));
    }));
  }
  if (!run.play(steps)) {
    return;
  }
  bot.release_queries(true);
  auto answer = driver.wait_response(clean, 15);
  run.check(is_ok(answer), "A didn't reach the clean point: " + describe(answer));
  close_if_clean();
  bot.grow(*bot.b);
  bot.wait_delivered({{'m', 382}, {'m', 383}});
  if (world == RepairWorld::Next) {
    bot.wait_delivered({{'m', 381}});
    bot.once(run, 'm', 381);
  }
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 382);
  bot.once(run, 'm', 383);
}

// W39: the answer to a query of A itself fills the gap, in which A holds a message, while the gate waits: A sends M391,
// which takes two PTS here, so that TDLib doesn't repair the gap of one PTS, and M392 comes before the answer of
// messages.sendMessage; no push, no repair and no getDifference ends then, so the clean point is checked, because the
// held updates were applied (TM34, UpdatesManager::process_all_pending_pts_updates)
void w39(Run &run, Context &context) {
  Bot bot(run.driver, context, "w39");
  if (!run.check(bot.start_a(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  auto &a = *bot.a;
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(390, false));  // A knows the chat from now on
  if (!run.check(driver.wait([&] { return driver.new_message_count(a.client, 390) == 1; }, 15), "A missed M390")) {
    return;
  }
  auto query = std::make_shared<WireMessage>();
  set_extra(*bot.server, [query](FakeDc &dc, const WireMessage &m) {
    if (m.name != "messages.sendMessage") {
      return false;
    }
    *query = m;
    return true;
  });
  driver.send(a.client,
              td_api::make_object<td_api::sendMessage>(
                  USER_ID, nullptr, nullptr, nullptr, nullptr,
                  td_api::make_object<td_api::inputMessageText>(
                      td_api::make_object<td_api::formattedText>("M391",
                                                                 vector<td_api::object_ptr<td_api::textEntity>>()),
                      nullptr, false)));
  bool is_sent = driver.wait(
      [&] {
        std::lock_guard<std::mutex> guard(bot.server->mutex);
        return !query->name.empty();
      },
      15);
  if (!run.check(is_sent, "A sent no messages.sendMessage")) {
    return;
  }
  int32 sent_pts = 0;
  {
    std::lock_guard<std::mutex> guard(bot.server->mutex);
    sent_pts = bot.server->state_pts += 2;
  }
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->new_message(392, false));
  // the callback query comes behind M392 on the same session, so A holds M392, when it was delivered
  bot.dc->push_to_session(bot.K[1], bot.S[1], bot.server->callback_query(1392));
  if (!run.check(driver.wait([&] { return driver.callback_query_count(a.client, 1392) == 1; }, 15), "A missed Q1392")) {
    return;
  }
  td::test_hold_arm("H3s", 1, ":main");
  uint64 relay = 0;
  vector<Step> steps;
  steps.push_back(action_step(
      "relay on", {}, [&] { relay = driver.send(a.client, set_option({"xrelay_updates", 'b'})); },
      [&] { return !lines_since(bot.log_start, a.client, {"Relay updates of the bot; wait for "}).empty(); }));
  steps.push_back(hold_step(driver, "marker sent", {"relay on"}, "H3s", ":main", bot.taken));
  steps.push_back(action_step(
      "messages.sendMessage answered", {},
      [&] {  // updateShortSentMessage with pts_count 2
        bot.dc->send_result_to_session(query->session_id, query->msg_id,
                                       Tl().i32(0x9015e101).i32(2).i32(391).i32(static_cast<uint32>(sent_pts)).i32(2)
                                           .i32(static_cast<uint32>(bot.server->date)).s,
                                       query->key_id);
      },
      [&] { return driver.new_message_count(a.client, 392) == 1; }));
  if (!run.play(steps)) {
    return;
  }
  auto clean = driver.wait_response(relay, 15);
  run.check(is_ok(clean), "xrelay_updates: " + describe(clean));
  driver.call(a.client, set_option({"xrelay_updates", 'e'}));
  run.check(bot.close_all(), "an instance didn't close");
  bot.once(run, 'm', 390);
  bot.once(run, 'm', 392);
}

}  // namespace

// the scenarios of the all-orders driver; only: the names to run ("orders" or empty: all)
// ---------------------------------------------------------------- W40: old updates, which the server sends again
// The updates, which A received in S_i, and whose acknowledgements were lost: a message, a callback query and a chosen
// inline result with the identifier. They are old: TDLib received 2100 newer updates in the session since then, more
// than the 1000-2000 msg_ids, which it remembers. The server sends them again on every new connection of the session,
// until they are acknowledged.
struct OldUpdates {
  uint64 key_id = 0;
  uint64 session_id = 0;
  vector<uint64> msg_ids;
  vector<string> bodies;

  bool are_acked(Bot &bot) const {
    return std::all_of(msg_ids.begin(), msg_ids.end(), [&](uint64 msg_id) { return bot.dc->is_acked(msg_id); });
  }
};
// newer updates of the session, which change nothing, and a callback query with the identifier behind them; returns,
// whether the instance handled all of them
bool send_newer_updates(Bot &bot, Instance &instance, uint64 key_id, uint64 session_id, int64 query_id,
                        bool is_single = false) {
  return bot.dc->send_newer_updates(key_id, session_id, 2100, tl_updates({}, bot.server->date), is_single) &&
         bot.dc->push_to_session(key_id, session_id, bot.server->callback_query(query_id)) != 0 &&
         bot.driver.wait([&] { return bot.driver.callback_query_count(instance.client, query_id) == 1; }, 20);
}
bool create_old_updates(Bot &bot, int i, int32 id, OldUpdates &old) {
  auto &dc = *bot.dc;
  old.key_id = bot.K[i];
  old.session_id = bot.S[i];
  auto message = bot.server->new_message(id, false);
  bot.server->assign_message(id, old.key_id);
  old.bodies = {message, bot.server->callback_query(id), inline_result(*bot.server, id)};
  for (auto &body : old.bodies) {
    old.msg_ids.push_back(dc.push_to_session(old.key_id, old.session_id, body, true));
  }
  auto result = "ir" + td::to_string(id);
  bot.wait_delivered({{'m', id}, {'q', id}});
  wait_other(bot, {result.c_str()});
  // the acknowledgements of the first copies come with those of the newer updates, and are lost
  if (!send_newer_updates(bot, *bot.a, old.key_id, old.session_id, 100000 + id) ||
      !bot.driver.wait([&] { return old.are_acked(bot); }, 15)) {
    return false;
  }
  for (auto msg_id : old.msg_ids) {
    dc.find_acks(msg_id);  // of the next copies
  }
  return true;
}
// new updates of the key of S_i: the server chooses the session (FakeDc::push_update)
bool push_new_updates(Bot &bot, int i, int32 id) {
  auto message = bot.server->new_message(id, false);
  bot.server->assign_message(id, bot.K[i]);
  bool ok = true;
  for (auto &body : {message, bot.server->callback_query(id), inline_result(*bot.server, id)}) {
    ok &= bot.dc->push_update(bot.K[i], body) != 0;
  }
  return ok;
}

// S_1 (W40) or #0 (W40b) has old updates: the re-send of its outbox (H9) comes in every phase of a handover, before the
// relay, in its overlap, on the connection, which A opens at the cut, on the one of B, or after the close of A, and new
// updates of the same key come before or after it, in every order (the incident of v10.3.7: the re-send at the cut,
// then new updates). The old ones are acknowledged and skipped, no instance delivers them again; the session goes on, so
// that every new update is delivered once. Vanilla TDLib fails the session: the retired A opens another one, which gets
// no updates, because all its queries are wrapped in invokeWithoutUpdates, and the server goes on sending the updates of
// the key to the failed one, where nobody reads them (TM93); with TM95 the old ones are delivered twice
void w40(Run &run, Context &context, int i) {
  Bot bot(run.driver, context, i == 0 ? "w40b" : "w40");
  bot.use_real_key_rules();
  if (!run.check(bot.start_a() && bot.query_in_all_sessions(), "A didn't start")) {
    return;
  }
  auto &driver = run.driver;
  OldUpdates old;
  if (!run.check(create_old_updates(bot, i, 400, old), "A didn't receive the updates, which become old")) {
    return;
  }
  bot.dc->hold_resends(true);
  auto from = log_size();
  bool is_carried = false;
  vector<Step> steps;
  steps.push_back(action_step("relay on", {}, [&] { run.check(bot.relay_on(), "xrelay_updates failed"); }));
  steps.push_back(action_step("cut", {"relay on"}, [&] { run.check(bot.cut(), "the cut failed"); }));
  steps.push_back(action_step(
      "B starts", {"cut"}, [&] { bot.start_b_async(bot.b, bot.dir + "-b"); },
      [&] { return bot.is_ready(bot.b) && bot.subscribed(bot.b); }));
  steps.push_back(action_step(
      "A closes", {"B starts"},
      [&] {
        run.check(is_ok(driver.call(bot.b->client, set_option({"xsuccessor_authorized", 'b'}))), "B isn't authorized");
        bot.close_async(*bot.a);
      },
      [&] { return bot.is_closed(bot.a); }));
  steps.push_back(action_step("B grows", {"A closes"}, [&] { bot.grow(*bot.b); }));
  // done, when the client acknowledged them, or failed the session (vanilla TDLib); between two connections of the
  // session nothing is sent, until the next one
  steps.push_back(action_step(
      "re-send (H9)", {},
      [&] {
        is_carried = bot.server->any_live({bot.S[i]});
        bot.dc->hold_resends(false);
        if (bot.dc->held_resend_count() > 0) {
          bot.dc->release_resends();
        } else if (is_carried) {
          bot.dc->close_connection(bot.K[i], bot.S[i]);
        }
      },
      [&] { return !is_carried || old.are_acked(bot) || !lines_since(from, 0, {"Receive too old"}).empty(); }));
  steps.back().timeout = 15;  // an ordinary acknowledgement leaves within 30 seconds (ACK_DELAY)
  steps.push_back(action_step("new updates", {}, [&] {
    run.check(push_new_updates(bot, i, 401), "no session receives the updates of the key");
  }));
  if (!run.play(steps)) {
    return;
  }
  bool is_failed = !lines_since(from, 0, {"Session failed"}).empty();  // the run failed, only its text can change
  driver.wait(
      [&] {
        string counts;
        return bot.count(bot.a.get(), 'm', 401) + bot.count(bot.b.get(), 'm', 401) != 0 &&
               bot.count(bot.a.get(), 'q', 401) + bot.count(bot.b.get(), 'q', 401) != 0 &&
               other_total(bot, "ir401", counts) != 0 && old.are_acked(bot);
      },
      is_failed ? 3 : 20);
  bool are_acked = old.are_acked(bot) && !in_outbox(bot, old.key_id, old.session_id, old.msg_ids[0]);
  run.check(bot.close_all(), "an instance didn't close");
  for (auto id : {400, 401}) {
    bot.once(run, 'm', id);
    bot.once(run, 'q', id);
    once_other(run, bot, "ir" + td::to_string(id));
  }
  run.check(are_acked, "the old updates weren't acknowledged: the server sends them again on every new connection");
  run.check(lines_since(from, 0, {"Skip too old pushed updates of 1: "}).size() >= old.msg_ids.size(),
            "an old update wasn't logged");
  run.check(lines_since(from, 0, {"Session failed"}).empty() && lines_since(from, 0, {"Receive too old"}).empty(),
            "a session failed");
}

void run_all_orders(const TestRsaKey &rsa, int64 fingerprint, const string &work_dir, const string &only) {
  Driver driver(true);
  Context context{rsa, fingerprint, work_dir};
  td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("get_difference", 2));
  auto want_w = [&](const char *name) {
    return only.empty() || want(only, "orders") || want(only, name);
  };
  if (want_w("W1")) {
    explore("W1", "a push held in a gap at the start of the relay", driver, [&](Run &run) { w1(run, context, false); });
  }
  if (want_w("W1b")) {
    explore("W1b", "a container of two messages held in a gap at the start of the relay", driver,
            [&](Run &run) { w1(run, context, true); });
  }
  if (want_w("W1c")) {
    explore("W1c", "a push on its way to UpdatesManager at the start of the relay", driver,
            [&](Run &run) { w1c(run, context); });
  }
  if (want_w("W2")) {
    explore("W2", "a push parked on #0 at the cut, whose PTS A's getDifference passed", driver,
            [&](Run &run) { w2(run, context); });
  }
  struct Scenario {
    const char *name;
    const char *title;
    std::function<void(Run &)> play;
  };
  vector<Scenario> scenarios = {
      {"W3", "a push parsed by A after it began to close",
       [&](Run &run) {
         w3(run, context);
       }},
      {"W3b", "a push parsed by A after it began to close, acknowledged",
       [&](Run &run) {
         w3b(run, context);
       }},
      {"W4", "the acknowledgement of a held push left with the repair",
       [&](Run &run) {
         w4(run, context);
       }},
      {"W5", "B's forced getDifference passes the parked pushes",
       [&](Run &run) {
         w5(run, context, false);
       }},
      {"W6", "a callback query in a re-sent container with an old seq",
       [&](Run &run) {
         w5(run, context, true);
       }},
      {"W7", "copies during B's first getDifference",
       [&](Run &run) {
         w7(run, context);
       }},
      {"W8", "a cancel after the release of #0",
       [&](Run &run) {
         w8(run, context);
       }},
      {"W9", "the next instance fails after its subscription",
       [&](Run &run) {
         w9(run, context);
       }},
      {"W10", "A never reaches the clean point and is closed by its lifetime",
       [&](Run &run) {
         w10(run, context);
       }},
      {"W11", "a query in flight on #0 at the pause",
       [&](Run &run) {
         w11(run, context);
       }},
      {"W11b", "queries of #0 not sent yet at the pause",
       [&](Run &run) {
         w11b(run, context);
       }},
      {"W12", "an edit and a channel post held in gaps at the start of the relay",
       [&](Run &run) {
         w12(run, context);
       }},
      {"W13", "one message delivered by A and by B",
       [&](Run &run) {
         w13(run, context);
       }},
      {"W14", "the copies before and during the subscription are in order",
       [&](Run &run) {
         w14(run, context);
       }},
      {"W15", "two bots in one process",
       [&](Run &run) {
         w15(run, context);
       }},
      {"W16", "a strict server refuses the continued #0",
       [&](Run &run) {
         w16(run, context);
       }},
      {"W17", "the server forgot a continued session",
       [&](Run &run) {
         w17(run, context);
       }},
      {"W18", "updates without an identity, unacknowledged at A's close",
       [&](Run &run) {
         w18(run, context);
       }},
      {"W18b", "100 unacknowledged callback queries on #0",
       [&](Run &run) {
         w18b(run, context);
       }},
      {"W19", "an update without an identity on two routes",
       [&](Run &run) {
         w19(run, context);
       }},
      {"W20", "a channel becomes private while its update is pending",
       [&](Run &run) {
         w20(run, context);
       }},
      {"W21", "a callback query postponed during getDifference",
       [&](Run &run) {
         w21(run, context);
       }},
      {"W22", "the release of #0 is held, while B's #0 is created",
       [&](Run &run) {
         w22(run, context);
       }},
      {"W23", "B's #0 is created before or after a sync of a watchdog",
       [&](Run &run) {
         w23(run, context, false);
       }},
      {"W23b", "B's growth and the registrations of its keys (TM18)",
       [&](Run &run) {
         w23(run, context, true);
       }},
      {"W24", "a reply target loaded by B (P7)",
       [&](Run &run) {
         w24(run, context);
       }},
      {"W25", "a resize and use_pfs of A in the overlap",
       [&](Run &run) {
         w25(run, context);
       }},
      {"W26", "a QTS update held at the start of the relay",
       [&](Run &run) {
         w26(run, context);
       }},
      {"W26b", "a QTS update fetched again before the authorization of B",
       [&](Run &run) {
         w26b(run, context);
       }},
      {"W29", "a broken journal of the relay after the commit",
       [&](Run &run) {
         w29(run, context);
       }},
      {"W30", "PTS of a channel of a failed next instance",
       [&](Run &run) {
         w30(run, context);
       }},
      {"W27", "a cold restart and an old message again",
       [&](Run &run) {
         w27(run, context);
       }},
      {"W28", "an old seq in normal work",
       [&](Run &run) {
         w28(run, context);
       }},
      {"W31", "a callback query on a session of B in place of one, whose key the server forgot",
       [&](Run &run) {
         w31(run, context, true);
       }},
      {"W31b", "a callback query on a new session of B in place of one, which A didn't hand over",
       [&](Run &run) {
         w31(run, context, false);
       }},
      {"W32", "a getDifference of B in the overlap passes a callback query",
       [&](Run &run) {
         w32(run, context, Overlap::NextInstance);
       }},
      {"W32b", "a getDifference of A in the pause passes a callback query, and a cancel",
       [&](Run &run) {
         w32(run, context, Overlap::Cancel);
       }},
      {"W32c", "a getDifference of A passes a callback query, before or after the relay starts",
       [&](Run &run) {
         w32(run, context, Overlap::StartOfRelay);
       }},
      {"W33", "a getDifference of B in the overlap passes a container held in a gap of seq",
       [&](Run &run) {
         w33(run, context);
       }},
      {"W34", "a callback query on the new session of B's #0, which continues nothing",
       [&](Run &run) {
         w34(run, context);
       }},
      {"W35", "the renewal of the key of a continued session in normal work",
       [&](Run &run) {
         w35(run, context, 1, true);
       }},
      {"W35b", "the renewal of the key of a session, which continues nothing, as in TDLib without td-patch 0008",
       [&](Run &run) {
         w35(run, context, 1, false);
       }},
      {"W35c", "the renewal of the key of the continued #0 in normal work",
       [&](Run &run) {
         w35(run, context, 0, true);
       }},
      {"W36", "the renewal of the key of S_1 in A in every phase of a handover",
       [&](Run &run) {
         w36(run, context, true, 1);
       }},
      {"W36b", "the renewal of the key of #0 in A before its release",
       [&](Run &run) {
         w36(run, context, true, 0);
       }},
      {"W36c", "the renewal of the key of the continued #0 in B, while A runs and after it",
       [&](Run &run) {
         w36(run, context, false, 0);
       }},
      {"W36d", "the same, and the first auth.dropTempAuthKeys after the renewal fails",
       [&](Run &run) {
         w36(run, context, false, 0, true);
       }},
      {"W37", "a handed over session, which B never continues",
       [&](Run &run) {
         w37(run, context, false);
       }},
      {"W37b", "the session, which prepared a key for a next instance, after a cancel",
       [&](Run &run) {
         w37(run, context, true);
       }},
      {"W37c", "a handed over session, which B never continues, and a late reset of xkeep_temp_auth_keys",
       [&](Run &run) {
         w37(run, context, false, true);
       }},
      {"W38", "the answer to a repair with the only copy of the message of the missing PTS",
       [&](Run &run) {
         w38(run, context, RepairWorld::Missing);
       }},
      {"W38b", "the answer to a repair with the only copy of a message after the missing PTS",
       [&](Run &run) {
         w38(run, context, RepairWorld::Next);
       }},
      {"W38c", "the answer to a repair and a push of the same message",
       [&](Run &run) {
         w38(run, context, RepairWorld::InTime);
       }},
      {"W39", "the answer to an own query fills the gap, while the gate waits",
       [&](Run &run) {
         w39(run, context);
       }},
      {"W40", "old updates, which the server sends again in S_1, and new updates, in every phase of a handover",
       [&](Run &run) {
         w40(run, context, 1);
       }},
      {"W40b", "old updates, which the server sends again in #0, and new updates, in every phase of a handover",
       [&](Run &run) {
         w40(run, context, 0);
       }},
  };
  for (auto &scenario : scenarios) {
    if (want_w(scenario.name)) {
      explore(scenario.name, scenario.title, driver, scenario.play);
    }
  }
  string summary;
  for (auto &it : explored) {
    summary += (summary.empty() ? "" : ", ") + it.first + " " + td::to_string(it.second.first);
  }
  std::printf("all orders: %s\n", summary.c_str());
  td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("get_difference", 3));
}

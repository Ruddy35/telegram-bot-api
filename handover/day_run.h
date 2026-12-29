// The day run (included by continuation_test.cpp, --day-seeds=<seed>[,<seed>...] [--day-hours=<hours>]
// [--day-old-share=<0-1>], the part of the lost connections and handovers with old updates instead of that of the seed):
// a bot works for more than a day of the clock of TDLib, so that every main session renews its temporary key at least
// once, with a steady stream of random updates and several hot handovers, with the real TDLib against the fake DC. The
// scenarios of all_orders.h play every order of a few events; none of them lived for a day, so they missed the defect of
// v10.3.6, which begins, when the key of a continued session is renewed. The day run looks for such defects without
// knowing them.
//
// The clock. The test moves both clocks, which TDLib and the fake DC read, together: td::Time::now() with
// td::Time::jump_in_future, and the system clock, td::Clocks::system(), with the clock_gettime of this program
// (system_clock_shift). It moves them by small steps while anything happens (a renewal, a handover, a gap), and by at most
// 15 seconds otherwise, always after every scheduler of the instances handled what was due (Driver::run_all_schedulers).
// 26 hours take about 75 seconds.
//
// The server follows the rules, which the production logs of v10.3.5-v10.3.7 show (VERIFICATION.md, "The renewal of the
// temporary keys" and "Old updates, which the server sends again"):
// - an update is assigned to one of the living keys of the bot, and of the sessions of this key to the one, whose last
//   query outside of invokeWithoutUpdates came last, whether a client reads it or not; a key lives, until it expires or
//   an auth.dropTempAuthKeys without it is handled. Until v10.3.8 the day run chose the session with the last client
//   message instead, and so gave the updates to a session, which a retired instance opened instead of a failed one,
//   although all queries of this session are wrapped: that hid the loss of the updates of the failed one;
// - an update without a known acknowledgement is sent again on every new connection of its session, however old it is;
// - getDifference passes an update assigned to a living key, without returning it (in a half of the seeds it returns a
//   part of them nevertheless, so that TDLib gets both copies), and never returns an update up to the PTS, from which an
//   earlier getDifference or repair of any instance started;
// - a part of the messages is never pushed, and getDifference passes them; only the answer to a repair has them;
// - a repair of one PTS (getDifference with pts_limit) returns the first update after the requested PTS with its own PTS
//   in the state, also one assigned to a living key, whose session nobody reads;
// - auth.dropTempAuthKeys never drops the key, with which it came; what the real server does, isn't known. With
//   --day-drop-own-key it drops this key too, and then a request made before a session replaced its key, but sent in this
//   session with the new key, drops the new key again and again (vanilla TDLib, RESTARTS.md, "Limits");
// - the salts change, a session, which the server forgot, is created anew, a connection can be closed at any time.
//
// The seed decides everything, which the test does and when: the updates (new messages, also with inverted identifiers,
// edits, deletions with pts_count 2, callback queries, channel posts), their delays, so that gaps appear, the messages of
// the bot and their deletions, the late answers of the server, the lost connections, the forgotten sessions, the old
// updates (in three quarters of the seeds, before a part of the lost connections and of the handovers: the server sends
// them again at the cut or in another phase), and the handovers: one starts at the renewal of a key, one is cancelled, in one the next instance fails and a second attempt
// starts. The threads of TDLib and of the fake DC aren't controlled, so the same seed repeats the same schedule, but not
// every interleaving.
//
// The oracle, checked on facts, never on elapsed time:
// - every incoming update reaches the bot exactly once: no instance delivers it twice, at least one, which didn't fail,
//   does. An update may be lost only in the window, which every TDLib has: it was assigned to a key, which its session
//   replaced, before the server handled the first auth.dropTempAuthKeys after the replacement, and the server never
//   returned it; and a callback query in a container with a seq may be lost in normal work, if a getDifference passed the
//   seq, while the container was on its way (RESTARTS.md, "Limits"), but not in a handover; and a message, which only the
//   answer to a repair has, if TDLib never repaired its PTS, because the gap had other ones too. These losses are
//   counted and printed separately;
// - an update, which was delivered before it became old, isn't delivered again, and no main session fails because of old
//   ones; an old one, which the server never sent before, is skipped, unless a getDifference or a repair returns it, in a
//   handover maybe to both instances: such losses are counted and printed (RESTARTS.md, "Limits");
// - every message of the bot is confirmed exactly once, and isn't reported as a new message;
// - auth.dropTempAuthKeys never keeps a replaced key, never drops a key in use, and the server forgets every replaced key
//   long before it expires;
// - nothing, which the td-patches keep, grows: the tables of the sessions, the journal of the relay, the passed ranges.

#include <deque>
#include <memory>
#include <random>

namespace {

struct DayUpdate {
  char kind;      // 'm': message, 'e': edit, 'd': deletion of 2 messages, 'o': message of the bot, 'x': deletion of 2
                  // messages of the bot, 'q': callback query, 'c': channel post
  int64 id;       // of the message or the query
  string key;     // the identity: the kind, the identifier and for an edit its date
  int32 pts = 0;  // the last PTS of the update, 0 for a callback query
  int32 pts_count = 1;
  int64 random_id = 0;
  vector<int32> ids;    // of a deletion
  int32 date = 0;       // of the message; for an edit its own date
  int32 sent_date = 0;  // of an edit: the date of the message
  uint64 key_id = 0;    // the session, to which the server assigned the update
  uint64 session_id = 0;
  double time = 0;    // of the assignment
  uint64 msg_id = 0;  // of the push; 0: the server had no session with the key anymore
  // facts about the replacement of its key: the update was sent after it; or it was sent before, but not acknowledged; the
  // server assigned it, after it handled the first request made after the replacement
  bool is_late = false;
  bool is_unread = false;
  bool is_after_request = false;
  bool is_only_repair = false;  // it is never pushed, and getDifference passes it, but the answer to a repair has it
  bool is_passed = false;       // a getDifference passed it without returning it
  bool is_handed = false;       // the answer to a repair had it
  bool is_returned = false;
  double handed_time = 0;
  int32 seq = 0;               // of the container of a callback query, or 0
  bool is_seq_passed = false;  // the state in an answer of getDifference had this or a later seq
  bool is_seq_passed_in_handover = false;
  bool is_old = false;         // the client received 2100 newer updates in the session, before the server sent it again
  bool is_never_sent = false;  // or before the server sent it at all
};

class DayRandom {
 public:
  explicit DayRandom(uint64 seed) : rng_(seed) {
  }
  double uniform(double from, double to) {
    return std::uniform_real_distribution<double>(from, to)(rng_);
  }
  double exponential(double mean) {
    return std::exponential_distribution<double>(1 / mean)(rng_);
  }
  int number(int from, int to) {
    return std::uniform_int_distribution<int>(from, to)(rng_);
  }
  bool chance(double probability) {
    return uniform(0, 1) < probability;
  }

 private:
  std::mt19937_64 rng_;
};

class DayRun {
 public:
  DayRun(Driver &driver, const TestRsaKey &rsa, int64 fingerprint, const string &work_dir, uint64 seed, double hours,
         bool drop_own_key, double old_share, int bot)
      : driver_(driver)
      , bot_(bot)
      , seed_(seed)
      , hours_(hours)
      , schedule_random_(seed * 4)
      , update_random_(seed * 4 + 1)
      , handover_random_(seed * 4 + 2)
      , clock_random_(seed * 4 + 3)
      , old_random_(seed + 0x6f6c64)
      , dir_(work_dir + "/day-" + str(seed)) {
    server_ = create_server(rsa, fingerprint, bot);
    dc_ = server_->dc.get();
    server_->keeps_requesting_key = !drop_own_key;
    old_share_ = old_share >= 0 ? old_share : old_random_.chance(0.25) ? 0 : old_random_.uniform(0.3, 1);
    trace_.open(work_dir + "/day-" + str(seed) + ".trace");
  }
  DayRun(const DayRun &) = delete;
  DayRun &operator=(const DayRun &) = delete;

  ~DayRun() {
    driver_.on_update = nullptr;
    for (auto &it : instances_) {
      if (!it.second.instance->closed) {
        close_instance(driver_, *it.second.instance);
      }
    }
    dc_->stop();
  }

  bool run() {
    auto real_start = real_now();
    if (start()) {
      while (now() < end_ && !is_aborted_) {
        advance();
      }
      finish();
    }
    report(real_now() - real_start);
    return violations_.empty();
  }

 private:
  struct DayInstance {
    td::unique_ptr<Instance> instance;
    string name;
    bool is_failed = false;  // its Client never delivered its updates to the bot
    double close_time = 0;
    bool is_subscribed = false;
    bool has_state = false;   // it received its first update state
    bool knows_user = false;  // it received a message of the user, so that it can send messages to the user
    size_t opened = 0;        // main sessions
    std::map<string, int> got;
  };
  struct Session {
    uint64 key_id = 0;
    int client = 0;
    double key_time = 0;  // when it got the key
  };
  struct DropRequest {  // of TDLib
    std::set<uint64> except;
    double time = 0;
  };
  struct ReplacedKey {
    uint64 session_id = 0;
    uint64 new_key_id = 0;  // 0: the session ended
    int client = 0;
    double time = 0;                  // the Session has no connection with the key anymore
    int request_count = 0;            // the requests made after it, which keep the key
    bool is_request_handled = false;  // the server handled the first auth.dropTempAuthKeys, which TDLib made after it
    bool is_forgotten = false;
  };
  struct Phase {
    string name;
    std::function<void()> start;
    std::function<bool()> done;
    double delay = 0;  // seconds of the clock after the phase
  };
  struct Send {
    string text;
    int client = 0;
    int64 message_id = 0;  // of TDLib, after the confirmation
    int confirmed = 0;
    bool is_deleted = false;
  };
  struct PendingAnswer {
    WireMessage query;
    string answer;
  };

  Driver &driver_;
  int bot_;
  uint64 seed_;
  double hours_;
  // the steps of the clock depend on the time, which the threads take, so they don't use the randomness of the schedule
  DayRandom schedule_random_;
  DayRandom update_random_;
  DayRandom handover_random_;
  DayRandom clock_random_;
  DayRandom old_random_;  // of the old updates and of the queries of the bot, so that the rest of a seed doesn't change
  string dir_;
  td::unique_ptr<Server> server_;
  FakeDc *dc_ = nullptr;
  std::ofstream trace_;
  double start_ = 0;
  double end_ = 0;
  bool is_aborted_ = false;
  std::map<string, int> violations_;  // by their kind
  std::map<string, int> counts_;      // of the main thread

  // the state of the server, under server_->mutex
  std::map<string, int> server_counts_;
  std::deque<DayUpdate> updates_;            // its elements don't move
  std::map<uint64, DayUpdate *> by_msg_id_;  // of the pushes
  std::map<int32, size_t> by_pts_;
  std::map<int32, size_t> posts_;
  int32 pts_ = 100;
  int32 channel_pts_ = 10;
  int32 last_message_id_ = 100;
  vector<size_t> containers_;  // the updates in containers with a seq
  size_t passed_seq_ = 0;      // the number of those, whose seq a state passed
  bool is_handover_ = false;
  std::map<int64, size_t> own_;  // random_id -> the message of the bot
  std::multimap<double, PendingAnswer> answers_;
  std::map<uint64, double> key_expires_;
  size_t created_key_count_ = 0;

  // the main thread
  std::multimap<double, std::function<void()>> schedule_;
  std::multimap<double, size_t> pushes_;  // the delayed pushes
  std::map<int, DayInstance> instances_;
  int current_ = 0;  // the client of the instance, which gets the requests
  int next_ = 0;     // the next instance of a running handover
  int64 instance_count_ = 0;
  std::map<uint64, Session> sessions_;  // the main sessions, which an instance uses or is going to continue
  std::map<uint64, ReplacedKey> replaced_;
  vector<DropRequest> requests_;
  std::map<uint64, int> dropped_new_keys_;  // by the session
  vector<uint64> closed_sessions_;
  std::set<uint64> handed_over_sessions_;
  bool is_finishing_ = false;
  std::deque<Phase> phases_;
  bool is_phase_started_ = false;
  double phase_at_ = 0;
  double phase_start_ = 0;
  string handover_;  // its description
  bool can_send_ = true;
  double dense_until_ = 0;
  double last_event_ = 0;
  std::map<string, double> undelivered_;  // the updates on their way and the time of their creation
  int running_get_differences_ = 0;
  uint64 activity_ = 0;
  double busy_until_ = 0;
  size_t log_pos_ = 0;
  size_t drop_pos_ = 0;
  int burst_ = 0;
  vector<Send> sends_;
  std::map<string, size_t> send_by_text_;
  int64 size_request_ = 0;
  int size_failures_ = 0;  // consecutive
  int former_records_ = handed_over_record_count();  // in the table of the process, of the bots of the previous seeds
  std::set<uint64> all_handed_over_sessions_;
  int64 last_query_id_ = 1000000;
  bool has_seq_ = false;     // a part of the callback queries comes in containers with a seq
  double old_share_ = 0;     // the part of the lost connections and handovers with old updates
  vector<uint64> old_sessions_;  // with old updates, which the server didn't send again yet
  int old_waiting_ = 0;          // the sessions, whose updates aren't old yet
  int command_count_ = 0;
  double return_given_ = 0;  // the part of the updates of living keys, which getDifference returns nevertheless

  // ---------------------------------------------------------------- randomness
  // the randomness of the server depends only on the query, not on the order, in which its threads get the queries
  double server_random(int64 value) const {
    std::mt19937_64 rng(seed_ * 1000003 + static_cast<uint64>(value));
    rng.discard(3);
    return std::uniform_real_distribution<double>(0, 1)(rng);
  }

  void trace(const string &text) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%10.3f %.3f ", now() - start_, now());
    trace_ << buf << text << "\n";
  }
  // the first violations of every kind are printed, all of them are in the trace
  void violation(const string &kind, const string &text) {
    trace("VIOLATION " + kind + ": " + text);
    if (++violations_[kind] <= 4) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "%.1f h: ", (now() - start_) / 3600);
      std::printf("  [day] seed %s FAIL at %s%s\n", str(seed_).c_str(), buf, (kind + ": " + text).c_str());
      std::fflush(stdout);
    }
  }

  // ---------------------------------------------------------------- the server, under server_->mutex
  string tl_update(const DayUpdate &u, bool is_answer) const {
    switch (u.kind) {
      case 'm':
        return tl_update_new_message(tl_day_message(u), u.pts);
      case 'e':  // updateEditMessage
        return Tl().i32(0xe40370a3).raw(tl_day_message(u)).i32(static_cast<uint32>(u.pts)).i32(1).s;
      case 'd':
      case 'x': {  // updateDeleteMessages; in an answer of getDifference its pts_count is 0
        vector<string> ids;
        for (auto id : u.ids) {
          ids.push_back(Tl().i32(static_cast<uint32>(id)).s);
        }
        auto pts_count = static_cast<uint32>(is_answer ? 0 : u.pts_count);
        return Tl().i32(0xa20db0e5).vec(ids).i32(static_cast<uint32>(u.pts)).i32(pts_count).s;
      }
      default:
        return string();
    }
  }
  string tl_day_message(const DayUpdate &u) const {
    if (u.kind == 'e') {
      return Tl()
          .i32(0x7600b9d3)
          .i32(1u << 15)
          .i32(0)
          .i32(static_cast<uint32>(u.id))
          .i32(0x59511722)
          .i64(static_cast<uint64>(USER_ID))
          .i32(static_cast<uint32>(u.sent_date))
          .raw(tl_string("edit " + td::to_string(u.date)))
          .i32(static_cast<uint32>(u.date))
          .s;
    }
    if (u.kind == 'o') {  // out, from_id
      return Tl()
          .i32(0x7600b9d3)
          .i32(2 | 256)
          .i32(0)
          .i32(static_cast<uint32>(u.id))
          .i32(0x59511722)
          .i64(static_cast<uint64>(123456 + bot_))
          .i32(0x59511722)
          .i64(static_cast<uint64>(USER_ID))
          .i32(static_cast<uint32>(u.date))
          .raw(tl_string(u.key))
          .s;
    }
    return tl_message(static_cast<int32>(u.id), USER_ID, u.date, "message " + td::to_string(u.id));
  }
  string push_body(const DayUpdate &u, int32 seq = 0) {
    if (u.kind == 'q') {
      return tl_updates({tl_update_bot_callback_query(u.id, USER_ID, 5, "q" + td::to_string(u.id))}, u.date,
                        {tl_user(USER_ID)}, seq);
    }
    if (u.kind == 'c') {
      return tl_one_update(*server_,
                           Tl().i32(0x62ba04d9)
                               .raw(tl_channel_post(*server_, static_cast<int32>(u.id)))
                               .i32(static_cast<uint32>(u.pts))
                               .i32(1)
                               .s,
                           {tl_channel(*server_)});
    }
    return tl_updates({tl_update(u, false)}, u.date, {tl_user(USER_ID)});
  }
  // difference or differenceSlice with the updates
  string tl_day_difference(bool is_slice, const vector<const DayUpdate *> &updates, int32 pts) const {
    vector<string> messages;
    vector<string> others;
    for (auto *u : updates) {
      if (u->kind == 'm' || u->kind == 'o') {
        messages.push_back(tl_day_message(*u));
      } else {
        others.push_back(tl_update(*u, true));
      }
      if (u->kind == 'o') {  // updateMessageID
        others.push_back(tl_update_message_id(static_cast<int32>(u->id), u->random_id));
      }
    }
    return Tl()
        .i32(is_slice ? 0xa8fb1981 : 0x00f49ca0)
        .vec(messages)
        .vec({})
        .vec(others)
        .vec({})
        .vec({tl_user(USER_ID)})
        .raw(tl_updates_state(pts, 50, server_->date, server_->state_seq))
        .s;
  }
  DayUpdate &add_update(char kind, int64 id, int32 pts_count) {
    updates_.emplace_back();
    auto &u = updates_.back();
    u.kind = kind;
    u.id = id;
    u.pts_count = pts_count;
    u.date = static_cast<int32>(now());
    u.time = now();
    u.key = string(1, kind) + td::to_string(id);
    server_->date = u.date;
    if (kind == 'c') {
      u.pts = ++channel_pts_;
      posts_[u.pts] = updates_.size() - 1;
    } else if (kind != 'q') {
      pts_ += pts_count;
      u.pts = pts_;
      by_pts_[u.pts] = updates_.size() - 1;
      server_->state_pts = pts_;
    }
    server_counts_[string("updates ") + kind]++;
    return u;
  }

  // the seq of the state passes the containers, which are still on their way
  void on_state_seq_sent() {
    for (; passed_seq_ < containers_.size(); passed_seq_++) {
      auto &u = updates_[containers_[passed_seq_]];
      u.is_seq_passed = true;
      u.is_seq_passed_in_handover = is_handover_;
    }
  }
  bool on_query(FakeDc &dc, const WireMessage &m) {
    if (m.name == "updates.getDifference" || m.name == "updates.getState") {
      on_state_seq_sent();
    }
    if (m.name == "updates.getDifference") {
      auto requested = m.int_args.empty() ? 0 : m.int_args[0];
      auto from = std::max(requested, server_->requested_pts);
      server_->requested_pts = from;
      vector<const DayUpdate *> returned;
      string answer;
      auto it = by_pts_.upper_bound(from);
      if (m.tag == "pts_limit") {
        server_counts_["repairs"]++;
        if (it == by_pts_.end()) {
          answer = tl_difference_empty(server_->date, server_->state_seq);
        } else {
          auto &u = updates_[it->second];
          u.is_handed = true;
          u.handed_time = now();
          answer = tl_day_difference(true, {&u}, u.pts);
        }
      } else {
        server_counts_["getDifferences"]++;
        int32 state_pts = from;
        size_t count = 0;
        for (; it != by_pts_.end() && count < 50; ++it, count++) {
          auto &u = updates_[it->second];
          state_pts = u.pts;
          bool is_given = u.is_handed || server_->bound_keys.count(u.key_id) != 0;
          if (u.is_only_repair || (is_given && server_random(requested * 1000ll + u.pts) >= return_given_)) {
            u.is_passed = true;
          } else {
            u.is_returned = true;
            returned.push_back(&u);
          }
        }
        for (auto passed = by_pts_.upper_bound(requested); passed != by_pts_.upper_bound(from); ++passed) {
          updates_[passed->second].is_passed = true;
        }
        if (pts_ <= requested) {
          answer = tl_difference_empty(server_->date, server_->state_seq);
        } else {
          answer = tl_day_difference(it != by_pts_.end(), returned, std::max(state_pts, requested));
        }
      }
      dc.send_result_to_session(m.session_id, m.msg_id, answer, m.key_id);
      return true;
    }
    if (m.name == "updates.getChannelDifference") {
      server_counts_["getChannelDifferences"]++;
      int32 pts = m.int_args.empty() ? 0 : m.int_args[0];
      vector<string> posts;
      for (auto it = posts_.upper_bound(pts); it != posts_.end(); ++it) {
        posts.push_back(tl_channel_post(*server_, static_cast<int32>(updates_[it->second].id)));
      }
      auto answer = channel_pts_ > pts ? Tl().i32(0x2064674e)
                                             .i32(3)
                                             .i32(static_cast<uint32>(channel_pts_))
                                             .i32(30)
                                             .vec(posts)
                                             .vec({})
                                             .vec({tl_channel(*server_)})
                                             .vec({tl_user(USER_ID)})
                                             .s
                                       : Tl().i32(0x3e11affb).i32(3).i32(static_cast<uint32>(pts)).i32(30).s;
      dc.send_result_to_session(m.session_id, m.msg_id, answer, m.key_id);
      return true;
    }
    if (m.name == "messages.sendMessage" && m.long_args.size() == 2) {
      auto random_id = m.long_args[1];
      auto it = own_.find(random_id);
      if (it == own_.end()) {
        auto &u = add_update('o', ++last_message_id_, 1);
        u.key = m.tag;
        u.random_id = random_id;
        u.key_id = m.key_id;
        u.session_id = m.session_id;
        it = own_.emplace(random_id, updates_.size() - 1).first;
      } else {
        server_counts_["repeated sends"]++;
      }
      auto &u = updates_[it->second];
      return answer_later(dc, m, tl_short_sent_message(static_cast<int32>(u.id), u.pts, u.date), random_id);
    }
    if (m.name == "messages.deleteMessages") {  // messages.affectedMessages pts:int pts_count:int
      auto it = own_.find(static_cast<int64>(m.msg_id));
      if (it == own_.end()) {
        auto &u = add_update('x', last_message_id_, 2);
        u.key_id = m.key_id;
        u.session_id = m.session_id;
        it = own_.emplace(static_cast<int64>(m.msg_id), updates_.size() - 1).first;
      }
      auto &u = updates_[it->second];
      return answer_later(dc, m, Tl().i32(0x84d19185).i32(static_cast<uint32>(u.pts)).i32(2).s,
                          static_cast<int64>(m.msg_id));
    }
    return false;
  }
  // a part of the answers is late, so that other updates come before the result of the request
  bool answer_later(FakeDc &dc, const WireMessage &m, const string &answer, int64 value) {
    auto random = server_random(value);
    if (random < 0.5) {
      dc.send_result_to_session(m.session_id, m.msg_id, answer, m.key_id);
    } else {
      answers_.emplace(now() + (random < 0.9 ? random - 0.5 : 20 * (random - 0.9)), PendingAnswer{m, answer});
    }
    return true;
  }

  // the main session of every living key, to which the server assigns the updates of the key; a key, whose sessions made
  // no query outside of invokeWithoutUpdates, gets none
  vector<std::pair<uint64, uint64>> receivers() {
    std::map<uint64, std::pair<uint64, uint64>> best;  // key_id -> (the number of the query, session_id)
    for (auto &info : dc_->sessions()) {
      if (server_->bound_keys.count(info.key_id) != 0 && info.last_update_query != 0) {
        auto &value = best[info.key_id];
        value = std::max(value, std::make_pair(info.last_update_query, info.session_id));
      }
    }
    vector<std::pair<uint64, uint64>> result;
    for (auto &it : best) {
      result.emplace_back(it.first, it.second.second);
    }
    return result;
  }

  // ---------------------------------------------------------------- the updates of the server, the main thread
  void push(DayUpdate &u, double delay) {
    auto all = receivers();
    if (all.empty()) {
      return violation("no session", "the server knows no session of the bot");
    }
    if (u.kind != 'd') {
      undelivered_[u.key] = now();
    }
    auto receiver = all[static_cast<size_t>(update_random_.number(0, static_cast<int>(all.size()) - 1))];
    u.key_id = receiver.first;
    u.session_id = receiver.second;
    auto replaced = replaced_.find(u.key_id);
    u.is_after_request = replaced != replaced_.end() && replaced->second.is_request_handled;
    if (delay > 0) {
      pushes_.emplace(now() + delay, updates_.size() - 1);  // the update was just added
    } else {
      send_push(u);
    }
    trace("update " + u.key + " PTS " + td::to_string(u.pts) + " to key " + str(u.key_id) +
          (replaced_.count(u.key_id) != 0 ? " (replaced)" : "") + " delay " + td::to_string(delay));
  }
  void send_push(DayUpdate &u) {
    int32 seq = 0;
    if (u.kind == 'q' && has_seq_ && update_random_.chance(0.2)) {
      seq = ++server_->state_seq;
      u.seq = seq;
      containers_.push_back(updates_.size() - 1);  // a callback query is pushed at once
    }
    u.is_late = replaced_.count(u.key_id) != 0;
    u.msg_id = dc_->push_to_session(u.key_id, u.session_id, push_body(u, seq));
    if (u.msg_id != 0) {
      by_msg_id_[u.msg_id] = &u;
    }
  }
  // ---------------------------------------------------------------- old updates
  // some updates of one or two main sessions become old: the acknowledgements of the first copy are lost, or the server
  // doesn't send it at all, and then the session gets 2100 newer updates; returns after how many seconds the server may
  // send them again, or 0
  double create_old_updates() {
    if (!old_random_.chance(old_share_) || !handover_.empty() || !old_sessions_.empty()) {
      return 0;
    }
    vector<uint64> sessions;
    for (auto &it : sessions_) {
      if (it.second.client == current_ && it.second.key_id != 0 && replaced_.count(it.second.key_id) == 0) {
        sessions.push_back(it.first);
      }
    }
    if (sessions.empty()) {
      return 0;
    }
    for (int i = old_random_.number(1, 2); i > 0; i--) {
      auto session_id = sessions[static_cast<size_t>(old_random_.number(0, static_cast<int>(sessions.size()) - 1))];
      for (int j = old_random_.number(1, 4); j > 0; j--) {
        create_old_update(session_id);
      }
      old_sessions_.push_back(session_id);
      old_waiting_++;
      schedule_.emplace(now() + 5, [this, session_id] { send_newer_updates(session_id); });
    }
    dense_until_ = std::max(dense_until_, now() + 8);
    return old_random_.chance(0.5) ? old_random_.uniform(8, 60) : old_random_.uniform(60, 1800);
  }
  void create_old_update(uint64 session_id) {
    std::lock_guard<std::mutex> guard(server_->mutex);
    auto random = old_random_.uniform(0, 1);
    DayUpdate *update = nullptr;
    if (random < 0.6) {
      update = &add_update('m', ++last_message_id_, 1);
    } else if (random < 0.8 || posts_.empty()) {
      update = &add_update('q', ++last_query_id_, 0);
    } else {
      update = &add_update('c', 1 + static_cast<int64>(posts_.size()), 1);
    }
    auto &u = *update;
    u.is_old = true;
    u.is_never_sent = old_random_.chance(0.5);
    u.key_id = sessions_[session_id].key_id;
    u.session_id = session_id;
    if (u.is_never_sent) {
      u.msg_id = dc_->queue_to_session(u.key_id, session_id, push_body(u));
    } else {
      undelivered_[u.key] = now();
      u.msg_id = dc_->push_to_session(u.key_id, session_id, push_body(u), true);
    }
    if (u.msg_id != 0) {
      by_msg_id_[u.msg_id] = &u;
    }
    counts_[string("old updates ") + (u.is_never_sent ? "never sent before " : "sent again ") + u.kind]++;
    trace("old update " + u.key + " PTS " + td::to_string(u.pts) + " to session " + str(session_id) +
          (u.is_never_sent ? ", not sent" : ", its acknowledgement is lost"));
  }
  void send_newer_updates(uint64 session_id) {
    std::lock_guard<std::mutex> guard(server_->mutex);
    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) {
      dc_->send_newer_updates(it->second.key_id, session_id, 2100, tl_updates({}, server_->date));
      trace("newer updates to session " + str(session_id));
    }
    schedule_.emplace(now() + 1, [this, session_id, tries = 0] { accept_old_acks(session_id, tries); });
  }
  // the acknowledgements of the first copies come with those of the newer updates; those of the next copies count
  void accept_old_acks(uint64 session_id, int tries) {
    std::lock_guard<std::mutex> guard(server_->mutex);
    for (auto &u : updates_) {
      if (u.is_old && !u.is_never_sent && u.session_id == session_id && u.msg_id != 0 && !dc_->is_acked(u.msg_id) &&
          tries < 30) {
        schedule_.emplace(now() + 1, [this, session_id, tries] { accept_old_acks(session_id, tries + 1); });
        return;
      }
    }
    for (auto &u : updates_) {
      if (u.is_old && u.session_id == session_id && u.msg_id != 0) {
        dc_->find_acks(u.msg_id);
      }
    }
    old_waiting_--;
  }
  // the connections of the sessions with old updates are lost, so the server sends them again on the next ones
  void resend_old_updates() {
    if (old_waiting_ > 0) {
      schedule_.emplace(now() + 1, [this] { resend_old_updates(); });
      return;
    }
    for (auto session_id : old_sessions_) {
      auto it = sessions_.find(session_id);
      if (it != sessions_.end() && dc_->close_connection(it->second.key_id, session_id)) {
        trace("close the connection of session " + str(session_id) + " with old updates");
      }
    }
    old_sessions_.clear();
    dense_until_ = std::max(dense_until_, now() + 6);
  }
  // an ordinary query of the bot in one of the main sessions; a retired instance wraps it in invokeWithoutUpdates
  void send_command_query() {
    vector<td_api::object_ptr<td_api::botCommand>> commands;
    commands.push_back(
        td_api::make_object<td_api::botCommand>("c" + td::to_string(++command_count_), "command", false));
    driver_.send(current_, td_api::make_object<td_api::setCommands>(nullptr, string(), std::move(commands)));
  }
  void schedule_command_queries() {
    if (now() > end_ - 30) {
      return;
    }
    send_command_query();
    schedule_.emplace(now() + (is_dense() ? old_random_.uniform(0.3, 1.2) : old_random_.uniform(20, 400)),
                      [this] { schedule_command_queries(); });
  }

  // the delay of a push: most of them are sent at once
  double random_delay() {
    auto random = update_random_.uniform(0, 1);
    return random < 0.75 ? 0 : random < 0.95 ? update_random_.uniform(0.05, 0.6) : update_random_.uniform(0.6, 4);
  }

  void create_random_update() {
    last_event_ = now();
    auto random = update_random_.uniform(0, 1);
    if (random >= 0.9) {
      return create_request();
    }
    std::lock_guard<std::mutex> guard(server_->mutex);
    if (random < 0.5) {
      if (update_random_.chance(0.15)) {  // two messages, whose identifiers are inverted
        auto first = last_message_id_ + 2;
        auto second = last_message_id_ + 1;
        last_message_id_ += 2;
        push(add_update('m', first, 1), random_delay());
        push(add_update('m', second, 1), random_delay());
      } else if (update_random_.chance(0.06)) {
        // the next update is pushed: a message with a lesser identifier, or a deletion with pts_count 2, as in many gaps of
        // the production logs
        bool is_inverted = update_random_.chance(0.5);
        last_message_id_ += is_inverted ? 2 : 1;
        auto &u = add_update('m', last_message_id_, 1);
        u.is_only_repair = true;
        undelivered_[u.key] = now();
        trace("update " + u.key + " PTS " + td::to_string(u.pts) + " only for a repair");
        if (is_inverted) {
          push(add_update('m', last_message_id_ - 1, 1), 0);
        } else if (update_random_.chance(0.6)) {
          create_deletion();
        }
      } else {
        last_message_id_ += update_random_.chance(0.1) ? update_random_.number(2, 5) : 1;
        push(add_update('m', last_message_id_, 1), random_delay());
      }
    } else if (random < 0.6) {
      create_edit();
    } else if (random < 0.67) {
      create_deletion();
    } else if (random < 0.82) {
      push(add_update('q', ++last_query_id_, 0), 0);
    } else if (posts_.empty()) {
      push(add_update('c', 1, 1), 0);
    } else if (is_delivered("c1")) {  // TDLib finds gaps only after it knows the PTS of the channel
      push(add_update('c', 1 + static_cast<int64>(posts_.size()), 1), random_delay());
    }
  }
  bool is_failed_instance(double time) const {
    return std::any_of(instances_.begin(), instances_.end(), [time](const auto &it) {
      return it.second.is_failed && it.second.instance->start < time && time < it.second.close_time;
    });
  }
  // the instances, whose updates reach the bot, delivered it more than once
  bool is_delivered_again(const string &key) const {
    int result = 0;
    for (auto &it : instances_) {
      if (!it.second.is_failed && it.second.got.count(key) != 0) {
        result += it.second.got.at(key);
      }
    }
    return result > 1;
  }
  bool is_delivered(const string &key) const {
    for (auto &it : instances_) {
      if (!it.second.is_failed && it.second.got.count(key) != 0) {
        return true;
      }
    }
    return false;
  }
  // a message of the user, which the bot received and which isn't edited or deleted yet
  DayUpdate *old_message() {
    for (int attempt = 0; attempt < 10; attempt++) {
      auto count = static_cast<int>(std::min<size_t>(updates_.size(), 200));
      if (count == 0) {
        return nullptr;
      }
      auto &u = updates_[updates_.size() - static_cast<size_t>(update_random_.number(1, count))];
      if (u.kind == 'm' && u.ids.empty() && is_delivered(u.key)) {
        u.ids.push_back(1);
        return &u;
      }
    }
    return nullptr;
  }
  void create_edit() {
    auto *message = old_message();
    if (message == nullptr) {
      return;
    }
    auto date = message->date;
    auto &u = add_update('e', message->id, 1);
    u.sent_date = date;
    u.key += "/" + td::to_string(u.date);
    push(u, random_delay());
  }
  void create_deletion() {
    auto *first = old_message();
    auto *second = old_message();
    if (first == nullptr || second == nullptr) {
      return;
    }
    vector<int32> ids{static_cast<int32>(first->id), static_cast<int32>(second->id)};
    auto &u = add_update('d', first->id, 2);
    u.key += "/" + td::to_string(u.pts);
    u.ids = std::move(ids);
    push(u, random_delay());
  }

  // a request of the bot: a message to the user or the deletion of two of its messages
  void create_request() {
    auto &instance = instances_[current_];
    if (!can_send_ || !instance.knows_user) {
      return;
    }
    vector<size_t> old;
    for (size_t i = sends_.size(); i > 0 && old.size() < 2; i--) {
      auto &send = sends_[i - 1];
      if (send.client == current_ && send.confirmed == 1 && !send.is_deleted) {
        old.push_back(i - 1);
      }
    }
    if (old.size() == 2 && update_random_.chance(0.3)) {
      for (auto i : old) {
        sends_[i].is_deleted = true;
      }
      driver_.send(current_, td_api::make_object<td_api::deleteMessages>(
                                 USER_ID, vector<int64>{sends_[old[0]].message_id, sends_[old[1]].message_id}, true));
      return;
    }
    Send send;
    send.text = "own " + td::to_string(sends_.size());
    send.client = current_;
    trace("send " + send.text);
    driver_.send(
        current_,
        td_api::make_object<td_api::sendMessage>(
            USER_ID, nullptr, nullptr, nullptr, nullptr,
            td_api::make_object<td_api::inputMessageText>(
                td_api::make_object<td_api::formattedText>(send.text, vector<td_api::object_ptr<td_api::textEntity>>()),
                nullptr, false)));
    send_by_text_[send.text] = sends_.size();
    sends_.push_back(std::move(send));
  }
  size_t unconfirmed_sends(int client) const {
    return static_cast<size_t>(std::count_if(sends_.begin(), sends_.end(), [client](const Send &send) {
      return send.client == client && send.confirmed == 0;
    }));
  }

  // ---------------------------------------------------------------- the updates of TDLib
  static string text_of(const td_api::message &message) {
    if (message.content_ == nullptr || message.content_->get_id() != td_api::messageText::ID) {
      return string();
    }
    return static_cast<const td_api::messageText &>(*message.content_).text_->text_;
  }
  void on_got(DayInstance &instance, const string &key) {
    trace("  got " + key + " by " + instance.name);
    last_event_ = now();
    if (!instance.is_failed) {
      undelivered_.erase(key);
    }
    if (++instance.got[key] == 2) {
      violation("delivered twice", key + " was delivered twice by " + instance.name);
    }
    counts_["delivered"]++;
  }
  void on_update(int client, const td_api::Object &object) {
    auto it = instances_.find(client);
    if (it == instances_.end()) {
      return;
    }
    auto &instance = it->second;
    switch (object.get_id()) {
      case td_api::updateNewMessage::ID: {
        auto &message = *static_cast<const td_api::updateNewMessage &>(object).message_;
        if (message.is_outgoing_) {
          auto send = send_by_text_.find(text_of(message));
          if (send != send_by_text_.end() && sends_[send->second].client == client &&
              message.sending_state_ == nullptr) {
            violation("own message", "the message '" + text_of(message) + "' of the bot was reported as a new one by " +
                                         instance.name);
          }
          return;
        }
        instance.knows_user |= message.chat_id_ == USER_ID;
        return on_got(instance, (message.chat_id_ == USER_ID ? "m" : "c") + td::to_string(message.id_ >> 20));
      }
      case td_api::updateMessageEdited::ID: {
        auto &update = static_cast<const td_api::updateMessageEdited &>(object);
        if (update.chat_id_ == USER_ID && update.edit_date_ != 0) {
          on_got(instance, "e" + td::to_string(update.message_id_ >> 20) + "/" + td::to_string(update.edit_date_));
        }
        return;
      }
      case td_api::updateNewCallbackQuery::ID:
        return on_got(instance, "q" + td::to_string(static_cast<const td_api::updateNewCallbackQuery &>(object).id_));
      case td_api::updateMessageSendSucceeded::ID: {
        auto &message = *static_cast<const td_api::updateMessageSendSucceeded &>(object).message_;
        auto send = send_by_text_.find(text_of(message));
        if (send == send_by_text_.end()) {
          return violation("own message", "an unknown message '" + text_of(message) + "' was confirmed");
        }
        trace("  confirmed " + send->first);
        sends_[send->second].message_id = message.id_;
        if (++sends_[send->second].confirmed == 2) {
          violation("own message", "the message '" + send->first + "' was confirmed twice");
        }
        return;
      }
      case td_api::updateMessageSendFailed::ID: {
        auto &update = static_cast<const td_api::updateMessageSendFailed &>(object);
        return violation("own message", "the message '" + text_of(*update.message_) +
                                            "' of the bot failed: " + update.error_->message_);
      }
      default:
        return;
    }
  }

  // ---------------------------------------------------------------- the lines of TDLib
  void process_log() {
    auto closed_sessions = std::move(closed_sessions_);
    closed_sessions_.clear();
    vector<string> lines;
    {
      std::lock_guard<std::mutex> guard(log_mutex);
      for (; log_pos_ < log_lines.size(); log_pos_++) {
        lines.push_back(log_lines[log_pos_].text);
      }
    }
    for (auto &line : lines) {
      process_line(line);
    }
    for (auto session_id : closed_sessions) {
      if (handed_over_sessions_.count(session_id) == 0) {
        on_session_abandoned(session_id);
      }
    }
  }
  void process_line(const string &line) {
    auto client = static_cast<int>(parse_after(line, "[#"));
    if (line.find("Skip too old pushed ") != string::npos) {
      counts_[handover_.empty() ? "skipped old updates in normal work" : "skipped old updates in handovers"]++;
      trace("skipped" + line.substr(line.find(" updates of ")));
    }
    if (line.find("Session failed: ") != string::npos) {
      violation("failed session", line.substr(line.find("Session failed: ")));
    }
    if (line.find("Generate new session_id ") != string::npos && line.find("for main DC2") != string::npos) {
      on_session_opened(client, parse_after(line, "Generate new session_id "), parse_after(line, "temp auth key "),
                        true);
    } else if (line.find("Continue session_id ") != string::npos) {
      on_session_opened(client, parse_after(line, "Continue session_id "), parse_after(line, "of temp auth key "),
                        false);
    } else if (line.find("Close ") != string::npos && line.find(" main session_id ") != string::npos) {
      // the line about its handover follows at once, if it is handed over
      auto session_id = parse_after(line, " main session_id ");
      handed_over_sessions_.erase(session_id);
      closed_sessions_.push_back(session_id);
    } else if (line.find("Hand over session_id ") != string::npos) {
      auto session_id = parse_after(line, "Hand over session_id ");
      handed_over_sessions_.insert(session_id);
      all_handed_over_sessions_.insert(session_id);
    } else if (line.find("Drop handed over session_id ") != string::npos &&
               line.find(", which expired ") != string::npos) {
      // the last instance of a former bot closed without a next one
      if (all_handed_over_sessions_.count(parse_after(line, "Drop handed over session_id ")) == 0) {
        former_records_--;
        counts_["expired sessions of former bots"]++;
      }
    } else if (line.find("Update auth key in session_id ") != string::npos) {
      auto new_key_id = parse_after(line.substr(line.find("Update auth key in session_id ") + 30), " to ");
      if (new_key_id != 0) {
        on_key_replaced(client, parse_after(line, "Update auth key in session_id "), new_key_id);
      }
    } else if (line.find("Start auth_dropTempAuthKeys except keys ") != string::npos) {
      counts_["auth.dropTempAuthKeys"]++;
      DropRequest request;
      request.time = now();
      auto list = line.substr(line.find("except keys ") + 12);
      for (size_t pos = 0; pos < list.size(); pos++) {
        if (list[pos] == '-' || std::isdigit(static_cast<unsigned char>(list[pos])) != 0) {
          char *end = nullptr;
          request.except.insert(static_cast<uint64>(std::strtoll(list.c_str() + pos, &end, 10)));
          pos = static_cast<size_t>(end - list.c_str());
        }
      }
      for (auto key_id : request.except) {
        auto it = replaced_.find(key_id);
        // the first request can come, when the watchdog knows already the new key, but not the end of the former one
        if (it != replaced_.end() && ++it->second.request_count == 2) {
          violation("replaced key in the except list", "auth.dropTempAuthKeys keeps the key " + str(key_id) +
                                                           ", which session_id " + str(it->second.session_id) +
                                                           " replaced " + td::to_string(now() - it->second.time) +
                                                           " seconds ago");
        }
      }
      requests_.push_back(std::move(request));
      trace("drop except " + list);
    } else if (line.find("Subscribe to the relay of updates of the bot: take ") != string::npos) {
      instances_[client].is_subscribed = true;
    } else if (line.find("Run getDifference #") != string::npos) {
      running_get_differences_++;
    } else if (line.find("Receive the result of getDifference #") != string::npos) {
      running_get_differences_--;
    } else if (line.find("Receive the update state with PTS") != string::npos) {
      instances_[client].has_state = true;
    } else if (line.find("Test sizes: ") != string::npos) {
      check_sizes(line.substr(line.find("Test sizes: ") + 12));
    } else if (line.find("was created anew by the server") != string::npos) {
      counts_["continued sessions created anew"]++;
    } else if (line.find("[ 1]") != string::npos) {
      counts_["errors in the log"]++;
      trace("ERROR " + line.substr(0, 400));
    }
  }
  void on_session_opened(int client, uint64 session_id, uint64 key_id, bool is_new) {
    trace((is_new ? "generated session " : "continued session ") + str(session_id) + " of key " + str(key_id) +
          " by #" + td::to_string(client));
    counts_[is_new ? "generated sessions" : "continued sessions"]++;
    instances_[client].opened++;
    if (is_new) {
      for (auto it = sessions_.begin(); it != sessions_.end();) {
        it = it->second.key_id == key_id ? sessions_.erase(it) : std::next(it);
      }
    }
    sessions_[session_id] = Session{key_id, client, 0};
  }
  // a Session closed without handing its session over, for example because its new key wasn't bound yet, when the network
  // was disabled at the cut: its key goes out of use, and nobody reads what the server keeps for the session (RESTARTS.md,
  // "Limits")
  // the server has pushes for the session with the former key, which weren't acknowledged
  void on_key_unused(uint64 key_id) {
    std::lock_guard<std::mutex> guard(server_->mutex);
    for (auto &info : dc_->sessions()) {
      if (info.key_id != key_id) {
        continue;
      }
      for (auto msg_id : info.unacked) {
        auto it = by_msg_id_.find(msg_id);
        if (it != by_msg_id_.end()) {
          it->second->is_unread = true;
        }
      }
    }
  }
  void on_session_abandoned(uint64 session_id) {
    auto it = sessions_.find(session_id);
    if (is_finishing_ || it == sessions_.end()) {
      return;
    }
    counts_["sessions not handed over"]++;
    trace("session " + str(session_id) + " of key " + str(it->second.key_id) + " wasn't handed over");
    if (it->second.key_id != 0) {
      ReplacedKey replaced;
      replaced.session_id = session_id;
      replaced.client = it->second.client;
      replaced.time = now();
      replaced_[it->second.key_id] = replaced;
      on_key_unused(it->second.key_id);
    }
    sessions_.erase(it);
  }
  void on_key_replaced(int client, uint64 session_id, uint64 new_key_id) {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
      sessions_[session_id] = Session{new_key_id, client, now()};
      return trace("key of an unknown session " + str(session_id));
    }
    auto old_key_id = it->second.key_id;
    if (old_key_id == new_key_id) {
      return;  // bound again
    }
    it->second.key_id = new_key_id;
    it->second.key_time = now();
    if (old_key_id == 0) {
      return;  // the first key of a new session
    }
    ReplacedKey replaced;
    replaced.session_id = session_id;
    replaced.new_key_id = new_key_id;
    replaced.client = client;
    replaced.time = now();
    replaced_[old_key_id] = replaced;
    on_key_unused(old_key_id);
    counts_["renewals"]++;
    counts_[handover_.empty() ? "renewals in normal work" : "renewals in a handover"]++;
    dense_until_ = std::max(dense_until_, now() + 15);
    trace("session " + str(session_id) + " replaced the key " + str(old_key_id) + " with " + str(new_key_id) + " in #" +
          td::to_string(client));
  }
  // the first request made after the replacement tells the server to forget the key
  void check_replaced_key(uint64 key_id, const string &when) {
    auto &replaced = replaced_[key_id];
    if (!replaced.is_forgotten) {
      violation("replaced key kept by the server", "the server still keeps the key " + str(key_id) +
                                                       ", which session_id " + str(replaced.session_id) + " replaced " +
                                                       td::to_string(now() - replaced.time) + " seconds ago, " + when);
    }
  }
  void check_sizes(const string &text) {
    trace("sizes " + text);
    counts_["checks of sizes"]++;
    auto size = [&](const string &name) {
      return number_before(text, " " + name);
    };
    // the sessions of the bots of the previous seeds stay handed over, until their keys expire (process_line)
    std::map<string, int64> limits = {{"handed over sessions", former_records_},
                                      {"live sessions", 3},
                                      {"copies in the journal", 0},
                                      {"pending and", 0},
                                      {"postponed PTS updates", 0},
                                      {"postponed updates", 0},
                                      {"pending seq updates", 0},
                                      {"clean promises", 0},
                                      {"markers", 0},
                                      {"repairs", 0},
                                      {"passed seq ranges", 16},
                                      {"session infos", 16}};
    string kept;
    for (auto &limit : limits) {
      auto value = size(limit.first);
      if (value > limit.second) {
        kept += (kept.empty() ? "" : ", ") + td::to_string(value) + " " + limit.first;
      }
    }
    if (kept.empty()) {
      size_failures_ = 0;
    } else if (++size_failures_ < 5 && !is_finishing_) {
      // an answer of the server can still be on its way; what is really kept, is there at every check
      schedule_.emplace(now() + 20, [this] { request_sizes(); });
    } else if (size_failures_ == 5) {
      violation("something is kept", "the instance keeps " + kept + ": " + text);
    }
  }

  // ---------------------------------------------------------------- the facts of the server
  void process_server() {
    std::lock_guard<std::mutex> guard(server_->mutex);
    // the lifetime of the created keys
    auto created = dc_->created_keys();
    for (; created_key_count_ < created.size(); created_key_count_++) {
      auto &key = created[created_key_count_];
      if (key.is_temp) {
        key_expires_[key.id] = now() + key.expires_in;
      }
    }
    for (auto it = key_expires_.begin(); it != key_expires_.end();) {
      if (now() < it->second) {
        ++it;
        continue;
      }
      if (server_->bound_keys.erase(it->first) != 0) {
        trace("the key " + str(it->first) + " expired");
        counts_["expired keys"]++;
        if (replaced_.count(it->first) != 0) {
          check_replaced_key(it->first, "and it expired");
        }
        on_key_forgotten(it->first, 0);
      }
      dc_->forget_key(it->first);
      it = key_expires_.erase(it);
    }
    for (; drop_pos_ < server_->handled_drops.size(); drop_pos_++) {
      auto &drop = server_->handled_drops[drop_pos_];
      vector<uint64> checked;
      double request_time = 0;  // when TDLib made the request; a request without an answer is sent again as it was
      for (auto &request : requests_) {
        if (request.time <= drop.time && request.except == drop.except) {
          request_time = request.time;
        }
      }
      for (auto &it : replaced_) {
        if (!it.second.is_request_handled && request_time >= it.second.time &&
            (drop.except.count(it.first) == 0 || it.second.request_count >= 2)) {
          it.second.is_request_handled = true;
          checked.push_back(it.first);
        }
      }
      for (auto key_id : drop.dropped) {
        trace("the server dropped the key " + str(key_id));
        on_key_forgotten(key_id, request_time);
        key_expires_.erase(key_id);
      }
      for (auto key_id : checked) {
        check_replaced_key(key_id, "after a request made since then");
      }
    }
    while (!answers_.empty() && answers_.begin()->first <= now()) {
      auto &pending = answers_.begin()->second;
      dc_->send_result_to_session(pending.query.session_id, pending.query.msg_id, pending.answer, pending.query.key_id);
      answers_.erase(answers_.begin());
      last_event_ = now();
    }
    while (!pushes_.empty() && pushes_.begin()->first <= now()) {
      send_push(updates_[pushes_.begin()->second]);
      pushes_.erase(pushes_.begin());
      last_event_ = now();
    }
  }
  // request_time: when TDLib made the request, which dropped the key, or 0, if the key expired
  void on_key_forgotten(uint64 key_id, double request_time) {
    auto it = replaced_.find(key_id);
    if (it != replaced_.end()) {
      it->second.is_forgotten = true;
      return;
    }
    for (auto &session : sessions_) {
      if (session.second.key_id != key_id || request_time == 0) {
        continue;
      }
      if (request_time < session.second.key_time) {
        // vanilla TDLib: the request was on its way, while the session got the key; the server drops the key, the session
        // gets the error -404 and creates another one
        counts_["new keys dropped by an earlier request"]++;
        trace("RESIDUE the new key " + str(key_id) + " was dropped by a request made " +
              td::to_string(session.second.key_time - request_time) + " seconds before the session got it");
        if (++dropped_new_keys_[session.first] == 5) {
          violation(
              "endless replacement of a key",
              "auth.dropTempAuthKeys, which TDLib made before session_id " + str(session.first) +
                  " replaced its key, dropped 5 new keys of the session one after another, because the session, whose "
                  "key it drops, sends it again");
          is_aborted_ = true;
        }
        continue;
      }
      violation("key in use dropped", "auth.dropTempAuthKeys dropped the key " + str(key_id) + ", which session_id " +
                                          str(session.first) + " uses");
    }
  }

  // ---------------------------------------------------------------- the clock
  static double real_now() {  // for the safety nets
    return td::Time::now_unadjusted();
  }
  // whether something is in flight between TDLib and the fake DC: the clock moves by milliseconds then, so that the
  // connections, the key exchanges and the answers take the time, which they take in production
  bool is_busy() {
    auto activity = dc_->activity();
    if (activity != activity_) {
      activity_ = activity;
      busy_until_ = real_now() + 0.008;
    }
    return real_now() < busy_until_;
  }
  static void move_clock(double seconds) {
    system_clock_shift += static_cast<int64>(seconds * 1e9);
    td::Time::jump_in_future(td::Time::now() + seconds);
  }
  // something is on its way; an update, which doesn't come for a minute, isn't waited for
  bool is_unsettled() {
    vector<string> old_keys;
    for (auto &update : undelivered_) {
      if (update.second < now() - 60) {
        old_keys.push_back(update.first);
      }
    }
    for (auto &key : old_keys) {
      undelivered_.erase(key);
    }
    return now() < last_event_ + 3 || !undelivered_.empty() || unconfirmed_sends(current_) != 0 ||
           running_get_differences_ > 0;
  }
  bool is_dense() const {
    auto t = now();
    if (!handover_.empty() || t < dense_until_) {
      return true;
    }
    for (auto &it : sessions_) {
      auto expires = key_expires_.find(it.second.key_id);
      if (expires != key_expires_.end() && t >= expires->second - 122 && t < expires->second + 5) {
        return true;
      }
    }
    return false;
  }
  void advance() {
    auto t = now();
    bool dense = is_dense();
    double step = is_busy()        ? clock_random_.uniform(0, 0.02)
                  : dense          ? clock_random_.uniform(0.02, 0.25)
                  : is_unsettled() ? 0.3
                                   : 15;
    auto next = t + step;
    if (!schedule_.empty()) {
      next = std::min(next, schedule_.begin()->first);
    }
    if (!pushes_.empty()) {
      next = std::min(next, pushes_.begin()->first);
    }
    {
      std::lock_guard<std::mutex> guard(server_->mutex);
      if (!answers_.empty()) {
        next = std::min(next, answers_.begin()->first);
      }
      for (auto &it : key_expires_) {
        if (it.second - 122 > t) {
          next = std::min(next, it.second - 122);
        }
      }
    }
    if (!phases_.empty() && !is_phase_started_) {
      next = std::min(next, phase_at_);
    }
    if (next > t) {
      move_clock(next - t);
    }
    settle();
    while (!schedule_.empty() && schedule_.begin()->first <= now() && !is_aborted_) {
      auto run = std::move(schedule_.begin()->second);
      schedule_.erase(schedule_.begin());
      run();
    }
    step_handover();
  }
  // every scheduler handles what is due, and the answers of the server get their time to arrive
  void settle() {
    driver_.run_all_schedulers();
    driver_.pump(0);
    process_log();
    process_server();
  }

  // ---------------------------------------------------------------- the schedule
  void schedule_update() {
    double delay;
    if (is_dense()) {
      delay = update_random_.exponential(0.4);
    } else if (burst_ > 0) {
      burst_--;
      delay = update_random_.exponential(0.3);
    } else {
      burst_ = update_random_.number(1, 8);
      delay = update_random_.exponential(300);
      auto t = now();
      std::lock_guard<std::mutex> guard(server_->mutex);
      for (auto &it : key_expires_) {  // never past the next renewal
        if (it.second - 121 > t) {
          delay = std::min(delay, it.second - 121 - t);
        }
      }
    }
    schedule_.emplace(now() + delay, [this] {
      if (now() > end_ - 60) {
        return;
      }
      create_random_update();
      schedule_update();
    });
  }
  void close_random_connection() {
    auto delay = create_old_updates();
    if (delay > 0) {
      schedule_.emplace(now() + delay, [this] { resend_old_updates(); });
    }
    if (sessions_.empty()) {
      return;
    }
    auto it = sessions_.begin();
    std::advance(it, schedule_random_.number(0, static_cast<int>(sessions_.size()) - 1));
    if (dc_->close_connection(it->second.key_id, it->first)) {
      counts_["closed connections"]++;
      trace("close the connection of session " + str(it->first));
      dense_until_ = std::max(dense_until_, now() + schedule_random_.uniform(2, 6));
    }
  }
  // the server forgets a session, whose client acknowledged everything, so that nothing is lost with it
  void forget_random_session() {
    if (sessions_.empty()) {
      return;
    }
    std::lock_guard<std::mutex> guard(server_->mutex);
    auto it = sessions_.begin();
    std::advance(it, schedule_random_.number(0, static_cast<int>(sessions_.size()) - 1));
    for (auto &push : pushes_) {
      if (updates_[push.second].session_id == it->first) {
        return;
      }
    }
    for (auto &info : dc_->sessions()) {
      if (info.session_id == it->first && info.key_id == it->second.key_id && info.unacked.empty()) {
        dc_->forget_session(info.key_id, info.session_id);
        counts_["forgotten sessions"]++;
        trace("forget the session " + str(it->first));
        dense_until_ = std::max(dense_until_, now() + schedule_random_.uniform(5, 10));
        return;
      }
    }
  }
  void request_sizes() {
    if (!handover_.empty()) {
      schedule_.emplace(now() + 30, [this] { request_sizes(); });
      return;
    }
    // nothing is on its way, so that nothing is held
    if (now() < last_event_ + 10 || is_unsettled() || is_busy()) {
      schedule_.emplace(now() + 5, [this] { request_sizes(); });
      return;
    }
    driver_.send(current_, set_option({"xtest_log_sizes", 'i', ++size_request_}));
  }

  // ---------------------------------------------------------------- the instances and the handovers
  vector<Opt> options(bool is_successor, bool is_last_attempt) const {
    auto result = start_options(is_successor, true);
    result.push_back({"xupdate_relay_id", 'i', 7200000 + bot_});
    result.push_back({"xsuccessor_last_attempt", is_last_attempt ? 'b' : 'e'});
    return result;
  }
  int start_instance(const string &dir, bool is_successor, bool is_last_attempt = false) {
    auto instance = td::make_unique<Instance>();
    instance->dir = dir;
    instance->client = driver_.create();
    auto client = instance->client;
    for (auto &option : options(is_successor, is_last_attempt)) {
      driver_.send(client, set_option(option));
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
    driver_.send(client, std::move(parameters));
    auto &added = instances_[client];
    added.name = "instance " + td::to_string(++instance_count_) + " (#" + td::to_string(client) + ")";
    added.instance = std::move(instance);
    trace("start " + added.name);
    return client;
  }
  bool is_ready(int client) {
    return driver_.auth_state(client) == td_api::authorizationStateReady::ID;
  }
  bool start() {
    driver_.on_update = [this](int client, const td_api::Object &object) {
      on_update(client, object);
    };
    log_pos_ = log_size();
    has_seq_ = schedule_random_.chance(0.5);
    return_given_ = schedule_random_.chance(0.5) ? 0 : 0.3;
    start_ = now();
    end_ = start_ + hours_ * 3600;
    trace_ << "seed " << seed_ << ", " << hours_ << " hours, containers with a seq: " << has_seq_
           << ", getDifference returns updates of living keys: " << return_given_ << ", old updates: " << old_share_
           << "\n";
    auto keys = tmp_keys(N, bot_);
    vector<double> renewals;
    vector<uint64> key_ids;
    for (auto &key : keys) {
      key.expires_in = schedule_random_.uniform(1800, std::min(hours_ - 1.5, 22.5) * 3600);
      key_ids.push_back(key.id);
      key_expires_[key.id] = start_ + key.expires_in;
      renewals.push_back(key.expires_in - 120);
    }
    dc_->set_salt_rotation(true);
    server_->set_real_key_rules(key_ids);
    set_extra(*server_, [this](FakeDc &dc, const WireMessage &m) { return on_query(dc, m); });
    create_fake_db(dir_ + "-1", N, keys, server_->port, bot_);
    current_ = start_instance(dir_ + "-1", false);
    // the server knows the main sessions, and the instance has its update state: from now on it must get every update
    auto is_started = [this] {
      std::lock_guard<std::mutex> guard(server_->mutex);
      return is_ready(current_) && instances_[current_].opened >= 3 && receivers().size() >= 3 &&
             instances_[current_].has_state;
    };
    auto deadline = real_now() + 30;
    auto next_query = real_now() + 0.3;
    while (!is_started() && real_now() < deadline) {
      settle();
      if (is_ready(current_) && real_now() > next_query) {
        next_query = real_now() + 0.02;
        send_command_query();  // until every main session made a query
      }
    }
    if (!is_started()) {
      violation("handover", "the first instance didn't start");
      return false;
    }
    dense_until_ = now() + 10;
    schedule_update();
    schedule_command_queries();
    for (int i = schedule_random_.number(15, 25); i > 0; i--) {
      schedule_.emplace(start_ + schedule_random_.uniform(60, hours_ * 3600 - 300),
                        [this] { close_random_connection(); });
    }
    for (int i = schedule_random_.number(3, 6); i > 0; i--) {
      schedule_.emplace(start_ + schedule_random_.uniform(60, hours_ * 3600 - 300),
                        [this] { forget_random_session(); });
    }
    // lost connections and a forgotten session around the renewals
    for (int i = 0; i < 3; i++) {
      if (schedule_random_.chance(0.3)) {
        schedule_.emplace(start_ + renewals[static_cast<size_t>(i)] + schedule_random_.uniform(-2, 3),
                          [this] { close_random_connection(); });
      }
      if (schedule_random_.chance(0.15)) {
        schedule_.emplace(start_ + renewals[static_cast<size_t>(i)] + schedule_random_.uniform(-5, 10),
                          [this] { forget_random_session(); });
      }
    }
    // the handovers: the kinds 'n' (whole), 'c' (cancelled) and 'f' (the first attempt of the next instance fails)
    schedule_handover(renewals[0] + schedule_random_.uniform(-5, 1), 'n');
    schedule_handover(renewals[1] + schedule_random_.uniform(1, 130), schedule_random_.chance(0.5) ? 'n' : 'f');
    schedule_handover(schedule_random_.uniform(60, 1500),
                      'n');  // before the first renewal: the renewed sessions are continued ones
    schedule_handover(schedule_random_.uniform(3600, (hours_ - 1) * 3600), 'c');
    schedule_handover(schedule_random_.uniform(3600, (hours_ - 1) * 3600), 'f');
    schedule_handover(schedule_random_.uniform(3600, (hours_ - 1) * 3600), 'n');
    for (double at = schedule_random_.uniform(1000, 5000); at < hours_ * 3600 - 300;
         at += schedule_random_.uniform(3000, 9000)) {
      schedule_.emplace(start_ + at, [this] { request_sizes(); });
    }
    return true;
  }
  void schedule_handover(double at, char kind) {
    schedule_.emplace(start_ + at, [this, kind] {
      auto delay = create_old_updates();
      if (delay <= 0) {
        return start_handover(kind);
      }
      // the server sends them again at the cut, when the old instance opens its connections anew, or in another phase
      schedule_.emplace(now() + delay, [this, kind] {
        start_handover(kind);
        schedule_.emplace(now() + old_random_.uniform(0, old_random_.chance(0.5) ? 5 : 30),
                          [this] { resend_old_updates(); });
      });
    });
  }

  uint64 request(int client, const Opt &option) {
    return driver_.send(client, set_option(option));
  }
  // a phase, which sends the options and is done, when all of them were set
  Phase option_phase(const string &name, std::function<int()> client, vector<Opt> options, double delay) {
    auto requests = std::make_shared<vector<uint64>>();
    Phase phase;
    phase.name = name;
    phase.start = [this, client = std::move(client), options = std::move(options), requests] {
      for (auto &option : options) {
        requests->push_back(request(client(), option));
      }
    };
    phase.done = [this, requests] {
      return std::all_of(requests->begin(), requests->end(), [this](uint64 id) { return driver_.has_response(id); });
    };
    phase.delay = delay;
    return phase;
  }
  Phase network_phase(const string &name, int client, bool is_online, double delay) {
    auto request = std::make_shared<uint64>(0);
    Phase phase;
    phase.name = name;
    phase.start = [this, client, is_online, request] {
      td_api::object_ptr<td_api::NetworkType> type;
      if (is_online) {
        type = td_api::make_object<td_api::networkTypeOther>();
      } else {
        type = td_api::make_object<td_api::networkTypeNone>();
      }
      *request = driver_.send(client, td_api::make_object<td_api::setNetworkType>(std::move(type)));
    };
    phase.done = [this, request] {
      return driver_.has_response(*request);
    };
    phase.delay = delay;
    return phase;
  }
  Phase close_phase(const string &name, std::function<int()> client) {
    Phase phase;
    phase.name = name;
    phase.start = [this, client] {
      auto &instance = *instances_[client()].instance;
      instance.closed = true;
      driver_.send(instance.client, td_api::make_object<td_api::close>());
    };
    phase.done = [this, client] {
      instances_[client()].close_time = now();
      return driver_.auth_state(client()) == td_api::authorizationStateClosed::ID;
    };
    phase.delay = handover_random_.uniform(0, 1);
    return phase;
  }
  Phase start_next_phase(const string &name, const string &dir, bool is_last_attempt, double delay) {
    Phase phase;
    phase.name = name;
    phase.start = [this, dir, is_last_attempt] {
      next_ = start_instance(dir, true, is_last_attempt);
    };
    phase.done = [this] {
      return is_ready(next_) && instances_[next_].is_subscribed;
    };
    phase.delay = delay;
    return phase;
  }

  // the steps of the server at a hot handover (telegram-bot-api/Client.cpp, RestartState, and Client::on_predecessor_closed)
  void start_handover(char kind) {
    if (!handover_.empty() || old_waiting_ > 0) {
      schedule_.emplace(now() + 60, [this, kind] { start_handover(kind); });
      return;
    }
    {
      std::lock_guard<std::mutex> guard(server_->mutex);
      is_handover_ = true;
    }
    handover_ = kind == 'c' ? "cancelled handover" : kind == 'f' ? "handover with a failed next instance" : "handover";
    counts_[handover_]++;
    trace(handover_ + " starts");
    can_send_ = false;  // the pause waits for the running requests
    next_ = 0;
    auto a = current_;
    auto old = [a] {
      return a;
    };
    auto next = [this] {
      return next_;
    };
    // between two steps nearly no time passes, or a random one, so that a renewal can come in any phase
    auto delay = [this] {
      return handover_random_.chance(0.6) ? handover_random_.uniform(0, 0.3) : handover_random_.exponential(3);
    };
    auto since = now();
    auto pause = option_phase("pause", old, {{"xfirst_main_session", 'b'}, {"xrelay_updates", 'b'}}, delay());
    pause.done = [this, a, since, done = std::move(pause.done)] {
      return done() && driver_.option_true_count(a, "xfirst_main_session_idle", since) > 0 && unconfirmed_sends(a) == 0;
    };
    phases_.push_back(std::move(pause));
    auto cancel_after = kind == 'c' ? handover_random_.number(1, 3) : 0;
    if (cancel_after != 1) {
      phases_.push_back(network_phase("network off", a, false, delay()));
      if (cancel_after != 2) {
        phases_.push_back(
            option_phase("retire", old, {{"xkeep_temp_auth_keys", 'b'}, {"xinvoke_without_updates", 'b'}}, 0));
        phases_.push_back(option_phase("release #0", old, {{"xrelease_first_main_session", 'b'}}, delay()));
      }
    }
    if (kind == 'c') {
      vector<Opt> reset;
      if (cancel_after == 3) {
        reset.push_back({"xinvoke_without_updates", 'e'});
        reset.push_back({"xkeep_temp_auth_keys", 'e'});
      }
      reset.push_back({"xprepare_successor_key", 'e'});
      reset.push_back({"xfirst_main_session", 'e'});
      reset.push_back({"xrelay_updates", 'e'});
      phases_.push_back(option_phase("cancel", old, reset, 0));
      phases_.push_back(network_phase("network on", a, true, 0));
      phase_at_ = now();
      return;
    }
    auto dir = dir_ + "-" + td::to_string(instance_count_ + 1);
    Phase copy;
    copy.name = "copy the database";
    copy.start = [this, a, dir] {
      copy_database(driver_, *instances_[a].instance, dir);
    };
    copy.done = [] {
      return true;
    };
    phases_.push_back(std::move(copy));
    phases_.push_back(network_phase("network on", a, true, 0));
    phases_.push_back(
        start_next_phase("start the next instance", dir, false, kind == 'f' ? handover_random_.exponential(3) : 0));
    // the old instance is closed at the clean point, after the bot was switched to the next one or, if that one failed
    // after it, before the second attempt starts
    auto close_old = [&] {
      auto clean = option_phase("the clean point of the old instance", old, {{"xrelay_updates", 'b'}}, 0);
      clean.done = [this, a, done = std::move(clean.done)] {
        return done() && unconfirmed_sends(a) == 0;
      };
      phases_.push_back(std::move(clean));
      phases_.push_back(close_phase("close the old instance", old));
    };
    bool is_old_closed = false;
    if (kind == 'f') {
      Phase fail;
      fail.name = "the next instance fails";
      fail.start = [this] {
        instances_[next_].is_failed = true;
      };
      fail.done = [] {
        return true;
      };
      phases_.push_back(std::move(fail));
      phases_.push_back(close_phase("close the failed instance", next));
      if (handover_random_.chance(0.3)) {
        close_old();
        is_old_closed = true;
      }
      phases_.push_back(start_next_phase("start the second attempt", dir, is_old_closed, delay()));
    }
    auto authorize = option_phase("authorize the next instance", next, {{"xsuccessor_authorized", 'b'}}, delay());
    authorize.done = [this, done = std::move(authorize.done)] {
      if (!done()) {
        return false;
      }
      current_ = next_;  // the requests of the bot go to it from now on
      can_send_ = true;
      return true;
    };
    phases_.push_back(std::move(authorize));
    if (!is_old_closed) {
      close_old();
    }
    auto grow =
        option_phase("the next instance grows", next, {{"xrelay_updates", 'e'}, {"xsingle_main_session", 'e'}}, 0);
    phases_.push_back(std::move(grow));
    auto keep = option_phase("the next instance drops unused keys", next, {{"xkeep_temp_auth_keys", 'e'}}, 0);
    keep.done = [this, done = std::move(keep.done)] {
      return done() && instances_[next_].opened >= 3;
    };
    phases_.push_back(std::move(keep));
    phase_at_ = now();
  }
  void step_handover() {
    if (phases_.empty()) {
      return;
    }
    auto &phase = phases_.front();
    if (!is_phase_started_) {
      if (now() < phase_at_) {
        return;
      }
      trace("phase: " + phase.name);
      is_phase_started_ = true;
      phase_start_ = real_now();
      phase.start();
    }
    if (!phase.done()) {
      if (real_now() > phase_start_ + 60) {
        violation("handover", "the phase '" + phase.name + "' of the " + handover_ + " doesn't end");
        is_aborted_ = true;
      }
      return;
    }
    phase_at_ = now() + phase.delay;
    is_phase_started_ = false;
    phases_.pop_front();
    if (phases_.empty()) {
      trace(handover_ + " ended");
      handover_.clear();
      running_get_differences_ = 0;  // the closed instance could leave one without a result
      {
        std::lock_guard<std::mutex> guard(server_->mutex);
        is_handover_ = false;
      }
      can_send_ = true;
      dense_until_ = std::max(dense_until_, now() + 10);
      schedule_.emplace(now() + 60, [this] { request_sizes(); });
    }
  }

  // ---------------------------------------------------------------- the end
  void finish() {
    auto run_for = [this](double seconds) {
      auto until = now() + seconds;
      dense_until_ = until;
      while (now() < until && !is_aborted_) {
        advance();
      }
    };
    auto deadline = real_now() + 60;
    while (!handover_.empty() && !is_aborted_ && real_now() < deadline) {
      advance();
    }
    run_for(5);
    {
      // the last updates show every gap, and updatesTooLong makes the instance ask for the rest
      std::lock_guard<std::mutex> guard(server_->mutex);
      push(add_update('m', ++last_message_id_, 1), 0);
      push(add_update('c', 1 + static_cast<int64>(posts_.size()), 1), 0);
    }
    run_for(5);
    for (auto &it : sessions_) {
      dc_->push_to_session(it.second.key_id, it.first, tl_updates_too_long());
    }
    run_for(20);
    for (int i = 0; i < 5 && !is_aborted_ && (i == 0 || size_failures_ > 0); i++) {
      driver_.send(current_, set_option({"xtest_log_sizes", 'i', ++size_request_}));
      run_for(20);
    }
    is_finishing_ = true;
    for (auto &it : instances_) {
      if (!it.second.instance->closed && !close_instance(driver_, *it.second.instance)) {
        violation("handover", it.second.name + " didn't close");
      }
    }
    process_log();
    process_server();
    for (auto &it : replaced_) {
      check_replaced_key(it.first, "at the end");
    }
    check_updates();
    for (auto &send : sends_) {
      if (send.confirmed == 0) {
        violation("own message", "the message '" + send.text + "' of the bot wasn't confirmed");
      }
    }
    if (hours_ > 24) {
      std::lock_guard<std::mutex> guard(server_->mutex);
      for (auto &it : sessions_) {
        if (server_->last_binds.count(it.first) == 0) {
          violation("no renewal", "session_id " + str(it.first) + " never renewed its key");
        }
      }
    }
  }
  void check_updates() {
    std::lock_guard<std::mutex> guard(server_->mutex);
    for (auto &u : updates_) {
      if (u.is_old) {
        // both instances of a handover can deliver an update, which the server never sent before, as every other one
        if (!u.is_never_sent && is_delivered_again(u.key)) {
          violation("old update delivered again", u.key);
        } else if (u.is_never_sent) {
          counts_[string(is_delivered(u.key) ? "received" : "lost") + " old updates never sent before " + u.kind]++;
          continue;
        }
      }
      if (u.kind == 'd' || u.kind == 'x' || u.kind == 'o' || is_delivered(u.key)) {
        continue;
      }
      auto replaced = replaced_.find(u.key_id);
      string text =
          u.key + " with PTS " + td::to_string(u.pts) + " of " + td::to_string((u.time - start_) / 3600) + " h";
      bool is_window = false;
      if (replaced != replaced_.end()) {
        auto &key = replaced->second;
        text += ", assigned " + td::to_string(u.time - key.time) + " seconds after its key was replaced" +
                (u.is_after_request ? " and after the first request" : "") + (u.is_late ? ", sent after it" : "") +
                (u.is_unread ? ", not acknowledged before it" : "");
        is_window = !u.is_after_request && (u.is_late || u.is_unread || u.msg_id == 0);
      }
      text += string(u.is_passed ? ", passed by getDifference" : "") +
              (u.is_handed ? ", in the answer to a repair" : "") +
              (u.is_returned ? ", returned by getDifference" : "") + (u.is_seq_passed ? ", its seq was passed" : "") +
              (u.is_seq_passed_in_handover ? " in a handover" : "");
      if (u.is_only_repair && !u.is_handed) {
        // TDLib repairs only a gap of one PTS, while no getDifference runs
        counts_["never pushed messages not repaired by TDLib"]++;
      } else if (u.is_only_repair && is_failed_instance(u.handed_time)) {
        // the failed next instance got the only copy, and the relay has only pushes
        trace("RESIDUE " + text);
        counts_["never pushed messages repaired by a failed next instance"]++;
      } else if (is_window && (u.kind == 'q' || (u.is_passed && !u.is_returned && !u.is_handed))) {
        trace("RESIDUE " + text);
        counts_[string("lost in the window of vanilla TDLib ") + u.kind]++;
      } else if (u.is_seq_passed && !u.is_seq_passed_in_handover) {
        trace("RESIDUE " + text);
        counts_["lost in a container with an old seq in normal work"]++;
      } else {
        violation(u.kind == 'q' ? "lost callback query" : "lost update with PTS", text);
      }
    }
  }
  void report(double seconds) {
    string text;
    for (auto &it : server_counts_) {
      counts_[it.first] += it.second;
    }
    for (auto &it : counts_) {
      text += (text.empty() ? "" : ", ") + it.first + " " + td::to_string(it.second);
    }
    std::printf("  [day] seed %s: %.1f h in %.0f s; %s\n", str(seed_).c_str(), (now() - start_) / 3600, seconds,
                text.c_str());
    string kinds;
    for (auto &it : violations_) {
      kinds += (kinds.empty() ? "" : ", ") + it.first + " " + td::to_string(it.second);
    }
    std::printf("  [day] %s  seed %s: %s\n", violations_.empty() ? "ok  " : "FAIL", str(seed_).c_str(),
                violations_.empty() ? "no violations" : kinds.c_str());
    std::fflush(stdout);
    trace(text);
  }
};

// returns whether every seed passed
bool run_day(const TestRsaKey &rsa, int64 fingerprint, const string &work_dir, const string &seeds, double hours,
             bool drop_own_key, double old_share) {
  Driver driver(true);
  td::ClientManager::execute(td_api::make_object<td_api::setLogTagVerbosityLevel>("get_difference", 2));
  bool ok = true;
  int bot = 1;
  for (size_t pos = 0; pos < seeds.size();) {
    auto end = std::min(seeds.find(',', pos), seeds.size());
    auto seed = static_cast<uint64>(std::strtoull(seeds.substr(pos, end - pos).c_str(), nullptr, 10));
    pos = end + 1;
    DayRun run(driver, rsa, fingerprint, work_dir, seed, hours, drop_own_key, old_share, bot++);
    ok &= run.run();
  }
  return ok;
}

}  // namespace

//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#pragma once

// Parts of hot handovers of a bot to a new TDLib instance during a graceful restart, which don't depend on Client;
// see RESTARTS.md, "Hot handover"

#include "td/utils/common.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/HashTableUtils.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"
#include "td/utils/VectorQueue.h"

#include <unordered_map>

namespace telegram_bot_api {

class MetricsWriter;

// maximum time to wait for the temporary key, which the old instance prepares for the new one; the bot isn't paused
constexpr double RESTART_SUCCESSOR_KEY_TIMEOUT = 10.0;
// maximum time from the delay of all requests to the switch to the new instance; the restart is cancelled otherwise, a
// safety net, which is logged as a failure: the steps of the cut follow each other by their answers
constexpr double RESTART_HOT_CUT_TIMEOUT = 2.0;
// maximum time, during which the old instance finishes its active requests after the switch
constexpr double RETIRED_INSTANCE_MAX_LIFETIME = 3600.0;
// maximum time after the switch, during which requests are sent to the old instance until the new one is connected
constexpr double RESTART_SUCCESSOR_CONNECT_TIMEOUT = 5.0;

// test only: the value of <name> in the environment variable TELEGRAM_BOT_API_TEST_HOOKS, a comma-separated list of
// <name>=<value>, or default_value, which is the production value; see VERIFICATION.md for the names
double get_test_hook(td::Slice name, double default_value);

// what the old instance does with a TDLib update received after the switch: the updates with QTS, which the new
// instance receives from the cut, are dropped; all other updates are handled, and the updates, which both instances can
// deliver, are deduplicated by HandoverDedup
enum class RetiredUpdateAction : td::int32 { Handle, Drop };

RetiredUpdateAction get_retired_update_action(td::int32 td_api_update_id);

// returns the name of a TDLib update, which the old instance drops, for the log; empty for the other updates
td::Slice get_retired_dropped_update_name(td::int32 td_api_update_id);

// returns "<total> updates dropped" with the counts by type in the order of the names for the log line of the close of
// the old instance, for example "3 updates dropped (updateChatMember 2, updatePollAnswer 1)"; the keys of counts are the
// identifiers of TDLib updates
td::string get_retired_drop_description(const td::FlatHashMap<td::int32, td::int64> &counts);

// returns true if a request of the method is sent to the new instance right after the switch, because it reads or
// changes the update delivery of the bot or closes the bot; other requests are sent to the old instance until the new
// one is connected; the method is in lower case
bool is_successor_method(td::Slice method);

// keys of updates, which both instances can deliver during a hot handover; they don't depend on identifiers of
// files and other objects of an instance
td::string get_message_dedup_key(td::int64 chat_id, td::int64 message_id, td::int32 edit_date, td::int32 content_id);

td::string get_poll_dedup_key(td::int64 poll_id, bool is_closed, td::int32 total_voter_count,
                              const td::vector<td::int32> &voter_counts);

// one per bot, shared by its instances, which run on the same scheduler; an update delivered by one instance is
// skipped by the other one; it also remembers the last queued queries of the bot, whatever instance queued them
class HandoverDedup {
 public:
  // updates without a sequence, which have a unique identifier; the Telegram server sends one again in a main session,
  // which the next instance continues (td-patch 0008), if the old instance didn't acknowledge its receipt
  enum class QueryKind : td::int8 {
    CallbackQuery,
    InlineCallbackQuery,
    BusinessCallbackQuery,
    InlineQuery,
    ShippingQuery,
    PreCheckoutQuery,
    CustomQuery,
    Size
  };

  HandoverDedup() = default;
  // the queue of versions refers to the keys of the map of versions
  HandoverDedup(const HandoverDedup &) = delete;
  HandoverDedup &operator=(const HandoverDedup &) = delete;
  HandoverDedup(HandoverDedup &&) = delete;
  HandoverDedup &operator=(HandoverDedup &&) = delete;
  ~HandoverDedup() = default;

  // returns a new identifier for an instance
  td::int32 add_instance();

  // a hot handover is being prepared: from now on the updates, which an instance delivers, are remembered, so that the
  // next instance skips their copies, also of the updates delivered before the switch; skipped updates are counted from
  // now
  void start();

  // the hot handover, which start() began, was cancelled: nothing is remembered anymore, and the updates delivered by
  // the instance since then are forgotten, as if they had been delivered before
  void cancel(td::int32 instance_id);

  bool is_active() const {
    return is_overlap_ || !entries_.empty();
  }

  // returns true if the update was delivered by another instance; with can_remember false a copy of an update, which
  // isn't delivered for another reason, is checked, but not remembered, so that the other instance doesn't skip it
  bool is_duplicate(td::int32 instance_id, td::string key, double now, bool can_remember = true);

  // the old instance was closed; the updates it delivered are still skipped once by the new instance: a message for
  // ENTRY_TTL, an update without an identifier (a poll state, a chosen inline result, a stopped draft, a custom event)
  // for CLOSED_CONTENT_KEY_TTL, because a later identical update of such a kind is a new one
  void on_old_instance_closed(td::int32 old_instance_id, double now);

  // returns the number of updates skipped since the last start
  td::int64 get_skipped_count() const {
    return skipped_count_;
  }

  std::size_t size() const {
    return entries_.size();
  }

  // returns true if an update of the query was added to the update queue by an instance of the bot in the last
  // QUERY_KEEP_TIME seconds, unless QUERY_RING_SIZE other queries were queued since then; from start() until the old
  // instance is closed or the handover is cancelled, nothing is forgotten, and what was remembered then is forgotten
  // QUERY_KEEP_TIME seconds after that at the earliest, so that a relay copy of a query, which the next instance
  // handles after a long pause or after many other queries, is never queued again (report RC2, I7)
  bool is_query_queued(QueryKind kind, td::int64 query_id) const;

  // an update of the query was added to the update queue
  void on_query_queued(QueryKind kind, td::int64 query_id, double now);

  // returns true if the last update of the poll, which was added to the update queue by an instance of the bot in the
  // last QUERY_KEEP_TIME seconds, has the state; TDLib sends updatePoll only when the poll changes, so the same state
  // again is a repeated update
  bool is_poll_state_queued(td::int64 poll_id, td::Slice state) const;

  // an update of the poll with the state was added to the update queue
  void on_poll_state_queued(td::int64 poll_id, td::string state, double now);

  // the K4 decision of the report RC2: a version of a message, which isn't in the common message box (a message of a
  // supergroup or a channel), or a version of an edit of any message, which another instance of the bot added to the
  // update queue in the last QUERY_KEEP_TIME seconds, unless QUERY_RING_SIZE other versions were queued since then, is
  // skipped and counted as a skipped duplicate; the versions are remembered always, not only from start(), because
  // the old instance of a hot handover can queue one before the start, while its push is still on the way to a session,
  // which the next instance continues; an instance never skips a version, which it queued itself
  bool skip_queued_version(td::int32 instance_id, const td::string &key);

  // a version of a message was added to the update queue by the instance
  void on_version_queued(td::int32 instance_id, td::string key, double now);

  // forgets the queries, the updates of polls and the versions, which were queued more than QUERY_KEEP_TIME seconds ago
  // and more than QUERY_KEEP_TIME seconds after the end of the last handover, and frees their memory; nothing during a
  // handover; called with every queued query, poll update or version and once a second for every bot
  void forget_old_queries(double now);

  // the number of remembered queries and polls
  std::size_t get_query_count() const {
    return queued_queries_.size();
  }
  std::size_t get_poll_count() const {
    return poll_states_.size();
  }
  std::size_t get_version_count() const {
    return queued_versions_.size();
  }

  // entries are kept for a day, which is the maximum lifetime of message updates in the update queue
  static constexpr double ENTRY_TTL = 86400.0;
  static constexpr double GC_PERIOD = 60.0;
  // the entries of updates without an identifier of the closed old instance are kept so long after its close, a limit
  // of memory: the next instance continues the sessions of the old one at its close (td-patch 0008), and receives the
  // repeats, which the old one didn't acknowledge, at once, and the relay copies of the old one were sent to it before
  static constexpr double CLOSED_CONTENT_KEY_TTL = 60.0;
  // queries, updates of polls and versions are remembered so long after they were queued, or after the end of the
  // handover, during which they were queued, a limit of memory: TDLib acknowledges a received message within 30
  // seconds, usually with its next ping within about 2 seconds, and the next instance drops a later repeat in a session,
  // which it continued, by its msg_id (td-patch 0008); it handles the relay copies of the old one, as they come
  static constexpr double QUERY_KEEP_TIME = 120.0;
  // at most so many last queued queries and updates of polls are remembered
  static constexpr std::size_t QUERY_RING_SIZE = 4096;
  static constexpr std::size_t MAX_POLL_STATES = 4096;
  // a safety net of memory for long handovers, during which nothing is forgotten (the old instance lives at most
  // RETIRED_INSTANCE_MAX_LIFETIME): at most so many queries, updates of polls and versions each are remembered then;
  // forgetting one more is a failure, which is logged and counted, because a late copy of the forgotten update can be
  // added to the update queue again (review finding E4)
  static constexpr std::size_t HANDOVER_RING_LIMIT = 16 * QUERY_RING_SIZE;

  // returns the number of queries, updates of polls and versions forgotten because of HANDOVER_RING_LIMIT since the
  // last start
  td::int64 get_ring_limit_forgotten_count() const {
    return ring_limit_forgotten_count_;
  }

 private:
  struct Entry {
    td::int32 instance_id = 0;
    double time = 0.0;
  };
  // a query; kind is QueryKind + 1, so that no key is empty
  struct QueryKey {
    td::int64 id = 0;
    td::int32 kind = 0;
    bool operator==(const QueryKey &other) const {
      return id == other.id && kind == other.kind;
    }
  };
  struct QueryKeyHash {
    td::uint32 operator()(const QueryKey &key) const {
      return td::combine_hashes(td::Hash<td::int64>()(key.id), td::Hash<td::int32>()(key.kind));
    }
  };
  struct QueuedQuery {
    QueryKey key;
    double time = 0.0;
  };
  struct PollState {
    td::string state;
    td::uint64 update_number = 0;
  };
  struct QueuedPoll {
    td::int64 poll_id = 0;
    td::uint64 update_number = 0;
    double time = 0.0;
  };
  struct QueuedVersion {
    const td::string *key = nullptr;  // the key in queued_versions_, whose elements never move
    double time = 0.0;
  };
  // forgets a queued update of a poll; the state of the poll is forgotten with its last queued update
  void forget_poll_update(const QueuedPoll &poll);
  // forgets a queued version
  void forget_version(const QueuedVersion &version);
  // an update of the ring was forgotten during a handover because of HANDOVER_RING_LIMIT: a failure, which is logged
  void on_ring_limit(td::Slice ring);

  td::FlatHashMap<td::string, Entry> entries_;
  // the queries of the last QUERY_KEEP_TIME seconds, at most QUERY_RING_SIZE, in the order of their queueing
  td::FlatHashSet<QueryKey, QueryKeyHash> queued_queries_;
  td::VectorQueue<QueuedQuery> query_queue_;
  // the state of the last queued update of a poll by its identifier and the updates of polls of the last
  // QUERY_KEEP_TIME seconds, at most MAX_POLL_STATES, in the order of their queueing
  td::FlatHashMap<td::int64, PollState> poll_states_;
  td::VectorQueue<QueuedPoll> poll_queue_;
  // the instance, which queued a version, by its key, and the queued versions of the last QUERY_KEEP_TIME seconds, at
  // most QUERY_RING_SIZE, in the order of their queueing; the queue refers to the keys of the map, so that a key is
  // stored once (review finding S9)
  std::unordered_map<td::string, td::int32> queued_versions_;
  td::VectorQueue<QueuedVersion> version_queue_;
  td::uint64 poll_update_count_ = 0;
  td::int32 last_instance_id_ = 0;
  bool is_overlap_ = false;
  double overlap_end_time_ = 0.0;  // when the last handover ended, which nothing was forgotten during

  // whether the queries, the updates of polls and the versions, which were queued at the time, can be forgotten now
  bool can_forget(double time, double now) const;
  td::int64 skipped_count_ = 0;
  td::int64 ring_limit_forgotten_count_ = 0;
  double next_gc_time_ = 0.0;
};

// Detects messages of private chats and basic groups, which no TDLib instance of the bot delivered; works always, not
// only during hot handovers (METRICS.md, "Missing messages"). These messages are in the common message box of the bot,
// whose server message identifiers are sequential for incoming and outgoing messages, so an identifier, which isn't
// received within TIMEOUT after a higher one, is counted as missing. One per bot, shared by its instances, which run
// on the same scheduler; the cost of a message in order is an increment and two stores.
class MessageGapDetector {
 public:
  // where the bot was, when a message was lost; the order of the values is the precedence
  enum class Phase : td::int8 {
    Normal,   // no restart and no old instance of a hot handover
    Overlap,  // after the switch of a hot handover, while the old instance is alive
    Restart,  // from the start of a restart until the switch of a hot handover or the creation of the new instance
    Size
  };
  enum class Cause : td::int8 {
    Unseen,       // no instance received the message
    RetiredDrop,  // only the old instance of a hot handover received the message and dropped it
    // no instance received the message, but it can be one of the own messages of the bot, which TDLib hadn't confirmed:
    // between the arrivals of the messages around the range the bot sent at least as many messages of private chats
    // and basic groups, which weren't confirmed then, as the range has (report 5.1 and 5.2); see on_outgoing_message
    OutgoingUnconfirmed,
    Size
  };
  // how an instance received a message
  enum class Source : td::int8 {
    SendSucceeded,  // updateMessageSendSucceeded: the bot sent the message through this instance
    NewIncoming,    // updateNewMessage of an incoming message
    NewOutgoing,    // updateNewMessage of an outgoing message, which this instance didn't send: the bot sent it
                    // through another instance, or the server created it for an action of the bot, for example a
                    // pinned message or a changed title of a basic group
    Dropped,        // updateNewMessage, which the old instance of a hot handover drops; not expected: it handles them
    Size
  };
  // what became of a message, which an instance received again outside of the overlap of a hot handover
  // (Client::track_message_id); every such repeat gets one outcome
  enum class RepeatOutcome : td::int8 {
    Queued,         // its update was added to the update queue: the bot received a second update of the message
    NotQueued,      // its update wasn't added: allowed_updates excludes it, or the update queue failed
    Skipped,        // Client::need_skip_update_message skipped it, for example as an outgoing message
    Deduplicated,   // HandoverDedup skipped it, because the other instance of a hot handover delivered it
    NotUpdate,      // updateMessageSendSucceeded of a message sent by the bot, which is never an update
    Dropped,        // the old instance of a hot handover dropped it
    Unknown,        // the TDLib instance was closed before the message was handled
    AlreadyQueued,  // skipped, because an instance of the bot added an update of the message to the update queue before
    Size
  };
  static constexpr std::size_t PHASE_COUNT = static_cast<std::size_t>(Phase::Size);
  static constexpr std::size_t CAUSE_COUNT = static_cast<std::size_t>(Cause::Size);
  static constexpr std::size_t SOURCE_COUNT = static_cast<std::size_t>(Source::Size);
  static constexpr std::size_t OUTCOME_COUNT = static_cast<std::size_t>(RepeatOutcome::Size);

  static constexpr double TIMEOUT = 60.0;
  // declared missing identifiers are remembered for so long to count recovered messages; equal to
  // RETIRED_INSTANCE_MAX_LIFETIME, so messages delivered by an old instance until its end are recovered
  static constexpr double DECLARED_TTL = 3600.0;
  // maximum number of ranges, open or declared; if there are more, the lowest open range is declared missing before
  // the timeout, and the lowest declared range is forgotten, so its identifiers aren't counted as recovered
  static constexpr std::size_t MAX_RANGES = 1024;
  // contiguous identifiers dropped by the old instance in this time are kept in one range
  static constexpr double DROP_MERGE_TIME = 1.0;
  // maximum number of missing ranges of a bot, which are logged in one check with their phase and cause
  static constexpr std::size_t MAX_LOGGED_GAPS = 10;
  // maximum number of the other missing ranges of a check, which are listed in its summary line
  static constexpr std::size_t MAX_LISTED_GAPS = 100;
  // the first receipts of so many last identifiers are remembered, 16 bytes each, from the first message of the bot
  static constexpr std::size_t FIRST_RECEIPT_COUNT = 1024;

  struct Counts {
    // calls of on_message by source: a message received by both instances is counted twice
    td::int64 checked[SOURCE_COUNT] = {};
    // calls of on_message by phase with an identifier, which was received before: not above the highest one and not in
    // an open or a declared range; see on_message
    td::int64 repeated[PHASE_COUNT] = {};
    td::int64 missing[PHASE_COUNT][CAUSE_COUNT] = {};
    td::int64 recovered[PHASE_COUNT][CAUSE_COUNT] = {};
    // repeated messages outside of the overlap by outcome, see on_repeat_outcome
    td::int64 repeat_outcomes[OUTCOME_COUNT] = {};

    void add(const Counts &other);
  };

  // a receipt of a message by a TDLib instance of the bot
  struct Receipt {
    Source source = Source::SendSucceeded;
    td::int32 instance = 0;  // the number of the instance, see BotMetrics::add_instance
    double time = 0.0;
  };

  // what on_message found out about a message, for the log lines of anomalies
  struct MessageResult {
    Phase phase = Phase::Normal;     // the current phase, in which the message was counted
    td::int64 max_id = 0;            // the highest received identifier
    bool is_repeated = false;        // counted as repeated
    bool has_first_receipt = false;  // a repeated message, whose first receipt is remembered
    Receipt first_receipt;
    bool is_recovered = false;          // the message was declared missing before and is counted as recovered
    Phase range_phase = Phase::Normal;  // the labels, under which the message was counted as missing
    Cause range_cause = Cause::Unseen;
    double declared_time = 0.0;  // when the message was declared missing
  };

  // a range of identifiers declared missing
  struct Gap {
    td::int64 from = 0;
    td::int64 to = 0;
    Phase phase = Phase::Normal;
    Cause cause = Cause::Unseen;
    double notice_time = 0.0;  // when the range was opened
  };

  struct CheckResult {
    td::vector<Gap> gaps;
    td::int64 early_count = 0;  // identifiers declared missing before the timeout since the last check
  };

  // the ClientManager sets the phase of the bot at its transitions; after a return to Normal the previous phase is kept
  // until the first check TIMEOUT later, so that losses in the catch-up of the new instance are counted in it
  void set_phase(Phase phase, double now);

  // a server message of a private chat or a basic group was received by an instance; message_id is the identifier of
  // the Bot API; with the source Dropped the old instance of a hot handover drops the message. An identifier above the
  // baseline, which was received before, is counted as repeated: during an overlap each message is usually received by
  // both instances, otherwise it is a repeated update of TDLib, or a message of a range, which was forgotten after
  // DECLARED_TTL or because of MAX_RANGES. The first receipt of one of the last FIRST_RECEIPT_COUNT identifiers is
  // remembered, never overwritten by a repeat; instance is the number of the receiving instance
  MessageResult on_message(td::int32 message_id, Source source, double now, td::int32 instance = 0);

  // counts the outcome of a repeated message, which was received outside of the overlap; AlreadyQueued is counted also
  // during the overlap
  void on_repeat_outcome(RepeatOutcome outcome);

  // an instance started to send a message of a private chat or a basic group (is_started), or failed to send it or was
  // closed before it was sent; a message, which TDLib confirms, comes to on_message with the source SendSucceeded,
  // which ends one send. A range of missing identifiers gets the cause OutgoingUnconfirmed, if it isn't larger than the
  // number of such messages, which weren't confirmed at any time between the arrivals of the identifiers around it:
  // they can be the identifiers, which the Telegram server took for the sends, but which TDLib didn't confirm yet or
  // never will
  void on_outgoing_message(bool is_started);

  td::int64 get_unconfirmed_outgoing_count() const {
    return unconfirmed_outgoing_count_;
  }

  // returns true if an update of the message was added to the update queue as an update of the type "message"; only
  // one of the last FIRST_RECEIPT_COUNT identifiers, whose first receipt is remembered, can be queued
  bool is_queued(td::int32 message_id) const;

  // the update of the message of type "message" was added to the update queue; nothing is remembered for a message
  // without a remembered first receipt
  void set_queued(td::int32 message_id);

  // declares missing the ranges, which are open for TIMEOUT, forgets old declared ranges and ends a kept phase
  CheckResult check(double now);

  bool need_check() const {
    return !ranges_.empty() || early_count_ != 0 || hold_until_ != 0.0;
  }

  // the phase, in which messages are received now
  Phase get_phase() const {
    return phase_;
  }

  const Counts &get_counts() const {
    return counts_;
  }

  double get_switch_time() const {
    return switch_time_;
  }

  std::size_t get_range_count() const {
    return ranges_.size();
  }

  // memory of the remembered first receipts: 0 before the first message, then FIRST_RECEIPT_COUNT * 16 bytes
  std::size_t get_first_receipt_memory() const {
    return first_receipts_.capacity() * sizeof(FirstReceipt);
  }

  // returns "<count> messages <from>-<to> of private chats and basic groups: phase <phase>, cause <cause>, noticed
  // <seconds> seconds after the last switch of a hot handover"
  td::string get_gap_description(const Gap &gap) const;

  // returns the log lines of the result of a check: at most MAX_LOGGED_GAPS ranges, the sum of the others with at most
  // MAX_LISTED_GAPS of them as "<from>-<to>" or "<id>", and the messages counted before the timeout; bot_label is the bot
  // identifier
  td::vector<td::string> get_log_lines(const CheckResult &result, td::Slice bot_label) const;

  // the log lines of anomalies of a message of the bot bot_label, received by the instance with the number instance,
  // which is the old instance of a hot handover if is_old_instance; suppressed_count is the number of such lines, which
  // were suppressed before by the limit of the bot (LogLineLimiter), and is appended if it isn't 0:
  // "Bot <id> received message <message_id> again: source <source>, instance <n> (<active|old>), <incoming|outgoing>,
  // phase <phase>, highest message <max_id>; first receipt: source <source>, instance <n>, <seconds> seconds ago", or
  // "...; first receipt unknown", and "; <count> earlier lines about repeated or recovered messages were suppressed"
  static td::string get_repeat_line(td::Slice bot_label, td::int32 message_id, Source source, bool is_outgoing,
                                    td::int32 instance, bool is_old_instance, const MessageResult &result, double now,
                                    td::int64 suppressed_count);

  // "Bot <id> received message <message_id> declared missing: phase <phase>, cause <cause>, declared <seconds> seconds
  // ago; source <source>, instance <n> (<active|old>)"
  static td::string get_recovered_line(td::Slice bot_label, td::int32 message_id, Source source, td::int32 instance,
                                       bool is_old_instance, const MessageResult &result, double now,
                                       td::int64 suppressed_count);

  // "Bot <id> handled message <message_id> received again by instance <n>: <outcome>"; skip_reason is used by Skipped,
  // update_id by Queued; suppressed_count is appended as by get_repeat_line, if it isn't 0
  static td::string get_outcome_line(td::Slice bot_label, td::int32 message_id, td::int32 instance,
                                     RepeatOutcome outcome, td::Slice skip_reason, td::int64 update_id,
                                     td::int64 suppressed_count = 0);

  // writes the counts after the labels, which may be empty: checked_name by source, repeated_name by phase,
  // missing_name and recovered_name by phase and cause, outcome_name by outcome; with need_zeros also the counts, which
  // are 0
  static void write_counts(MetricsWriter &writer, td::Slice checked_name, td::Slice repeated_name,
                           td::Slice missing_name, td::Slice recovered_name, td::Slice outcome_name, td::Slice labels,
                           const Counts &counts, bool need_zeros);

  static td::Slice get_phase_name(Phase phase);

  static td::Slice get_cause_name(Cause cause);

  static td::Slice get_source_name(Source source);

 private:
  struct Range {
    td::int64 from = 0;
    td::int64 to = 0;
    double time = 0.0;  // when the range was opened, or declared missing
    Phase phase = Phase::Normal;
    Cause cause = Cause::Unseen;
    bool is_declared = false;
  };
  // a remembered first receipt; 16 bytes
  struct FirstReceipt {
    double time;
    td::int32 message_id;        // 0 if none
    td::uint32 instance_source;  // the number of the instance * 16 + QUEUED_BIT if queued + the source
  };
  static_assert(SOURCE_COUNT <= 8, "");
  static constexpr td::uint32 QUEUED_BIT = 8;

  // returns the index of the remembered first receipt of the identifier in first_receipts_, or FIRST_RECEIPT_COUNT
  std::size_t find_first_receipt(td::int64 id) const;

  td::vector<Range> ranges_;  // sorted by from; not overlapping
  // the first receipts of the identifiers from max_id_ - FIRST_RECEIPT_COUNT + 1 to max_id_ by identifier %
  // FIRST_RECEIPT_COUNT; allocated at the first message
  td::vector<FirstReceipt> first_receipts_;
  td::int64 max_id_ = 0;   // the highest received identifier; 0 if none
  td::int64 base_id_ = 0;  // the identifier before the first received one
  Phase phase_ = Phase::Normal;
  Phase gap_phase_ = Phase::Normal;  // the most specific phase since the highest identifier was received
  double switch_time_ = 0.0;         // of the last switch of a hot handover; 0 if none
  double hold_until_ = 0.0;          // phase_ is kept after a return to Normal until this time; 0 if not
  Counts counts_;
  td::int64 early_count_ = 0;
  td::int64 unconfirmed_outgoing_count_ = 0;  // the sends of the bot, which TDLib hasn't confirmed or failed yet
  // the sends, which weren't confirmed at any time since the highest identifier was received
  td::int64 recent_unconfirmed_outgoing_count_ = 0;

  void add_missing(const Range &range);

  void limit_range_count();

  // remembers the first receipt of an identifier, which wasn't received before
  void add_first_receipt(td::int64 id, Source source, td::int32 instance, double now);
};

// limits the log lines of anomalies of a bot, which are logged for each message: at most MAX_LINES lines in PERIOD
// seconds; the number of suppressed lines is reported by the next logged line
class LogLineLimiter {
 public:
  static constexpr int MAX_LINES = 10;
  static constexpr double PERIOD = 60.0;

  // returns false if the line must be suppressed; otherwise sets suppressed_count to the number of lines, which were
  // suppressed since the last logged line
  bool allow(double now, td::int64 &suppressed_count);

 private:
  double period_start_ = 0.0;
  int line_count_ = 0;  // in the current period
  td::int64 suppressed_count_ = 0;
};

// the error code of copy_database_and_switch, if the database was changed during the copy; other errors have the code
// 0, so an errno code of the file system, for example 1 of EPERM, isn't taken for it; outside of the range of errno
// codes and of the codes of restart errors (RESTART_ERROR_CODE_BASE in BotMetrics.h)
constexpr int DATABASE_CHANGED_ERROR_CODE = 1 << 21;

// copies the database of the old instance to the other slot of the bot, then writes the slot to the pointer file,
// which commits the handover; returns the size of the copied database
td::Result<td::int64> copy_database_and_switch(td::CSlice from_binlog, td::CSlice to_dir, td::CSlice to_binlog,
                                               td::CSlice pointer_path, char slot, double deadline);

}  // namespace telegram_bot_api

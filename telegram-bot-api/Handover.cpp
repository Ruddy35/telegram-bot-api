//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#include "telegram-bot-api/Handover.h"

#include "telegram-bot-api/MetricsWriter.h"

#include "td/telegram/td_api.h"

#include "td/utils/algorithm.h"
#include "td/utils/filesystem.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/config.h"
#include "td/utils/port/path.h"
#include "td/utils/port/Stat.h"
#include "td/utils/SliceBuilder.h"
#include "td/utils/StringBuilder.h"
#include "td/utils/Time.h"

#include <algorithm>
#include <cstdlib>

#if TD_PORT_POSIX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace telegram_bot_api {

double get_test_hook(td::Slice name, double default_value) {
  static const td::string hooks = [] {
    const char *value = std::getenv("TELEGRAM_BOT_API_TEST_HOOKS");
    return value == nullptr ? td::string() : td::string(value);
  }();
  for (auto item : td::full_split(td::Slice(hooks), ',')) {
    auto name_value = td::split(td::trim(item), '=');
    if (name_value.first == name) {
      return td::to_double(name_value.second);
    }
  }
  return default_value;
}

RetiredUpdateAction get_retired_update_action(td::int32 td_api_update_id) {
  // Telegram delivers each update of the bot through one of its active main sessions, which is chosen randomly
  // (https://core.telegram.org/api/datacenter), and the old instance keeps its sessions after the switch, so only it
  // may receive some messages of any message box, the common box of private chats and basic groups included: it handles
  // new and edited messages of all chats, and HandoverDedup skips each of them in the instance, which handles it second.
  // The updates with QTS are acknowledged by the old instance only up to the cut, so the new instance receives them,
  // and the old one drops them. Updates without a sequence (queries, custom events, stopped drafts) are delivered once
  // by the deduplication of queries and contents, also when the new instance gets them again as copies of the relay or
  // repeats in a continued session; polls are deduplicated, and all other updates change objects, which are needed by
  // active requests.
  return get_retired_dropped_update_name(td_api_update_id).empty() ? RetiredUpdateAction::Handle
                                                                   : RetiredUpdateAction::Drop;
}

td::Slice get_retired_dropped_update_name(td::int32 td_api_update_id) {
  switch (td_api_update_id) {
#define DROPPED_UPDATE(name) \
  case td::td_api::name::ID: \
    return td::Slice(#name)
    DROPPED_UPDATE(updatePollAnswer);
    DROPPED_UPDATE(updateChatMember);
    DROPPED_UPDATE(updateNewChatJoinRequest);
    DROPPED_UPDATE(updateChatBoost);
    DROPPED_UPDATE(updateMessageReaction);
    DROPPED_UPDATE(updateMessageReactions);
    DROPPED_UPDATE(updateBusinessConnection);
    DROPPED_UPDATE(updateNewBusinessMessage);
    DROPPED_UPDATE(updateBusinessMessageEdited);
    DROPPED_UPDATE(updateBusinessMessagesDeleted);
    DROPPED_UPDATE(updatePaidMediaPurchased);
    DROPPED_UPDATE(updateManagedBot);
    DROPPED_UPDATE(updateNewGuestQuery);
    DROPPED_UPDATE(updateUserSubscription);
#undef DROPPED_UPDATE
    default:
      return td::Slice();
  }
}

td::string get_retired_drop_description(const td::FlatHashMap<td::int32, td::int64> &counts) {
  td::vector<std::pair<td::Slice, td::int64>> named_counts;
  td::int64 total = 0;
  for (auto &it : counts) {
    auto name = get_retired_dropped_update_name(it.first);
    named_counts.emplace_back(name.empty() ? td::Slice("unknown") : name, it.second);
    total += it.second;
  }
  std::sort(named_counts.begin(), named_counts.end());
  td::StringBuilder sb;
  sb << total << " updates dropped";
  for (std::size_t i = 0; i < named_counts.size(); i++) {
    sb << (i == 0 ? " (" : ", ") << named_counts[i].first << ' ' << named_counts[i].second;
  }
  if (!named_counts.empty()) {
    sb << ')';
  }
  return sb.as_cslice().str();
}

bool is_successor_method(td::Slice method) {
  return method == "getupdates" || method == "setwebhook" || method == "deletewebhook" || method == "getwebhookinfo" ||
         method == "close" || method == "logout";
}

td::string get_message_dedup_key(td::int64 chat_id, td::int64 message_id, td::int32 edit_date, td::int32 content_id) {
  return PSTRING() << 'm' << chat_id << ':' << message_id << ':' << edit_date << ':' << content_id;
}

td::string get_poll_dedup_key(td::int64 poll_id, bool is_closed, td::int32 total_voter_count,
                              const td::vector<td::int32> &voter_counts) {
  td::StringBuilder sb;
  sb << 'p' << poll_id << ':' << (is_closed ? 1 : 0) << ':' << total_voter_count;
  for (auto voter_count : voter_counts) {
    sb << ':' << voter_count;
  }
  return sb.as_cslice().str();
}

td::int32 HandoverDedup::add_instance() {
  return ++last_instance_id_;
}

void HandoverDedup::start() {
  is_overlap_ = true;
  skipped_count_ = 0;
  ring_limit_forgotten_count_ = 0;
}

void HandoverDedup::cancel(td::int32 instance_id) {
  is_overlap_ = false;
  if (ring_limit_forgotten_count_ != 0) {
    LOG(WARNING) << "The duplicate guard of the cancelled hot handover forgot " << ring_limit_forgotten_count_
                 << " remembered updates at the limit of " << HANDOVER_RING_LIMIT << " in a ring";
  }
  td::table_remove_if(entries_, [&](const auto &it) { return it.second.instance_id == instance_id; });
}

bool HandoverDedup::is_duplicate(td::int32 instance_id, td::string key, double now, bool can_remember) {
  if (!is_active()) {
    return false;
  }
  if (now >= next_gc_time_) {
    next_gc_time_ = now + GC_PERIOD;
    td::table_remove_if(entries_, [&](const auto &it) { return it.second.time < now - ENTRY_TTL; });
  }
  auto it = entries_.find(key);
  if (it != entries_.end()) {
    if (it->second.time < now - ENTRY_TTL) {
      entries_.erase(it);  // expired, but not erased yet
    } else if (it->second.instance_id == instance_id) {
      return false;
    } else {
      entries_.erase(it);
      skipped_count_++;
      return true;
    }
  }
  if (is_overlap_ && can_remember) {
    entries_.emplace(std::move(key), Entry{instance_id, now});
  }
  return false;
}

void HandoverDedup::on_old_instance_closed(td::int32 old_instance_id, double now) {
  is_overlap_ = false;
  if (ring_limit_forgotten_count_ != 0) {
    LOG(WARNING) << "The duplicate guard of the hot handover forgot " << ring_limit_forgotten_count_
                 << " remembered updates at the limit of " << HANDOVER_RING_LIMIT
                 << " in a ring, so their late copies could be delivered again";
  }
  overlap_end_time_ = now;
  td::table_remove_if(entries_, [&](const auto &it) { return it.second.instance_id != old_instance_id; });
  for (auto &it : entries_) {
    if (it.first[0] != 'm') {
      // an entry expires ENTRY_TTL after its time
      it.second.time = td::min(it.second.time, now + CLOSED_CONTENT_KEY_TTL - ENTRY_TTL);
    }
  }
}

bool HandoverDedup::is_query_queued(QueryKind kind, td::int64 query_id) const {
  CHECK(kind < QueryKind::Size);
  return queued_queries_.count(QueryKey{query_id, static_cast<td::int32>(kind) + 1}) != 0;
}

void HandoverDedup::on_query_queued(QueryKind kind, td::int64 query_id, double now) {
  CHECK(kind < QueryKind::Size);
  forget_old_queries(now);
  QueryKey key{query_id, static_cast<td::int32>(kind) + 1};
  if (!queued_queries_.insert(key).second) {
    return;
  }
  if (query_queue_.size() >= QUERY_RING_SIZE && can_forget(query_queue_.front().time, now)) {
    queued_queries_.erase(query_queue_.pop().key);
  } else if (query_queue_.size() >= HANDOVER_RING_LIMIT) {
    queued_queries_.erase(query_queue_.pop().key);
    on_ring_limit("queries");
  }
  query_queue_.push(QueuedQuery{key, now});
}

bool HandoverDedup::is_poll_state_queued(td::int64 poll_id, td::Slice state) const {
  auto it = poll_states_.find(poll_id);
  return it != poll_states_.end() && it->second.state == state;
}

void HandoverDedup::on_poll_state_queued(td::int64 poll_id, td::string state, double now) {
  forget_old_queries(now);
  if (poll_queue_.size() >= MAX_POLL_STATES && can_forget(poll_queue_.front().time, now)) {
    forget_poll_update(poll_queue_.pop());
  } else if (poll_queue_.size() >= HANDOVER_RING_LIMIT) {
    forget_poll_update(poll_queue_.pop());
    on_ring_limit("updates of polls");
  }
  auto &poll_state = poll_states_[poll_id];
  poll_state.state = std::move(state);
  poll_state.update_number = ++poll_update_count_;
  poll_queue_.push(QueuedPoll{poll_id, poll_update_count_, now});
}

bool HandoverDedup::skip_queued_version(td::int32 instance_id, const td::string &key) {
  auto it = queued_versions_.find(key);
  if (it == queued_versions_.end() || it->second == instance_id) {
    return false;
  }
  skipped_count_++;
  return true;
}

void HandoverDedup::on_version_queued(td::int32 instance_id, td::string key, double now) {
  forget_old_queries(now);
  auto it = queued_versions_.emplace(std::move(key), instance_id);
  if (!it.second) {
    it.first->second = instance_id;
    return;
  }
  if (version_queue_.size() >= QUERY_RING_SIZE && can_forget(version_queue_.front().time, now)) {
    forget_version(version_queue_.pop());
  } else if (version_queue_.size() >= HANDOVER_RING_LIMIT) {
    forget_version(version_queue_.pop());
    on_ring_limit("versions of messages");
  }
  version_queue_.push(QueuedVersion{&it.first->first, now});
}

void HandoverDedup::forget_version(const QueuedVersion &version) {
  auto it = queued_versions_.find(*version.key);
  CHECK(it != queued_versions_.end());
  queued_versions_.erase(it);
}

void HandoverDedup::on_ring_limit(td::Slice ring) {
  if (ring_limit_forgotten_count_++ == 0) {
    LOG(WARNING) << "Failure of the duplicate guard of the hot handover: " << HANDOVER_RING_LIMIT << " " << ring
                 << " are remembered, so the oldest ones are forgotten, and their late copies can be delivered again";
  }
}

void HandoverDedup::forget_poll_update(const QueuedPoll &poll) {
  auto it = poll_states_.find(poll.poll_id);
  if (it != poll_states_.end() && it->second.update_number == poll.update_number) {
    poll_states_.erase(it);
  }
}

bool HandoverDedup::can_forget(double time, double now) const {
  // during a handover nothing is forgotten; what was remembered before its end is kept QUERY_KEEP_TIME after it
  return !is_overlap_ && (time >= overlap_end_time_ || overlap_end_time_ < now - QUERY_KEEP_TIME);
}

void HandoverDedup::forget_old_queries(double now) {
  if (is_overlap_ || overlap_end_time_ >= now - QUERY_KEEP_TIME) {
    return;
  }
  auto min_time = now - QUERY_KEEP_TIME;
  if (!query_queue_.empty() && query_queue_.front().time < min_time) {
    while (!query_queue_.empty() && query_queue_.front().time < min_time) {
      queued_queries_.erase(query_queue_.pop().key);
    }
    if (query_queue_.empty()) {
      td::reset_to_empty(query_queue_);  // frees the memory of the queue
    }
  }
  if (!poll_queue_.empty() && poll_queue_.front().time < min_time) {
    while (!poll_queue_.empty() && poll_queue_.front().time < min_time) {
      forget_poll_update(poll_queue_.pop());
    }
    if (poll_queue_.empty()) {
      td::reset_to_empty(poll_queue_);
    }
  }
  if (!version_queue_.empty() && version_queue_.front().time < min_time) {
    while (!version_queue_.empty() && version_queue_.front().time < min_time) {
      forget_version(version_queue_.pop());
    }
    if (version_queue_.empty()) {
      td::reset_to_empty(version_queue_);
    }
  }
}

namespace {
// label values of the enumerations of MessageGapDetector in the order of their values
const char *const MESSAGE_PHASE_NAMES[] = {"normal", "overlap", "restart"};
const char *const MESSAGE_CAUSE_NAMES[] = {"unseen", "retired_drop", "outgoing_unconfirmed"};
const char *const MESSAGE_SOURCE_NAMES[] = {"send_succeeded", "new_incoming", "new_outgoing", "dropped"};
const char *const MESSAGE_OUTCOME_NAMES[] = {"queued",     "not_queued", "skipped", "deduplicated",
                                             "not_update", "dropped",    "unknown", "already_queued"};
static_assert(sizeof(MESSAGE_PHASE_NAMES) / sizeof(MESSAGE_PHASE_NAMES[0]) == MessageGapDetector::PHASE_COUNT, "");
static_assert(sizeof(MESSAGE_CAUSE_NAMES) / sizeof(MESSAGE_CAUSE_NAMES[0]) == MessageGapDetector::CAUSE_COUNT, "");
static_assert(sizeof(MESSAGE_SOURCE_NAMES) / sizeof(MESSAGE_SOURCE_NAMES[0]) == MessageGapDetector::SOURCE_COUNT, "");
static_assert(sizeof(MESSAGE_OUTCOME_NAMES) / sizeof(MESSAGE_OUTCOME_NAMES[0]) == MessageGapDetector::OUTCOME_COUNT,
              "");
}  // namespace

void MessageGapDetector::Counts::add(const Counts &other) {
  for (std::size_t source = 0; source < SOURCE_COUNT; source++) {
    checked[source] += other.checked[source];
  }
  for (std::size_t phase = 0; phase < PHASE_COUNT; phase++) {
    repeated[phase] += other.repeated[phase];
    for (std::size_t cause = 0; cause < CAUSE_COUNT; cause++) {
      missing[phase][cause] += other.missing[phase][cause];
      recovered[phase][cause] += other.recovered[phase][cause];
    }
  }
  for (std::size_t outcome = 0; outcome < OUTCOME_COUNT; outcome++) {
    repeat_outcomes[outcome] += other.repeat_outcomes[outcome];
  }
}

void MessageGapDetector::set_phase(Phase phase, double now) {
  CHECK(phase < Phase::Size);
  if (phase == Phase::Normal) {
    // the new instance of a usual restart, or of a hot handover after the old instance was closed, may still be
    // catching up; a cancelled restart may replay delayed updates; so the previous phase is kept for TIMEOUT
    if (phase_ != Phase::Normal && hold_until_ == 0.0) {
      hold_until_ = now + TIMEOUT;
    }
    return;
  }
  if (phase == Phase::Overlap && phase_ != Phase::Overlap) {
    switch_time_ = now;
  }
  hold_until_ = 0.0;
  phase_ = phase;
  if (gap_phase_ < phase) {
    gap_phase_ = phase;
  }
}

MessageGapDetector::MessageResult MessageGapDetector::on_message(td::int32 message_id, Source source, double now,
                                                                 td::int32 instance) {
  CHECK(source < Source::Size);
  counts_.checked[static_cast<std::size_t>(source)]++;
  if (source == Source::SendSucceeded && unconfirmed_outgoing_count_ > 0) {
    // the confirmation of a send ends it before its identifier is checked
    unconfirmed_outgoing_count_--;
  }
  MessageResult result;
  result.phase = phase_;
  bool is_dropped = source == Source::Dropped;
  td::int64 id = message_id;
  if (id <= 0) {
    result.max_id = max_id_;
    return result;
  }
  if (max_id_ == 0) {
    // the first message after the start of the bot only sets the baseline; earlier losses can't be detected
    max_id_ = id - 1;
    base_id_ = max_id_;
    first_receipts_.resize(FIRST_RECEIPT_COUNT);
  }

  // a drop of the old instance is kept in the previous range of drops, if it is contiguous and recent enough
  auto can_merge_drop = [&](const Range &range, double time) {
    return range.cause == Cause::RetiredDrop && !range.is_declared && range.phase == phase_ &&
           time - range.time < DROP_MERGE_TIME;
  };

  if (id > max_id_) {
    if (id == max_id_ + 1 && !is_dropped) {
      // the usual case
      max_id_ = id;
      gap_phase_ = phase_;
      recent_unconfirmed_outgoing_count_ = unconfirmed_outgoing_count_;
      add_first_receipt(id, source, instance, now);
      result.max_id = max_id_;
      return result;
    }
    if (id > max_id_ + 1) {
      // an unseen range gets the most specific phase since the arrival of the message before it; it can consist of own
      // messages of the bot, which TDLib didn't confirm yet, only if the bot sent at least as many meanwhile
      auto size = id - 1 - max_id_;
      auto cause = size <= recent_unconfirmed_outgoing_count_ ? Cause::OutgoingUnconfirmed : Cause::Unseen;
      ranges_.push_back(Range{max_id_ + 1, id - 1, now, gap_phase_, cause, false});
    }
    if (is_dropped) {
      if (!ranges_.empty() && ranges_.back().to == id - 1 && can_merge_drop(ranges_.back(), now)) {
        ranges_.back().to = id;
      } else {
        ranges_.push_back(Range{id, id, now, phase_, Cause::RetiredDrop, false});
      }
    }
    max_id_ = id;
    gap_phase_ = phase_;
    recent_unconfirmed_outgoing_count_ = unconfirmed_outgoing_count_;
    add_first_receipt(id, source, instance, now);
    result.max_id = max_id_;
    limit_range_count();
    return result;
  }

  result.max_id = max_id_;
  auto it = std::upper_bound(ranges_.begin(), ranges_.end(), id,
                             [](td::int64 value, const Range &range) { return value < range.from; });
  if (it == ranges_.begin() || (it - 1)->to < id) {
    // already received, unless it is older than the first message
    if (id > base_id_) {
      counts_.repeated[static_cast<std::size_t>(phase_)]++;
      result.is_repeated = true;
      const auto &receipt = first_receipts_[static_cast<std::size_t>(id % FIRST_RECEIPT_COUNT)];
      if (receipt.message_id == id) {
        result.has_first_receipt = true;
        result.first_receipt.source = static_cast<Source>(receipt.instance_source % QUEUED_BIT);
        result.first_receipt.instance = static_cast<td::int32>(receipt.instance_source / (2 * QUEUED_BIT));
        result.first_receipt.time = receipt.time;
      }
    }
    return result;
  }
  --it;

  if (is_dropped) {
    // the old instance drops a message, which no instance received yet, also one of a range, which can consist of own
    // unconfirmed messages: it is a message, which arrived; a declared or a dropped message stays as is
    if (it->is_declared || it->cause == Cause::RetiredDrop) {
      return result;
    }
    add_first_receipt(id, source, instance, now);
    auto index = static_cast<std::size_t>(it - ranges_.begin());
    Range range = *it;
    if (range.from == id && index > 0 && ranges_[index - 1].to == id - 1 &&
        can_merge_drop(ranges_[index - 1], range.time)) {
      ranges_[index - 1].to = id;
      if (range.to == id) {
        ranges_.erase(ranges_.begin() + index);
      } else {
        ranges_[index].from = id + 1;
      }
      return result;
    }
    // [from, id - 1] keeps its cause, [id, id] is dropped since the time the range was opened, [id + 1, to] keeps its
    // cause
    Range drop{id, id, range.time, phase_, Cause::RetiredDrop, false};
    auto drop_index = index;
    if (range.from < id) {
      ranges_[index].to = id - 1;
      drop_index++;
      ranges_.insert(ranges_.begin() + drop_index, drop);
    } else {
      ranges_[index] = drop;
    }
    if (id < range.to) {
      range.from = id + 1;
      ranges_.insert(ranges_.begin() + drop_index + 1, range);
    }
    limit_range_count();
    return result;
  }

  // the message was received; a message dropped by the old instance keeps the receipt of the drop
  add_first_receipt(id, source, instance, now);
  if (it->is_declared) {
    counts_.recovered[static_cast<std::size_t>(it->phase)][static_cast<std::size_t>(it->cause)]++;
    result.is_recovered = true;
    result.range_phase = it->phase;
    result.range_cause = it->cause;
    result.declared_time = it->time;
  }
  if (it->from == it->to) {
    ranges_.erase(it);
  } else if (id == it->from) {
    it->from++;
  } else if (id == it->to) {
    it->to--;
  } else {
    Range upper = *it;
    upper.from = id + 1;
    it->to = id - 1;
    ranges_.insert(it + 1, upper);
    limit_range_count();
  }
  return result;
}

void MessageGapDetector::add_first_receipt(td::int64 id, Source source, td::int32 instance, double now) {
  if (id <= max_id_ - static_cast<td::int64>(FIRST_RECEIPT_COUNT)) {
    return;  // older than the remembered identifiers; its entry belongs to a newer identifier
  }
  auto &receipt = first_receipts_[static_cast<std::size_t>(id % FIRST_RECEIPT_COUNT)];
  if (receipt.message_id == id) {
    return;  // dropped by the old instance before
  }
  receipt.time = now;
  receipt.message_id = static_cast<td::int32>(id);
  receipt.instance_source = static_cast<td::uint32>(instance) * (2 * QUEUED_BIT) + static_cast<td::uint32>(source);
}

void MessageGapDetector::on_repeat_outcome(RepeatOutcome outcome) {
  CHECK(outcome < RepeatOutcome::Size);
  counts_.repeat_outcomes[static_cast<std::size_t>(outcome)]++;
}

std::size_t MessageGapDetector::find_first_receipt(td::int64 id) const {
  if (id <= 0 || id > max_id_ || id <= max_id_ - static_cast<td::int64>(FIRST_RECEIPT_COUNT) ||
      first_receipts_.empty()) {
    return FIRST_RECEIPT_COUNT;
  }
  auto index = static_cast<std::size_t>(id % FIRST_RECEIPT_COUNT);
  return first_receipts_[index].message_id == id ? index : FIRST_RECEIPT_COUNT;
}

bool MessageGapDetector::is_queued(td::int32 message_id) const {
  auto index = find_first_receipt(message_id);
  return index != FIRST_RECEIPT_COUNT && (first_receipts_[index].instance_source & QUEUED_BIT) != 0;
}

void MessageGapDetector::set_queued(td::int32 message_id) {
  auto index = find_first_receipt(message_id);
  if (index != FIRST_RECEIPT_COUNT) {
    first_receipts_[index].instance_source |= QUEUED_BIT;
  }
}

MessageGapDetector::CheckResult MessageGapDetector::check(double now) {
  CheckResult result;
  result.early_count = early_count_;
  early_count_ = 0;
  if (hold_until_ != 0.0 && now >= hold_until_) {
    hold_until_ = 0.0;
    phase_ = Phase::Normal;
  }
  bool has_expired = false;
  for (auto &range : ranges_) {
    if (range.is_declared) {
      has_expired |= now - range.time >= DECLARED_TTL;
      continue;
    }
    if (now - range.time >= TIMEOUT) {
      result.gaps.push_back(Gap{range.from, range.to, range.phase, range.cause, range.time});
      add_missing(range);
      range.is_declared = true;
      range.time = now;
    }
  }
  if (has_expired) {
    td::remove_if(ranges_, [now](const Range &range) { return range.is_declared && now - range.time >= DECLARED_TTL; });
  }
  return result;
}

td::string MessageGapDetector::get_gap_description(const Gap &gap) const {
  auto count = gap.to - gap.from + 1;
  td::StringBuilder sb;
  if (count == 1) {
    sb << "1 message " << gap.from;
  } else {
    sb << count << " messages " << gap.from << '-' << gap.to;
  }
  sb << " of private chats and basic groups: phase " << get_phase_name(gap.phase) << ", cause "
     << get_cause_name(gap.cause);
  if (switch_time_ == 0.0) {
    sb << ", no hot handover since the start of the bot";
  } else if (gap.notice_time >= switch_time_) {
    sb << ", noticed " << td::StringBuilder::FixedDouble(gap.notice_time - switch_time_, 3)
       << " seconds after the last switch of a hot handover";
  } else {
    sb << ", noticed " << td::StringBuilder::FixedDouble(switch_time_ - gap.notice_time, 3)
       << " seconds before the last switch of a hot handover";
  }
  return sb.as_cslice().str();
}

td::vector<td::string> MessageGapDetector::get_log_lines(const CheckResult &result, td::Slice bot_label) const {
  // the lines don't contain chat identifiers; a message identifier of the Bot API is known only in its chat
  td::vector<td::string> lines;
  td::int64 more_count = 0;
  for (std::size_t i = 0; i < result.gaps.size(); i++) {
    const auto &gap = result.gaps[i];
    if (i < MAX_LOGGED_GAPS) {
      lines.push_back(PSTRING() << "Bot " << bot_label << " is missing " << get_gap_description(gap));
    } else {
      more_count += gap.to - gap.from + 1;
    }
  }
  if (result.gaps.size() > MAX_LOGGED_GAPS) {
    td::StringBuilder sb;
    sb << "Bot " << bot_label << " is missing " << more_count << " more messages in "
       << (result.gaps.size() - MAX_LOGGED_GAPS) << " more gaps:";
    auto end = td::min(result.gaps.size(), MAX_LOGGED_GAPS + MAX_LISTED_GAPS);
    for (std::size_t i = MAX_LOGGED_GAPS; i < end; i++) {
      const auto &gap = result.gaps[i];
      sb << ' ' << gap.from;
      if (gap.to != gap.from) {
        sb << '-' << gap.to;
      }
    }
    if (end < result.gaps.size()) {
      sb << " and " << (result.gaps.size() - end) << " more gaps";
    }
    lines.push_back(sb.as_cslice().str());
  }
  if (result.early_count != 0) {
    lines.push_back(PSTRING() << "Bot " << bot_label << " is missing " << result.early_count
                              << " messages, which were counted before the timeout, because more than " << MAX_RANGES
                              << " gaps were open");
  }
  return lines;
}

namespace {
td::StringBuilder &operator<<(td::StringBuilder &sb, const MessageGapDetector::Receipt &receipt) {
  return sb << "source " << MessageGapDetector::get_source_name(receipt.source) << ", instance " << receipt.instance;
}

void append_suppressed_count(td::StringBuilder &sb, td::int64 suppressed_count) {
  if (suppressed_count != 0) {
    sb << "; " << suppressed_count << " earlier lines about repeated or recovered messages were suppressed";
  }
}
}  // namespace

td::string MessageGapDetector::get_repeat_line(td::Slice bot_label, td::int32 message_id, Source source,
                                               bool is_outgoing, td::int32 instance, bool is_old_instance,
                                               const MessageResult &result, double now, td::int64 suppressed_count) {
  td::StringBuilder sb;
  sb << "Bot " << bot_label << " received message " << message_id << " again: " << Receipt{source, instance, now}
     << " (" << (is_old_instance ? "old" : "active") << "), " << (is_outgoing ? "outgoing" : "incoming") << ", phase "
     << get_phase_name(result.phase) << ", highest message " << result.max_id << "; first receipt";
  if (result.has_first_receipt) {
    sb << ": " << result.first_receipt << ", " << td::StringBuilder::FixedDouble(now - result.first_receipt.time, 3)
       << " seconds ago";
  } else {
    sb << " unknown";
  }
  append_suppressed_count(sb, suppressed_count);
  return sb.as_cslice().str();
}

td::string MessageGapDetector::get_recovered_line(td::Slice bot_label, td::int32 message_id, Source source,
                                                  td::int32 instance, bool is_old_instance, const MessageResult &result,
                                                  double now, td::int64 suppressed_count) {
  td::StringBuilder sb;
  sb << "Bot " << bot_label << " received message " << message_id << " declared missing: phase "
     << get_phase_name(result.range_phase) << ", cause " << get_cause_name(result.range_cause) << ", declared "
     << td::StringBuilder::FixedDouble(now - result.declared_time, 3) << " seconds ago; "
     << Receipt{source, instance, now} << " (" << (is_old_instance ? "old" : "active") << ')';
  append_suppressed_count(sb, suppressed_count);
  return sb.as_cslice().str();
}

td::string MessageGapDetector::get_outcome_line(td::Slice bot_label, td::int32 message_id, td::int32 instance,
                                                RepeatOutcome outcome, td::Slice skip_reason, td::int64 update_id,
                                                td::int64 suppressed_count) {
  td::StringBuilder sb;
  sb << "Bot " << bot_label << " handled message " << message_id << " received again by instance " << instance << ": ";
  switch (outcome) {
    case RepeatOutcome::Queued:
      sb << "queued as update " << update_id;
      break;
    case RepeatOutcome::NotQueued:
      sb << "not queued: filtered by allowed_updates or failed";
      break;
    case RepeatOutcome::Skipped:
      sb << "skipped: " << skip_reason;
      break;
    case RepeatOutcome::Deduplicated:
      sb << "skipped as a duplicate of the other instance";
      break;
    case RepeatOutcome::NotUpdate:
      sb << "not an update: sent by the bot";
      break;
    case RepeatOutcome::Dropped:
      sb << "dropped by the old instance";
      break;
    case RepeatOutcome::Unknown:
      sb << "unknown: the instance was closed before the message was handled";
      break;
    case RepeatOutcome::AlreadyQueued:
      sb << "skipped: already queued as a message update";
      break;
    default:
      UNREACHABLE();
  }
  append_suppressed_count(sb, suppressed_count);
  return sb.as_cslice().str();
}

void MessageGapDetector::write_counts(MetricsWriter &writer, td::Slice checked_name, td::Slice repeated_name,
                                      td::Slice missing_name, td::Slice recovered_name, td::Slice outcome_name,
                                      td::Slice labels, const Counts &counts, bool need_zeros) {
  td::Slice separator(labels.empty() ? "" : ",");
  for (std::size_t source = 0; source < SOURCE_COUNT; source++) {
    if (need_zeros || counts.checked[source] != 0) {
      writer.add(checked_name, PSLICE() << labels << separator << "source=\"" << MESSAGE_SOURCE_NAMES[source] << '"',
                 counts.checked[source]);
    }
  }
  for (std::size_t phase = 0; phase < PHASE_COUNT; phase++) {
    if (need_zeros || counts.repeated[phase] != 0) {
      writer.add(repeated_name, PSLICE() << labels << separator << "phase=\"" << MESSAGE_PHASE_NAMES[phase] << '"',
                 counts.repeated[phase]);
    }
  }
  for (std::size_t phase = 0; phase < PHASE_COUNT; phase++) {
    for (std::size_t cause = 0; cause < CAUSE_COUNT; cause++) {
      auto missing = counts.missing[phase][cause];
      auto recovered = counts.recovered[phase][cause];
      if (!need_zeros && missing == 0 && recovered == 0) {
        continue;
      }
      td::string gap_labels = PSTRING() << labels << separator << "phase=\"" << MESSAGE_PHASE_NAMES[phase]
                                        << "\",cause=\"" << MESSAGE_CAUSE_NAMES[cause] << '"';
      if (need_zeros || missing != 0) {
        writer.add(missing_name, gap_labels, missing);
      }
      if (need_zeros || recovered != 0) {
        writer.add(recovered_name, gap_labels, recovered);
      }
    }
  }
  for (std::size_t outcome = 0; outcome < OUTCOME_COUNT; outcome++) {
    if (need_zeros || counts.repeat_outcomes[outcome] != 0) {
      writer.add(outcome_name, PSLICE() << labels << separator << "outcome=\"" << MESSAGE_OUTCOME_NAMES[outcome] << '"',
                 counts.repeat_outcomes[outcome]);
    }
  }
}

td::Slice MessageGapDetector::get_phase_name(Phase phase) {
  auto index = static_cast<std::size_t>(phase);
  CHECK(index < PHASE_COUNT);
  return td::Slice(MESSAGE_PHASE_NAMES[index]);
}

void MessageGapDetector::on_outgoing_message(bool is_started) {
  if (is_started) {
    unconfirmed_outgoing_count_++;
    recent_unconfirmed_outgoing_count_++;
  } else if (unconfirmed_outgoing_count_ > 0) {
    unconfirmed_outgoing_count_--;
  }
}

td::Slice MessageGapDetector::get_cause_name(Cause cause) {
  auto index = static_cast<std::size_t>(cause);
  CHECK(index < CAUSE_COUNT);
  return td::Slice(MESSAGE_CAUSE_NAMES[index]);
}

td::Slice MessageGapDetector::get_source_name(Source source) {
  auto index = static_cast<std::size_t>(source);
  CHECK(index < SOURCE_COUNT);
  return td::Slice(MESSAGE_SOURCE_NAMES[index]);
}

void MessageGapDetector::add_missing(const Range &range) {
  counts_.missing[static_cast<std::size_t>(range.phase)][static_cast<std::size_t>(range.cause)] +=
      range.to - range.from + 1;
}

void MessageGapDetector::limit_range_count() {
  if (ranges_.size() <= MAX_RANGES) {
    return;
  }
  // the lowest ranges are the oldest ones; open ranges among them are declared missing before the timeout
  auto excess = ranges_.size() - MAX_RANGES;
  for (std::size_t i = 0; i < excess; i++) {
    if (!ranges_[i].is_declared) {
      add_missing(ranges_[i]);
      early_count_ += ranges_[i].to - ranges_[i].from + 1;
    }
  }
  ranges_.erase(ranges_.begin(), ranges_.begin() + excess);
}

bool LogLineLimiter::allow(double now, td::int64 &suppressed_count) {
  if (line_count_ == 0 || now >= period_start_ + PERIOD) {
    period_start_ = now;
    line_count_ = 0;
  }
  if (line_count_ >= MAX_LINES) {
    suppressed_count_++;
    return false;
  }
  line_count_++;
  suppressed_count = suppressed_count_;
  suppressed_count_ = 0;
  return true;
}

static td::Status write_file_synced(td::CSlice path, td::Slice data, td::CSlice dir) {
  TRY_STATUS(td::atomic_write_file(path, data));
#if TD_PORT_POSIX
  // the rename must be durable too; errors are ignored, because some file systems don't support it
  int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (dir_fd >= 0) {
    ::fsync(dir_fd);
    ::close(dir_fd);
  }
#endif
  return td::Status::OK();
}

static td::Result<td::int64> copy_database(td::CSlice from_binlog, td::CSlice to_dir, td::CSlice to_binlog) {
  TRY_RESULT(stat_before, td::stat(from_binlog));
  TRY_RESULT(data, td::read_file_str(from_binlog));
  TRY_RESULT(stat_after, td::stat(from_binlog));
  auto size = static_cast<td::int64>(data.size());
  if (stat_before.size_ != size || stat_after.size_ != size || stat_before.mtime_nsec_ != stat_after.mtime_nsec_) {
    // a record could be torn
    return td::Status::Error(DATABASE_CHANGED_ERROR_CODE, "the database changed during the copy");
  }
  TRY_STATUS(td::mkpath(to_dir));
  TRY_STATUS(write_file_synced(to_binlog, data, to_dir));
  return size;
}

td::Result<td::int64> copy_database_and_switch(td::CSlice from_binlog, td::CSlice to_dir, td::CSlice to_binlog,
                                               td::CSlice pointer_path, char slot, double deadline) {
  if (td::Time::now() >= deadline) {
    // the task waited too long to be started
    return td::Status::Error("the cut wasn't finished in time");
  }
  auto r_size = copy_database(from_binlog, to_dir, to_binlog);
  if (r_size.is_error()) {
    auto error = r_size.move_as_error();
    if (error.code() == DATABASE_CHANGED_ERROR_CODE) {
      return error.move_as_error_prefix("failed to copy the database: ");
    }
    // an error of the file system keeps its errno code and its description only in the message, so that the code isn't
    // taken for another one
    return td::Status::Error(PSLICE() << "failed to copy the database: " << error);
  }
  if (td::Time::now() >= deadline) {
    return td::Status::Error("the cut wasn't finished in time");
  }
  auto pointer_dir = pointer_path.substr(0, pointer_path.rfind(TD_DIR_SLASH) + 1).str();
  auto status = write_file_synced(pointer_path, td::Slice(&slot, 1), pointer_dir);
  if (status.is_error()) {
    return td::Status::Error(PSLICE() << "failed to switch the database: " << status.message());
  }
  return r_size;
}

}  // namespace telegram_bot_api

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
  switch (td_api_update_id) {
    // messages of private chats and basic groups are in the common message box, which is received from the cut by
    // the new instance; messages of supergroups and channels have their own boxes and are deduplicated
    case td::td_api::updateNewMessage::ID:
    case td::td_api::updateMessageEdited::ID:
      return RetiredUpdateAction::DropIfNotSupergroup;
    // the updates with QTS are acknowledged by the old instance only up to the cut, so they are received by the new
    // instance
    case td::td_api::updatePollAnswer::ID:
    case td::td_api::updateChatMember::ID:
    case td::td_api::updateNewChatJoinRequest::ID:
    case td::td_api::updateChatBoost::ID:
    case td::td_api::updateMessageReaction::ID:
    case td::td_api::updateMessageReactions::ID:
    case td::td_api::updateBusinessConnection::ID:
    case td::td_api::updateNewBusinessMessage::ID:
    case td::td_api::updateBusinessMessageEdited::ID:
    case td::td_api::updateBusinessMessagesDeleted::ID:
    case td::td_api::updatePaidMediaPurchased::ID:
    case td::td_api::updateManagedBot::ID:
    case td::td_api::updateNewGuestQuery::ID:
    case td::td_api::updateUserSubscription::ID:
      return RetiredUpdateAction::Drop;
    default:
      // updates without a sequence (queries, custom events, stopped drafts) are received only by one instance, polls
      // are deduplicated, and all other updates change objects, which are needed by active requests
      return RetiredUpdateAction::Handle;
  }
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
}

bool HandoverDedup::is_duplicate(td::int32 instance_id, td::string key, double now) {
  if (!is_active()) {
    return false;
  }
  if (now >= next_gc_time_) {
    next_gc_time_ = now + GC_PERIOD;
    td::table_remove_if(entries_, [&](const auto &it) { return it.second.time < now - ENTRY_TTL; });
  }
  auto it = entries_.find(key);
  if (it != entries_.end()) {
    if (it->second.instance_id == instance_id) {
      return false;
    }
    entries_.erase(it);
    skipped_count_++;
    return true;
  }
  if (is_overlap_) {
    entries_.emplace(std::move(key), Entry{instance_id, now});
  }
  return false;
}

void HandoverDedup::on_old_instance_closed(td::int32 old_instance_id) {
  is_overlap_ = false;
  td::table_remove_if(entries_, [&](const auto &it) { return it.second.instance_id != old_instance_id; });
}

namespace {
// label values of the enumerations of MessageGapDetector in the order of their values
const char *const MESSAGE_PHASE_NAMES[] = {"normal", "overlap", "restart"};
const char *const MESSAGE_CAUSE_NAMES[] = {"unseen", "retired_drop"};
static_assert(sizeof(MESSAGE_PHASE_NAMES) / sizeof(MESSAGE_PHASE_NAMES[0]) == MessageGapDetector::PHASE_COUNT, "");
static_assert(sizeof(MESSAGE_CAUSE_NAMES) / sizeof(MESSAGE_CAUSE_NAMES[0]) == MessageGapDetector::CAUSE_COUNT, "");
}  // namespace

void MessageGapDetector::Counts::add(const Counts &other) {
  checked += other.checked;
  for (std::size_t phase = 0; phase < PHASE_COUNT; phase++) {
    for (std::size_t cause = 0; cause < CAUSE_COUNT; cause++) {
      missing[phase][cause] += other.missing[phase][cause];
      recovered[phase][cause] += other.recovered[phase][cause];
    }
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

void MessageGapDetector::on_message(td::int32 message_id, bool is_dropped, double now) {
  counts_.checked++;
  td::int64 id = message_id;
  if (id <= 0) {
    return;
  }
  if (max_id_ == 0) {
    // the first message after the start of the bot only sets the baseline; earlier losses can't be detected
    max_id_ = id - 1;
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
      return;
    }
    if (id > max_id_ + 1) {
      // an unseen range gets the most specific phase since the arrival of the message before it
      ranges_.push_back(Range{max_id_ + 1, id - 1, now, gap_phase_, Cause::Unseen, false});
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
    return limit_range_count();
  }

  auto it = std::upper_bound(ranges_.begin(), ranges_.end(), id,
                             [](td::int64 value, const Range &range) { return value < range.from; });
  if (it == ranges_.begin()) {
    return;  // already received
  }
  --it;
  if (it->to < id) {
    return;  // already received
  }

  if (is_dropped) {
    // the old instance drops a message, which no instance received yet; a declared or a dropped message stays as is
    if (it->is_declared || it->cause != Cause::Unseen) {
      return;
    }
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
      return;
    }
    // [from, id - 1] stays unseen, [id, id] is dropped since the time the range was opened, [id + 1, to] stays unseen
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
    return limit_range_count();
  }

  // the message was received
  if (it->is_declared) {
    counts_.recovered[static_cast<std::size_t>(it->phase)][static_cast<std::size_t>(it->cause)]++;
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
    lines.push_back(PSTRING() << "Bot " << bot_label << " is missing " << more_count << " more messages in "
                              << (result.gaps.size() - MAX_LOGGED_GAPS) << " more gaps");
  }
  if (result.early_count != 0) {
    lines.push_back(PSTRING() << "Bot " << bot_label << " is missing " << result.early_count
                              << " messages, which were counted before the timeout, because more than " << MAX_RANGES
                              << " gaps were open");
  }
  return lines;
}

void MessageGapDetector::write_counts(MetricsWriter &writer, td::Slice checked_name, td::Slice missing_name,
                                      td::Slice recovered_name, td::Slice labels, const Counts &counts,
                                      bool need_zeros) {
  if (need_zeros || counts.checked != 0) {
    writer.add(checked_name, labels, counts.checked);
  }
  for (std::size_t phase = 0; phase < PHASE_COUNT; phase++) {
    for (std::size_t cause = 0; cause < CAUSE_COUNT; cause++) {
      auto missing = counts.missing[phase][cause];
      auto recovered = counts.recovered[phase][cause];
      if (!need_zeros && missing == 0 && recovered == 0) {
        continue;
      }
      td::string gap_labels = PSTRING() << labels << (labels.empty() ? "" : ",") << "phase=\""
                                        << MESSAGE_PHASE_NAMES[phase] << "\",cause=\"" << MESSAGE_CAUSE_NAMES[cause]
                                        << '"';
      if (need_zeros || missing != 0) {
        writer.add(missing_name, gap_labels, missing);
      }
      if (need_zeros || recovered != 0) {
        writer.add(recovered_name, gap_labels, recovered);
      }
    }
  }
}

td::Slice MessageGapDetector::get_phase_name(Phase phase) {
  auto index = static_cast<std::size_t>(phase);
  CHECK(index < PHASE_COUNT);
  return td::Slice(MESSAGE_PHASE_NAMES[index]);
}

td::Slice MessageGapDetector::get_cause_name(Cause cause) {
  auto index = static_cast<std::size_t>(cause);
  CHECK(index < CAUSE_COUNT);
  return td::Slice(MESSAGE_CAUSE_NAMES[index]);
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

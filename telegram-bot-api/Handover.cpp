//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#include "telegram-bot-api/Handover.h"

#include "td/telegram/td_api.h"

#include "td/utils/algorithm.h"
#include "td/utils/filesystem.h"
#include "td/utils/misc.h"
#include "td/utils/port/config.h"
#include "td/utils/port/path.h"
#include "td/utils/port/Stat.h"
#include "td/utils/SliceBuilder.h"
#include "td/utils/Time.h"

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

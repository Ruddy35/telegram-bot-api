//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#pragma once

// Parts of hot handovers of a bot to a new TDLib instance during a graceful restart, which don't depend on Client;
// see RESTARTS.md, "Hot handover"

#include "td/utils/common.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"

namespace telegram_bot_api {

// maximum time to wait for the temporary key, which the old instance prepares for the new one; the bot isn't paused
constexpr double RESTART_SUCCESSOR_KEY_TIMEOUT = 10.0;
// time without TDLib updates after network is disabled before the cut
constexpr double RESTART_HOT_QUIET_DELAY = 0.1;
// maximum time from the delay of all requests to the switch to the new instance; the restart is cancelled otherwise
constexpr double RESTART_HOT_CUT_TIMEOUT = 2.0;
// maximum time, during which the old instance finishes its active requests after the switch
constexpr double RETIRED_INSTANCE_MAX_LIFETIME = 3600.0;
// maximum time after the switch, during which requests are sent to the old instance until the new one is connected
constexpr double RESTART_SUCCESSOR_CONNECT_TIMEOUT = 5.0;

// test only: the value of <name> in the environment variable TELEGRAM_BOT_API_TEST_HOOKS, a comma-separated list of
// <name>=<value>, or default_value, which is the production value; see VERIFICATION.md for the names
double get_test_hook(td::Slice name, double default_value);

// what the old instance does with a TDLib update received after the switch; the new instance receives the updates
// sent after the cut, so only the updates without a sequence and the updates of channel message boxes, which both
// instances can receive, are handled; the updates of objects are handled, because the active requests need them
enum class RetiredUpdateAction : td::int32 { Handle, Drop, DropIfNotSupergroup };

RetiredUpdateAction get_retired_update_action(td::int32 td_api_update_id);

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
// skipped by the other one
class HandoverDedup {
 public:
  // returns a new identifier for an instance
  td::int32 add_instance();

  // the old instance was retired: both instances may deliver the same updates; skipped updates are counted from now
  void start();

  bool is_active() const {
    return is_overlap_ || !entries_.empty();
  }

  // returns true if the update was delivered by another instance
  bool is_duplicate(td::int32 instance_id, td::string key, double now);

  // the old instance was closed; the updates it delivered are still skipped once by the new instance
  void on_old_instance_closed(td::int32 old_instance_id);

  // returns the number of updates skipped since the last start
  td::int64 get_skipped_count() const {
    return skipped_count_;
  }

  std::size_t size() const {
    return entries_.size();
  }

  // entries are kept for a day, which is the maximum lifetime of message updates in the update queue
  static constexpr double ENTRY_TTL = 86400.0;
  static constexpr double GC_PERIOD = 60.0;

 private:
  struct Entry {
    td::int32 instance_id = 0;
    double time = 0.0;
  };
  td::FlatHashMap<td::string, Entry> entries_;
  td::int32 last_instance_id_ = 0;
  bool is_overlap_ = false;
  td::int64 skipped_count_ = 0;
  double next_gc_time_ = 0.0;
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

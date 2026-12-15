//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Unit tests of the parts of hot handovers in telegram-bot-api/Handover.cpp: the action of the old instance for each
// TDLib update after the switch, the deduplication of updates delivered by both instances, the methods, which are sent
// to the new instance right after the switch, the parsing of test hooks, the copy of the database with the switch of
// the slot pointer, and the codes of the errors of restarts (telegram-bot-api/BotMetrics.h), which carry the failure
// reason and must never be confused with errno codes or with the code of a changed database. Also the detector of
// missing messages of private chats and basic groups (MessageGapDetector), which works always, with its metrics and log
// lines and a micro-benchmark.
//
// Usage: handover-test <path to telegram-bot-api/Client.cpp>
// The source of Client::on_update is read to check that every TDLib update handled by it is classified here, and the
// sources of Client.cpp, ClientManager.cpp, ClientManagerMetrics.cpp and BotMetrics.cpp in the same directory to check
// the calls of the detector.
//
#include "telegram-bot-api/BotMetrics.h"
#include "telegram-bot-api/Handover.h"
#include "telegram-bot-api/MetricsWriter.h"

#include "td/telegram/td_api.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/misc.h"
#include "td/utils/port/FileFd.h"
#include "td/utils/port/path.h"
#include "td/utils/port/Stat.h"
#include "td/utils/Slice.h"
#include "td/utils/Time.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

using telegram_bot_api::HandoverDedup;
using telegram_bot_api::MessageGapDetector;
using telegram_bot_api::RetiredUpdateAction;
namespace td_api = td::td_api;

int failures = 0;

#define CHECK_TEST(condition, ...)            \
  do {                                        \
    if (!(condition)) {                       \
      std::printf("FAILED %s: ", #condition); \
      std::printf(__VA_ARGS__);               \
      std::printf(" at line %d\n", __LINE__); \
      failures++;                             \
    }                                         \
  } while (false)

struct UpdateAction {
  const char *name;
  td::int32 id;
  RetiredUpdateAction action;
};

#define HANDLE(name) \
  { #name, td_api::name::ID, RetiredUpdateAction::Handle }
#define DROP(name) \
  { #name, td_api::name::ID, RetiredUpdateAction::Drop }
#define DROP_IF_NOT_SUPERGROUP(name) \
  { #name, td_api::name::ID, RetiredUpdateAction::DropIfNotSupergroup }

// every update handled by Client::on_update with its origin (design of hot handovers, section 6.2)
const std::vector<UpdateAction> HANDLED_UPDATES = {
    // the common message box, which the new instance receives from the cut, unless the chat is a supergroup or a
    // channel with its own box
    DROP_IF_NOT_SUPERGROUP(updateNewMessage), DROP_IF_NOT_SUPERGROUP(updateMessageEdited),
    // QTS, acknowledged by the old instance only up to the cut
    DROP(updatePollAnswer), DROP(updateChatMember), DROP(updateNewChatJoinRequest), DROP(updateChatBoost),
    DROP(updateMessageReaction), DROP(updateMessageReactions), DROP(updateBusinessConnection),
    DROP(updateNewBusinessMessage), DROP(updateBusinessMessageEdited), DROP(updateBusinessMessagesDeleted),
    DROP(updatePaidMediaPurchased), DROP(updateManagedBot), DROP(updateNewGuestQuery), DROP(updateUserSubscription),
    // without a sequence: received by one instance only
    HANDLE(updateNewInlineQuery), HANDLE(updateNewChosenInlineResult), HANDLE(updateNewCallbackQuery),
    HANDLE(updateNewBusinessCallbackQuery), HANDLE(updateNewInlineCallbackQuery), HANDLE(updateNewShippingQuery),
    HANDLE(updateNewPreCheckoutQuery), HANDLE(updateNewCustomEvent), HANDLE(updateNewCustomQuery),
    HANDLE(updateStopMessageDraft),
    // several origins; deduplicated
    HANDLE(updatePoll),
    // states of objects, which are needed by active requests
    HANDLE(updateAuthorizationState), HANDLE(updateMessageSendSucceeded), HANDLE(updateMessageSendFailed),
    HANDLE(updateStoryPostSucceeded), HANDLE(updateStoryPostFailed), HANDLE(updateMessageContent),
    HANDLE(updateMessageSuggestedPostInfo), HANDLE(updateDeleteMessages), HANDLE(updateFile),
    HANDLE(updateFileGenerationStart), HANDLE(updateNewChat), HANDLE(updateChatTitle), HANDLE(updateChatPhoto),
    HANDLE(updateChatPermissions), HANDLE(updateChatMessageAutoDeleteTime), HANDLE(updateChatEmojiStatus),
    HANDLE(updateChatAvailableReactions), HANDLE(updateChatAccentColors), HANDLE(updateChatHasProtectedContent),
    HANDLE(updateUser), HANDLE(updateUserFullInfo), HANDLE(updateBasicGroup), HANDLE(updateBasicGroupFullInfo),
    HANDLE(updateSupergroup), HANDLE(updateCommunity), HANDLE(updateSupergroupFullInfo), HANDLE(updateOption),
    HANDLE(updateConnectionState)};

// returns names of the updates in the cases of the function Client::on_update
std::set<std::string> read_handled_update_names(const char *client_source_path) {
  std::set<std::string> result;
  auto r_source = td::read_file_str(td::CSlice(client_source_path));
  if (r_source.is_error()) {
    CHECK_TEST(false, "can't read %s", client_source_path);
    return result;
  }
  const std::string source = r_source.move_as_ok();
  auto begin = source.find("\nvoid Client::on_update(object_ptr<td_api::Object> result) {");
  auto end = source.find("\n}\n", begin);
  CHECK_TEST(begin != std::string::npos && end != std::string::npos, "Client::on_update isn't found");
  if (begin == std::string::npos || end == std::string::npos) {
    return result;
  }
  // only the cases of the top-level switch, which are updates; nested switches are over other types
  const std::string prefix = "case td_api::";
  for (auto pos = source.find(prefix + "update", begin); pos < end; pos = source.find(prefix + "update", pos + 1)) {
    auto name_begin = pos + prefix.size();
    auto name_end = source.find("::ID", name_begin);
    result.insert(source.substr(name_begin, name_end - name_begin));
  }
  return result;
}

void test_retired_update_actions(const char *client_source_path) {
  std::set<std::string> classified;
  for (auto &update : HANDLED_UPDATES) {
    auto action = telegram_bot_api::get_retired_update_action(update.id);
    CHECK_TEST(action == update.action, "%s: action %d instead of %d", update.name, static_cast<int>(action),
               static_cast<int>(update.action));
    classified.insert(update.name);
  }
  auto handled = read_handled_update_names(client_source_path);
  CHECK_TEST(handled.size() > 50, "%zu handled updates", handled.size());
  for (auto &name : handled) {
    CHECK_TEST(classified.count(name) == 1, "the update %s handled by Client::on_update isn't classified",
               name.c_str());
  }
  for (auto &name : classified) {
    CHECK_TEST(handled.count(name) == 1, "the update %s isn't handled by Client::on_update", name.c_str());
  }
  // updates, which aren't handled by the Client, are passed
  for (auto id : {td_api::updateChatLastMessage::ID, td_api::updateUnreadMessageCount::ID, td_api::updateChatAction::ID,
                  td_api::updateTermsOfService::ID}) {
    CHECK_TEST(telegram_bot_api::get_retired_update_action(id) == RetiredUpdateAction::Handle, "update %d", id);
  }
}

void test_dedup() {
  using telegram_bot_api::get_message_dedup_key;
  using telegram_bot_api::get_poll_dedup_key;
  HandoverDedup dedup;
  auto a = dedup.add_instance();
  auto b = dedup.add_instance();
  CHECK_TEST(a != b && a != 0 && b != 0, "instances %d and %d", a, b);
  auto key = get_message_dedup_key(-1001234567890, 5 << 20, 1700000000, td_api::messageText::ID);

  // nothing is remembered before the old instance is retired
  CHECK_TEST(!dedup.is_active(), "active before start");
  CHECK_TEST(!dedup.is_duplicate(a, key, 1.0), "duplicate before start");
  CHECK_TEST(!dedup.is_duplicate(b, key, 1.0), "duplicate before start");
  CHECK_TEST(dedup.size() == 0, "%zu entries before start", dedup.size());

  // during the overlap the update delivered by one instance is skipped once by the other one
  dedup.start();
  CHECK_TEST(dedup.is_active(), "inactive after start");
  CHECK_TEST(!dedup.is_duplicate(a, key, 2.0), "first delivery");
  CHECK_TEST(!dedup.is_duplicate(a, key, 2.0), "the same instance");
  CHECK_TEST(dedup.is_duplicate(b, key, 3.0), "the other instance");
  CHECK_TEST(dedup.size() == 0, "the entry must be erased");
  CHECK_TEST(!dedup.is_duplicate(b, key, 3.0), "skipped only once");
  CHECK_TEST(dedup.is_duplicate(a, key, 3.0), "in the other order");
  CHECK_TEST(dedup.get_skipped_count() == 2, "%d skipped", static_cast<int>(dedup.get_skipped_count()));

  // entries of the new instance aren't needed after the old instance is closed; entries of the old instance are checked
  // and erased by the new one
  auto key_a = get_message_dedup_key(-1001234567890, 6 << 20, 1700000001, td_api::messageText::ID);
  auto key_b = get_message_dedup_key(-1001234567890, 7 << 20, 1700000002, td_api::messageText::ID);
  CHECK_TEST(!dedup.is_duplicate(a, key_a, 4.0), "first delivery by the old instance");
  CHECK_TEST(!dedup.is_duplicate(b, key_b, 4.0), "first delivery by the new instance");
  dedup.on_old_instance_closed(a);
  CHECK_TEST(dedup.size() == 1, "%zu entries after the old instance is closed", dedup.size());
  CHECK_TEST(dedup.is_duplicate(b, key_a, 5.0), "delivered by the old instance");
  CHECK_TEST(dedup.size() == 0 && !dedup.is_active(), "inactive after the tail");
  auto key_c = get_message_dedup_key(-1001234567890, 8 << 20, 1700000003, td_api::messageText::ID);
  CHECK_TEST(!dedup.is_duplicate(b, key_c, 6.0) && dedup.size() == 0, "nothing is remembered after the overlap");
  CHECK_TEST(dedup.get_skipped_count() == 3, "%d skipped", static_cast<int>(dedup.get_skipped_count()));

  // the next handover counts only its own skipped updates
  auto e = dedup.add_instance();
  dedup.start();
  CHECK_TEST(dedup.get_skipped_count() == 0, "%d skipped after the next start",
             static_cast<int>(dedup.get_skipped_count()));
  CHECK_TEST(!dedup.is_duplicate(b, key_c, 7.0) && dedup.is_duplicate(e, key_c, 7.0), "the next overlap");
  CHECK_TEST(dedup.get_skipped_count() == 1, "%d skipped in the next overlap",
             static_cast<int>(dedup.get_skipped_count()));

  // entries expire in a day; expired entries are erased once in GC_PERIOD
  HandoverDedup ttl;
  auto c = ttl.add_instance();
  auto d = ttl.add_instance();
  ttl.start();
  auto second_time = 10.0 + HandoverDedup::ENTRY_TTL - 1;
  CHECK_TEST(!ttl.is_duplicate(c, key, 10.0), "first delivery");
  CHECK_TEST(!ttl.is_duplicate(c, key_a, second_time), "second key");
  CHECK_TEST(ttl.size() == 2, "%zu entries", ttl.size());
  CHECK_TEST(!ttl.is_duplicate(d, key, second_time + HandoverDedup::GC_PERIOD), "expired entry");
  CHECK_TEST(ttl.is_duplicate(d, key_a, second_time + HandoverDedup::GC_PERIOD), "entry, which isn't expired");

  // keys don't depend on identifiers of objects of an instance, but differ by edit date, content type and voter counts
  CHECK_TEST(key != get_message_dedup_key(-1001234567890, 5 << 20, 1700000001, td_api::messageText::ID), "edit date");
  CHECK_TEST(key != get_message_dedup_key(-1001234567890, 5 << 20, 1700000000, td_api::messagePhoto::ID), "content");
  CHECK_TEST(key != get_message_dedup_key(-1001234567891, 5 << 20, 1700000000, td_api::messageText::ID), "chat");
  CHECK_TEST(key == get_message_dedup_key(-1001234567890, 5 << 20, 1700000000, td_api::messageText::ID), "same");
  auto poll = get_poll_dedup_key(123, false, 3, {1, 2});
  CHECK_TEST(poll == get_poll_dedup_key(123, false, 3, {1, 2}), "same poll");
  CHECK_TEST(poll != get_poll_dedup_key(123, false, 3, {2, 1}), "voter counts");
  CHECK_TEST(poll != get_poll_dedup_key(123, true, 3, {1, 2}), "closed poll");
  CHECK_TEST(poll != get_poll_dedup_key(123, false, 4, {1, 2}), "total voter count");
  CHECK_TEST(poll != get_poll_dedup_key(124, false, 3, {1, 2}), "poll identifier");
  CHECK_TEST(poll != get_poll_dedup_key(123, false, 3, {1, 2, 0}), "option count");
}

void test_successor_methods() {
  // the methods, which read or change the update delivery of the bot or close it, go to the new instance at once
  for (auto method : {"getupdates", "setwebhook", "deletewebhook", "getwebhookinfo", "close", "logout"}) {
    CHECK_TEST(telegram_bot_api::is_successor_method(td::Slice(method)), "%s", method);
  }
  // all other methods go to the old instance until the new one is connected
  for (auto method : {"getme", "sendmessage", "sendvideo", "getfile", "getchat", "answercallbackquery",
                      "sendcustomrequest", "getupdate", "logOut", "getUpdates", ""}) {
    CHECK_TEST(!telegram_bot_api::is_successor_method(td::Slice(method)), "%s", method);
  }
}

void test_hooks() {
  // the production values, which RESTARTS.md documents
  static_assert(telegram_bot_api::RESTART_SUCCESSOR_KEY_TIMEOUT == 10.0 &&
                    telegram_bot_api::RESTART_HOT_QUIET_DELAY == 0.1 &&
                    telegram_bot_api::RESTART_HOT_CUT_TIMEOUT == 2.0 &&
                    telegram_bot_api::RETIRED_INSTANCE_MAX_LIFETIME == 3600.0 &&
                    telegram_bot_api::RESTART_SUCCESSOR_CONNECT_TIMEOUT == 5.0,
                "production values");
  // the variable is read at the first call
  setenv("TELEGRAM_BOT_API_TEST_HOOKS", "successor_key_timeout_seconds=0, cut_timeout_seconds=0.05", 1);
  CHECK_TEST(telegram_bot_api::get_test_hook("successor_key_timeout_seconds", 10) == 0 &&
                 telegram_bot_api::get_test_hook("cut_timeout_seconds", 2) == 0.05 &&
                 telegram_bot_api::get_test_hook("retired_lifetime_seconds", 3600) == 3600 &&
                 telegram_bot_api::get_test_hook("successor_connect_timeout_seconds", 5) == 5,
             "values of hooks and the default value");
}

void test_restart_errors() {
  using telegram_bot_api::create_restart_error;
  using telegram_bot_api::get_restart_fail_reason;
  using telegram_bot_api::RestartFailReason;
  constexpr int REASON_COUNT = static_cast<int>(RestartFailReason::Size);
  for (int i = 0; i < REASON_COUNT; i++) {
    auto reason = static_cast<RestartFailReason>(i);
    auto error = create_restart_error(reason, "message");
    CHECK_TEST(get_restart_fail_reason(error) == reason && error.message() == "message", "reason %d", i);
    // the code isn't altered by td::Status, whose codes are limited
    CHECK_TEST(error.code() == telegram_bot_api::RESTART_ERROR_CODE_BASE + i, "code of reason %d: %d", i, error.code());
  }
  // an error, which create_restart_error didn't create, is never taken for a reason: errno codes of OS errors and of
  // errors, which keep an errno code, for example EIO, which once would have been "cut", and ENOENT "webhook_changed"
  for (int code :
       {0, EPERM, ENOENT, EIO, ENOSPC, 400, 500, 4095, telegram_bot_api::DATABASE_CHANGED_ERROR_CODE,
        telegram_bot_api::RESTART_ERROR_CODE_BASE + REASON_COUNT, -telegram_bot_api::RESTART_ERROR_CODE_BASE}) {
    CHECK_TEST(get_restart_fail_reason(td::Status::Error(code, "error")) == RestartFailReason::Other, "code %d", code);
    if (code > 0 && code < 4096) {
      CHECK_TEST(get_restart_fail_reason(td::Status::PosixError(code, "error")) == RestartFailReason::Other, "errno %d",
                 code);
    }
  }
  CHECK_TEST(get_restart_fail_reason(td::Status::Error("Lost promise")) == RestartFailReason::Other, "lost promise");
  // the codes of a changed database and of restart errors are outside of the range of errno codes and of each other
  static_assert(telegram_bot_api::DATABASE_CHANGED_ERROR_CODE >= 4096 &&
                    telegram_bot_api::RESTART_ERROR_CODE_BASE >= 4096 &&
                    (telegram_bot_api::DATABASE_CHANGED_ERROR_CODE < telegram_bot_api::RESTART_ERROR_CODE_BASE ||
                     telegram_bot_api::DATABASE_CHANGED_ERROR_CODE >=
                         telegram_bot_api::RESTART_ERROR_CODE_BASE + static_cast<int>(RestartFailReason::Size)),
                "error codes");
}

std::string read(const std::string &path) {
  auto r = td::read_file_str(path);
  return r.is_ok() ? r.move_as_ok() : std::string("<missing>");
}

void test_copy(const std::string &work) {
  using telegram_bot_api::copy_database_and_switch;
  auto bot_dir = work + "bot/";
  td::mkpath(bot_dir).ensure();
  auto from = bot_dir + "td.binlog";
  auto pointer = bot_dir + "db";
  std::string data(100000, 'x');
  td::write_file(from, data).ensure();
  auto far = td::Time::now() + 1000;

  // the copy and the pointer
  auto r_size = copy_database_and_switch(from, bot_dir + "1/", bot_dir + "1/td.binlog", pointer, '1', far);
  CHECK_TEST(r_size.is_ok() && r_size.ok() == static_cast<td::int64>(data.size()), "copy: %s",
             r_size.is_ok() ? "ok" : r_size.error().message().c_str());
  CHECK_TEST(read(bot_dir + "1/td.binlog") == data, "copied data");
  CHECK_TEST(read(pointer) == "1", "pointer %s", read(pointer).c_str());
  CHECK_TEST(td::stat(bot_dir + "1/td.binlog.tmp").is_error() && td::stat(pointer + ".tmp").is_error(),
             "temporary files");

  // back to the slot 0
  td::write_file(bot_dir + "1/td.binlog", "second").ensure();
  r_size = copy_database_and_switch(bot_dir + "1/td.binlog", bot_dir, from, pointer, '0', far);
  CHECK_TEST(r_size.is_ok() && r_size.ok() == 6, "copy back");
  CHECK_TEST(read(from) == "second" && read(pointer) == "0", "copy back: %s %s", read(from).c_str(),
             read(pointer).c_str());

  // an expired deadline leaves the pointer unchanged
  r_size = copy_database_and_switch(from, bot_dir + "1/", bot_dir + "1/td.binlog", pointer, '1', td::Time::now() - 1);
  CHECK_TEST(r_size.is_error() && r_size.error().message() == "the cut wasn't finished in time", "deadline: %s",
             r_size.is_ok() ? "ok" : r_size.error().message().c_str());
  CHECK_TEST(read(pointer) == "0", "pointer after the deadline");

  // a pointer, which can't be written
  auto blocked_dir = work + "blocked/";
  td::mkpath(blocked_dir + "db/").ensure();
  td::write_file(blocked_dir + "td.binlog", "data").ensure();
  r_size = copy_database_and_switch(blocked_dir + "td.binlog", blocked_dir + "1/", blocked_dir + "1/td.binlog",
                                    blocked_dir + "db", '1', far);
  CHECK_TEST(r_size.is_error() && td::begins_with(r_size.error().message(), "failed to switch the database: "),
             "pointer error: %s", r_size.is_ok() ? "ok" : r_size.error().message().c_str());

  // a slot, which can't be created
  auto file_dir = work + "file/";
  td::mkpath(file_dir).ensure();
  td::write_file(file_dir + "td.binlog", "data").ensure();
  td::write_file(file_dir + "1", "a file instead of the directory").ensure();
  r_size = copy_database_and_switch(file_dir + "td.binlog", file_dir + "1/", file_dir + "1/td.binlog", file_dir + "db",
                                    '1', far);
  CHECK_TEST(r_size.is_error() && td::begins_with(r_size.error().message(), "failed to copy the database: "),
             "copy error: %s", r_size.is_ok() ? "ok" : r_size.error().message().c_str());
  CHECK_TEST(td::stat(file_dir + "db").is_error(), "pointer after a copy error");
  // an error of the file system has the code 0, so that its errno code, for example 1 of EPERM, can't be taken for a
  // changed database, which is copied again, or for the reason of a restart; its message keeps the description
  CHECK_TEST(r_size.is_error() && r_size.error().code() == 0 &&
                 r_size.error().message().str().find("PosixError") != std::string::npos,
             "code of a copy error: %d %s", r_size.is_ok() ? 0 : r_size.error().code(),
             r_size.is_ok() ? "ok" : r_size.error().message().c_str());

  // a database, which is changed during the copy, is detected
  auto big = std::string(20 << 20, 'y');
  td::write_file(from, big).ensure();
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    auto fd = td::FileFd::open(from, td::FileFd::Write | td::FileFd::Append).move_as_ok();
    while (!stop.load()) {
      fd.write("z").ensure();
    }
  });
  int changed_count = 0;
  for (int i = 0; i < 20 && changed_count == 0; i++) {
    r_size = copy_database_and_switch(from, bot_dir + "1/", bot_dir + "1/td.binlog", pointer, '1', far);
    if (r_size.is_error()) {
      CHECK_TEST(r_size.error().code() == telegram_bot_api::DATABASE_CHANGED_ERROR_CODE &&
                     r_size.error().message() == "failed to copy the database: the database changed during the copy",
                 "%s", r_size.error().message().c_str());
      changed_count++;
    }
  }
  stop = true;
  writer.join();
  CHECK_TEST(changed_count > 0, "changes during the copy weren't detected");
}

// ------------------------------------------------------------------ the detector of missing messages
using Phase = MessageGapDetector::Phase;
using Cause = MessageGapDetector::Cause;

td::int64 missing(const MessageGapDetector &detector, Phase phase, Cause cause) {
  return detector.get_counts().missing[static_cast<int>(phase)][static_cast<int>(cause)];
}

td::int64 recovered(const MessageGapDetector &detector, Phase phase, Cause cause) {
  return detector.get_counts().recovered[static_cast<int>(phase)][static_cast<int>(cause)];
}

td::int64 total_missing(const MessageGapDetector &detector) {
  td::int64 result = 0;
  for (auto &by_phase : detector.get_counts().missing) {
    for (auto count : by_phase) {
      result += count;
    }
  }
  return result;
}

td::int64 total_recovered(const MessageGapDetector &detector) {
  td::int64 result = 0;
  for (auto &by_phase : detector.get_counts().recovered) {
    for (auto count : by_phase) {
      result += count;
    }
  }
  return result;
}

// "<from>-<to>:<phase>:<cause>@<notice time>" of each gap, separated by spaces
std::string gaps_to_string(const td::vector<MessageGapDetector::Gap> &gaps) {
  std::string result;
  for (auto &gap : gaps) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s%lld-%lld:%s:%s@%g", result.empty() ? "" : " ", static_cast<long long>(gap.from),
                  static_cast<long long>(gap.to), MessageGapDetector::get_phase_name(gap.phase).str().c_str(),
                  MessageGapDetector::get_cause_name(gap.cause).str().c_str(), gap.notice_time);
    result += buf;
  }
  return result;
}

// declares the open ranges with a check far in the future and returns them
std::string declare_all(MessageGapDetector &detector, double now) {
  return gaps_to_string(detector.check(now + MessageGapDetector::TIMEOUT).gaps);
}

// checks the ranges, which are declared missing by a check TIMEOUT after now
#define CHECK_GAPS(detector, now, expected)                                                  \
  do {                                                                                       \
    auto gaps_ = declare_all(detector, now);                                                 \
    CHECK_TEST(gaps_ == expected, "gaps \"%s\" instead of \"%s\"", gaps_.c_str(), expected); \
  } while (false)

void test_message_gaps_in_order() {
  static_assert(MessageGapDetector::TIMEOUT == 60.0 && MessageGapDetector::DECLARED_TTL == 3600.0 &&
                    MessageGapDetector::MAX_RANGES == 1024 &&
                    MessageGapDetector::DECLARED_TTL == telegram_bot_api::RETIRED_INSTANCE_MAX_LIFETIME,
                "the values documented in METRICS.md");
  MessageGapDetector detector;
  CHECK_TEST(!detector.need_check(), "a new detector needs a check");
  // the first message only sets the baseline, so the messages before it aren't missing
  for (td::int32 id = 1000; id < 2000; id++) {
    detector.on_message(id, false, 1.0);
  }
  CHECK_TEST(detector.get_range_count() == 0 && !detector.need_check(), "%zu ranges in order",
             detector.get_range_count());
  // older messages, duplicates and identifiers, which aren't positive, are ignored
  for (td::int32 id : {5, 999, 1500, 1999, 0, -7}) {
    detector.on_message(id, false, 2.0);
    detector.on_message(id, true, 2.0);
  }
  CHECK_TEST(detector.get_range_count() == 0, "%zu ranges after old identifiers", detector.get_range_count());
  auto result = detector.check(10000.0);
  CHECK_TEST(result.gaps.empty() && result.early_count == 0 && total_missing(detector) == 0, "missing in order");
  CHECK_TEST(detector.get_switch_time() == 0.0, "switch time without a handover");

  // an identifier, which isn't positive, doesn't set the baseline
  MessageGapDetector invalid;
  invalid.on_message(-7, false, 1.0);
  invalid.on_message(0, true, 1.0);
  invalid.on_message(5, false, 1.0);
  CHECK_TEST(invalid.get_range_count() == 0 && !invalid.need_check(), "%zu ranges after invalid identifiers",
             invalid.get_range_count());
}

void test_message_gaps_out_of_order() {
  // messages in another order within the timeout aren't missing
  MessageGapDetector detector;
  for (td::int32 id : {1, 2, 5, 3, 4, 9, 8, 7, 6, 10}) {
    detector.on_message(id, false, 0.0);
  }
  CHECK_TEST(detector.get_range_count() == 0, "%zu ranges", detector.get_range_count());
  CHECK_TEST(declare_all(detector, 1.0).empty() && total_missing(detector) == 0, "missing out of order");

  // two instances during an overlap: the old one receives the results of its sends, the new one receives incoming
  // messages and the outgoing messages of the old one; each message is received once or twice in any order
  MessageGapDetector two;
  two.on_message(100, false, 0.0);
  two.set_phase(Phase::Overlap, 0.5);
  td::int32 old_outgoing[] = {102, 105, 106, 109};
  td::int32 new_incoming[] = {101, 103, 104, 107, 108, 110};
  two.on_message(new_incoming[0], false, 1.0);
  two.on_message(new_incoming[1], false, 1.0);   // 102 is open
  two.on_message(old_outgoing[0], false, 1.1);   // the old instance: its send succeeded
  two.on_message(new_incoming[2], false, 1.2);   // 104
  two.on_message(old_outgoing[0], false, 1.3);   // 102 again from the new instance as an outgoing message
  two.on_message(new_incoming[3], false, 1.4);   // 107: 105 and 106 are open
  two.on_message(new_incoming[4], false, 1.5);   // 108
  two.on_message(old_outgoing[2], false, 1.6);   // 106
  two.on_message(new_incoming[5], false, 1.7);   // 110: 109 is open
  two.on_message(old_outgoing[1], false, 1.8);   // 105
  two.on_message(old_outgoing[3], false, 50.0);  // 109 just before the timeout
  for (auto id : old_outgoing) {
    two.on_message(id, false, 51.0);  // the new instance receives them again
  }
  CHECK_TEST(two.get_range_count() == 0, "%zu ranges with two instances", two.get_range_count());
  CHECK_TEST(declare_all(two, 100.0).empty() && total_missing(two) == 0, "missing with two instances");
}

void test_message_gaps_declared() {
  MessageGapDetector detector;
  detector.on_message(1, false, 0.0);
  detector.on_message(2, false, 0.0);
  detector.on_message(5, false, 0.0);
  CHECK_TEST(detector.need_check() && detector.get_range_count() == 1, "an open range");
  auto result = detector.check(59.9);
  CHECK_TEST(result.gaps.empty() && total_missing(detector) == 0, "declared before the timeout");
  result = detector.check(60.0);
  CHECK_TEST(gaps_to_string(result.gaps) == "3-4:normal:unseen@0", "%s", gaps_to_string(result.gaps).c_str());
  CHECK_TEST(missing(detector, Phase::Normal, Cause::Unseen) == 2 && total_missing(detector) == 2, "missing count");
  CHECK_TEST(detector.check(61.0).gaps.empty() && total_missing(detector) == 2, "counted twice");
  // the declared range is kept to count recovered messages
  CHECK_TEST(detector.need_check() && detector.get_range_count() == 1, "the declared range");

  // a late message is counted as recovered once; the missing count stays
  detector.on_message(3, false, 70.0);
  CHECK_TEST(recovered(detector, Phase::Normal, Cause::Unseen) == 1, "recovered 3");
  detector.on_message(3, false, 71.0);
  CHECK_TEST(recovered(detector, Phase::Normal, Cause::Unseen) == 1, "recovered 3 twice");
  detector.on_message(4, true, 72.0);  // a drop of a declared message changes nothing
  CHECK_TEST(detector.get_range_count() == 1 && total_recovered(detector) == 1, "a drop of a declared message");
  detector.on_message(4, false, 73.0);
  CHECK_TEST(recovered(detector, Phase::Normal, Cause::Unseen) == 2 && detector.get_range_count() == 0, "recovered 4");
  CHECK_TEST(total_missing(detector) == 2 && total_recovered(detector) == 2 && !detector.need_check(), "final counts");

  // a declared range is forgotten after DECLARED_TTL; a later message is neither recovered nor missing
  MessageGapDetector ttl;
  ttl.on_message(10, false, 0.0);
  ttl.on_message(13, false, 0.0);
  CHECK_TEST(gaps_to_string(ttl.check(60.0).gaps) == "11-12:normal:unseen@0", "declared");
  ttl.check(60.0 + MessageGapDetector::DECLARED_TTL - 1);
  ttl.on_message(11, false, 60.0 + MessageGapDetector::DECLARED_TTL - 1);
  CHECK_TEST(total_recovered(ttl) == 1 && ttl.get_range_count() == 1, "recovered before the end of TTL");
  ttl.check(60.0 + MessageGapDetector::DECLARED_TTL);
  CHECK_TEST(ttl.get_range_count() == 0 && !ttl.need_check(), "%zu ranges after TTL", ttl.get_range_count());
  ttl.on_message(12, false, 60.0 + MessageGapDetector::DECLARED_TTL + 1);
  CHECK_TEST(total_recovered(ttl) == 1 && total_missing(ttl) == 2 && ttl.get_range_count() == 0, "after TTL");

  // messages in the middle of a declared range split it
  MessageGapDetector split;
  split.on_message(1, false, 0.0);
  split.on_message(10, false, 0.0);
  split.check(60.0);
  split.on_message(5, false, 61.0);
  split.on_message(2, false, 61.0);
  split.on_message(9, false, 61.0);
  CHECK_TEST(split.get_range_count() == 2 && recovered(split, Phase::Normal, Cause::Unseen) == 3, "split %zu",
             split.get_range_count());
  for (td::int32 id = 1; id <= 10; id++) {
    split.on_message(id, false, 62.0);
  }
  CHECK_TEST(split.get_range_count() == 0 && total_recovered(split) == 8 && total_missing(split) == 8, "all recovered");
}

void test_message_gaps_phases() {
  {
    // a gap, which opened and closed during a restart
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.on_message(3, false, 2.0);
    CHECK_GAPS(detector, 2.0, "2-2:restart:unseen@2");
    CHECK_TEST(detector.get_switch_time() == 0.0, "switch time of a restart");
  }
  {
    // a gap across the cut of a hot handover is counted in the restart, even if the next message comes in the overlap
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Overlap, 5.0);
    CHECK_TEST(detector.get_switch_time() == 5.0, "switch time %g", detector.get_switch_time());
    detector.set_phase(Phase::Overlap, 6.0);  // the switch time is set only on the transition
    CHECK_TEST(detector.get_switch_time() == 5.0, "switch time %g", detector.get_switch_time());
    detector.on_message(4, false, 7.0);
    // later gaps of the overlap are counted in the overlap, also gaps in TIMEOUT after the old instance was closed,
    // when the new instance may still be catching up, and a gap from that time to a later message
    detector.on_message(6, false, 8.0);
    detector.set_phase(Phase::Normal, 100.0);
    CHECK_TEST(detector.get_phase() == Phase::Overlap && detector.need_check(), "the overlap isn't kept");
    detector.on_message(8, false, 101.0);
    detector.on_message(10, false, 102.0);
    auto gaps = gaps_to_string(detector.check(159.9).gaps);
    CHECK_TEST(gaps == "2-3:restart:unseen@7 5-5:overlap:unseen@8" && detector.get_phase() == Phase::Overlap,
               "%s; the overlap ended early", gaps.c_str());
    CHECK_GAPS(detector, 102.0, "7-7:overlap:unseen@101 9-9:overlap:unseen@102");
    CHECK_TEST(detector.get_phase() == Phase::Normal, "the overlap didn't end");
    detector.on_message(12, false, 163.0);
    detector.on_message(13, false, 164.0);
    detector.on_message(15, false, 165.0);
    CHECK_GAPS(detector, 165.0, "11-11:overlap:unseen@163 14-14:normal:unseen@165");
    CHECK_TEST(missing(detector, Phase::Restart, Cause::Unseen) == 2 &&
                   missing(detector, Phase::Overlap, Cause::Unseen) == 4 &&
                   missing(detector, Phase::Normal, Cause::Unseen) == 1,
               "counts by phase");
  }
  {
    // a usual restart: the catch-up in TIMEOUT after the new instance is created is counted in the restart
    MessageGapDetector detector;
    detector.on_message(10, false, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Normal, 3.0);
    detector.on_message(11, false, 4.0);  // the first message after the restart in order
    detector.on_message(13, false, 4.0);  // a gap after it in the catch-up
    detector.on_message(14, false, 62.9);
    detector.on_message(16, false, 62.9);
    CHECK_GAPS(detector, 4.0, "12-12:restart:unseen@4");  // the check at 64 ends the kept phase
    CHECK_GAPS(detector, 62.9, "15-15:restart:unseen@62.9");
    detector.on_message(17, false, 130.0);
    detector.on_message(19, false, 130.0);
    CHECK_GAPS(detector, 130.0, "18-18:normal:unseen@130");

    MessageGapDetector skipped;
    skipped.on_message(10, false, 0.0);
    skipped.set_phase(Phase::Restart, 1.0);
    skipped.set_phase(Phase::Normal, 3.0);
    skipped.on_message(12, false, 4.0);  // the first message after the restart skips 11
    CHECK_GAPS(skipped, 4.0, "11-11:restart:unseen@4");
  }
  {
    // a gap between messages of the overlap, between messages in TIMEOUT after the old instance was closed, and later
    MessageGapDetector detector;
    detector.set_phase(Phase::Restart, 0.0);
    detector.set_phase(Phase::Overlap, 1.0);
    detector.on_message(20, false, 2.0);
    detector.on_message(22, false, 3.0);
    detector.set_phase(Phase::Normal, 10.0);
    detector.on_message(23, false, 11.0);
    detector.on_message(25, false, 12.0);
    CHECK_GAPS(detector, 12.0, "21-21:overlap:unseen@3 24-24:overlap:unseen@12");
    detector.on_message(26, false, 73.0);
    detector.on_message(28, false, 74.0);
    CHECK_GAPS(detector, 74.0, "27-27:normal:unseen@74");
  }
  {
    // a gap across a cancelled restart and in TIMEOUT after it is counted in the restart; a gap later is normal
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Normal, 2.0);
    detector.on_message(3, false, 3.0);
    detector.on_message(5, false, 4.0);
    CHECK_GAPS(detector, 4.0, "2-2:restart:unseen@3 4-4:restart:unseen@4");
    detector.on_message(6, false, 65.0);
    detector.on_message(8, false, 66.0);
    CHECK_GAPS(detector, 66.0, "7-7:normal:unseen@66");
  }
  {
    // the kept phase: without a restart nothing is kept; a repeated return to normal doesn't extend it; a new restart
    // ends it, and its switch is a new switch
    MessageGapDetector detector;
    detector.set_phase(Phase::Normal, 1.0);
    CHECK_TEST(!detector.need_check() && detector.get_phase() == Phase::Normal, "a phase is kept without a restart");
    detector.set_phase(Phase::Restart, 2.0);
    detector.set_phase(Phase::Overlap, 3.0);
    detector.set_phase(Phase::Normal, 4.0);
    detector.set_phase(Phase::Normal, 50.0);
    CHECK_TEST(detector.need_check() && detector.check(63.9).gaps.empty() && detector.get_phase() == Phase::Overlap,
               "the kept overlap ended before the timeout");
    detector.check(64.0);
    CHECK_TEST(!detector.need_check() && detector.get_phase() == Phase::Normal, "the kept overlap was extended");

    detector.set_phase(Phase::Restart, 70.0);
    detector.set_phase(Phase::Overlap, 71.0);
    detector.set_phase(Phase::Normal, 72.0);
    detector.set_phase(Phase::Restart, 80.0);  // the next restart, while the overlap is kept
    CHECK_TEST(detector.get_phase() == Phase::Restart, "a restart while a phase is kept");
    detector.check(200.0);
    CHECK_TEST(detector.get_phase() == Phase::Restart, "the restart was ended by the end of the kept phase");
    detector.set_phase(Phase::Overlap, 201.0);
    CHECK_TEST(detector.get_phase() == Phase::Overlap && detector.get_switch_time() == 201.0, "the next switch at %g",
               detector.get_switch_time());
  }
}

void test_message_gaps_retired_drops() {
  {
    // a drop of the next message is open until the new instance receives it
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Overlap, 2.0);
    detector.on_message(2, true, 3.0);
    CHECK_TEST(detector.get_range_count() == 1, "an open drop");
    detector.on_message(3, false, 3.5);  // the next message in order isn't missing
    detector.on_message(2, false, 4.0);  // the new instance receives the dropped message
    CHECK_TEST(detector.get_range_count() == 0 && declare_all(detector, 5.0).empty(), "a received drop");
    detector.on_message(4, true, 6.0);  // no instance receives it
    CHECK_GAPS(detector, 6.0, "4-4:overlap:retired_drop@6");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 1 && total_missing(detector) == 1, "count");
    detector.on_message(4, false, 100.0);
    CHECK_TEST(recovered(detector, Phase::Overlap, Cause::RetiredDrop) == 1, "a recovered drop");
  }
  {
    // the replay of the updates after the cut at the commit is in the restart; drops after the switch in the overlap
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.on_message(2, true, 2.0);
    detector.set_phase(Phase::Overlap, 2.1);
    detector.on_message(3, true, 3.0);
    CHECK_GAPS(detector, 3.0, "2-2:restart:retired_drop@2 3-3:overlap:retired_drop@3");
    CHECK_TEST(missing(detector, Phase::Restart, Cause::RetiredDrop) == 1 &&
                   missing(detector, Phase::Overlap, Cause::RetiredDrop) == 1,
               "counts");
  }
  {
    // the first message after the start may be dropped too
    MessageGapDetector detector;
    detector.set_phase(Phase::Overlap, 0.0);
    detector.on_message(50, true, 1.0);
    CHECK_GAPS(detector, 1.0, "50-50:overlap:retired_drop@1");
  }
  {
    // contiguous drops of a getDifference are kept in one range, but not after DROP_MERGE_TIME, after a message of
    // the new instance or across phases
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Overlap, 0.5);
    for (td::int32 id = 2; id <= 6; id++) {
      detector.on_message(id, true, 1.0 + id * 0.01);
    }
    CHECK_TEST(detector.get_range_count() == 1, "%zu ranges of contiguous drops", detector.get_range_count());
    detector.on_message(4, true, 1.1);  // a repeated drop changes nothing
    CHECK_TEST(detector.get_range_count() == 1, "%zu ranges after a repeated drop", detector.get_range_count());
    detector.on_message(7, true, 1.0 + MessageGapDetector::DROP_MERGE_TIME + 0.5);
    CHECK_TEST(detector.get_range_count() == 2, "%zu ranges after the merge time", detector.get_range_count());
    detector.on_message(9, true, 3.0);  // 8 is unseen
    CHECK_TEST(detector.get_range_count() == 4, "%zu ranges after a gap", detector.get_range_count());
    detector.on_message(10, false, 3.0);
    detector.on_message(11, true, 3.0);
    detector.set_phase(Phase::Restart, 3.0);
    detector.on_message(12, true, 3.0);  // only for the test: a drop at the commit of the next restart
    CHECK_GAPS(detector, 3.0,
               "2-6:overlap:retired_drop@1.02 7-7:overlap:retired_drop@2.5 8-8:overlap:unseen@3 "
               "9-9:overlap:retired_drop@3 11-11:overlap:retired_drop@3 12-12:restart:retired_drop@3");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 8, "dropped count");
  }
  {
    // a drop inside an unseen range splits it; the dropped message is missing since the range was opened
    MessageGapDetector detector;
    detector.on_message(10, false, 0.0);
    detector.set_phase(Phase::Restart, 0.5);
    detector.set_phase(Phase::Overlap, 0.6);
    detector.on_message(20, false, 1.0);  // the new instance
    detector.on_message(15, true, 2.0);   // the old instance
    CHECK_TEST(detector.get_range_count() == 3, "%zu ranges after a split", detector.get_range_count());
    detector.on_message(15, true, 2.0);  // a repeated drop changes nothing
    detector.on_message(16, true, 2.1);  // contiguous drops inside the range are merged
    detector.on_message(17, true, 2.2);
    detector.on_message(11, true, 2.3);  // at the beginning of the range
    detector.on_message(19, true, 2.4);  // at its end
    detector.on_message(30, false, 2.5);
    detector.on_message(25, false, 2.5);  // received: a drop of it changes nothing
    detector.on_message(25, true, 2.5);
    CHECK_GAPS(detector, 2.5,
               "11-11:overlap:retired_drop@1 12-14:restart:unseen@1 15-17:overlap:retired_drop@1 "
               "18-18:restart:unseen@1 19-19:overlap:retired_drop@1 21-24:overlap:unseen@2.5 "
               "26-29:overlap:unseen@2.5");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 5 &&
                   missing(detector, Phase::Restart, Cause::Unseen) == 4 &&
                   missing(detector, Phase::Overlap, Cause::Unseen) == 8,
               "split counts");
  }
  {
    // the old instance drops in order a whole range, which the new instance skipped: the drops are merged into one
    // range, which replaces the unseen one
    MessageGapDetector detector;
    detector.on_message(10, false, 0.0);
    detector.set_phase(Phase::Overlap, 0.6);
    detector.on_message(20, false, 1.0);
    for (td::int32 id = 11; id <= 19; id++) {
      detector.on_message(id, true, 1.1);
      CHECK_TEST(detector.get_range_count() == (id == 19 ? 1u : 2u), "%zu ranges after the drop of %d",
                 detector.get_range_count(), id);
    }
    CHECK_GAPS(detector, 1.1, "11-19:overlap:retired_drop@1");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 9 && total_missing(detector) == 9, "count");
  }
  {
    // a drop after a declared range of drops starts a new range, also within DROP_MERGE_TIME of its declaration
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Overlap, 0.5);
    detector.on_message(2, true, 1.0);
    auto gaps = gaps_to_string(detector.check(61.0).gaps);
    CHECK_TEST(gaps == "2-2:overlap:retired_drop@1", "%s", gaps.c_str());
    detector.on_message(3, true, 61.5);
    CHECK_GAPS(detector, 61.5, "3-3:overlap:retired_drop@61.5");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 2, "count");
  }
  {
    // the new instance receives all messages, which the old instance dropped, within the timeout
    MessageGapDetector detector;
    detector.on_message(10, false, 0.0);
    detector.set_phase(Phase::Overlap, 0.0);
    detector.on_message(20, false, 0.0);
    detector.on_message(15, true, 1.0);
    for (td::int32 id = 11; id < 20; id++) {
      detector.on_message(id, id % 2 == 0, 2.0);
      detector.on_message(id, false, 3.0);
    }
    CHECK_TEST(detector.get_range_count() == 0 && declare_all(detector, 1000.0).empty(), "all received");
  }
}

void test_message_gaps_limits() {
  {
    // too many open ranges: the lowest ones are declared missing before the timeout
    MessageGapDetector detector;
    td::int64 range_count = 0;
    for (td::int32 id = 1; id < 6000; id += 2) {
      detector.on_message(id, false, 0.0);
      range_count++;
    }
    range_count--;  // the first message is the baseline
    auto early = range_count - static_cast<td::int64>(MessageGapDetector::MAX_RANGES);
    CHECK_TEST(detector.get_range_count() == MessageGapDetector::MAX_RANGES, "%zu ranges", detector.get_range_count());
    CHECK_TEST(missing(detector, Phase::Normal, Cause::Unseen) == early, "%lld early",
               static_cast<long long>(missing(detector, Phase::Normal, Cause::Unseen)));
    auto result = detector.check(1.0);
    CHECK_TEST(result.early_count == early && result.gaps.empty(), "early count %lld",
               static_cast<long long>(result.early_count));
    CHECK_TEST(detector.check(2.0).early_count == 0, "the early count is reset");
    // the evicted messages aren't recovered; the kept ones are declared after the timeout
    detector.on_message(2, false, 3.0);
    CHECK_TEST(total_recovered(detector) == 0, "an evicted message is recovered");
    result = detector.check(60.0);
    CHECK_TEST(static_cast<td::int64>(result.gaps.size()) == static_cast<td::int64>(MessageGapDetector::MAX_RANGES) &&
                   total_missing(detector) == range_count,
               "%zu gaps", result.gaps.size());
    // declared ranges are evicted without counting them again
    for (td::int32 id = 6001; id < 6101; id += 2) {
      detector.on_message(id, false, 61.0);
    }
    CHECK_TEST(detector.get_range_count() == MessageGapDetector::MAX_RANGES && total_missing(detector) == range_count &&
                   detector.check(62.0).early_count == 0,
               "eviction of declared ranges");
  }
  {
    // splits of ranges are limited too
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.on_message(100000, false, 0.0);
    for (td::int32 id = 3; id < 100000; id += 2) {
      detector.on_message(id, false, 1.0);
    }
    CHECK_TEST(detector.get_range_count() == MessageGapDetector::MAX_RANGES, "%zu ranges after splits",
               detector.get_range_count());
    CHECK_TEST(detector.check(2.0).early_count == total_missing(detector) && total_missing(detector) > 0,
               "early count after splits");
  }
  {
    // splits of an unseen range by drops of the old instance are limited too
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.set_phase(Phase::Overlap, 0.5);
    detector.on_message(100000, false, 0.5);
    std::size_t max_range_count = 0;
    for (td::int32 id = 3; id < 5000; id += 2) {
      detector.on_message(id, true, 1.0);
      max_range_count = std::max(max_range_count, detector.get_range_count());
    }
    CHECK_TEST(max_range_count == MessageGapDetector::MAX_RANGES, "%zu ranges after the splits by drops",
               max_range_count);
    auto early_count = detector.check(2.0).early_count;
    CHECK_TEST(early_count > 0 && early_count == total_missing(detector), "early count %lld after splits by drops",
               static_cast<long long>(early_count));
  }
  {
    // a range isn't limited in length, and identifiers near the maximum don't overflow
    MessageGapDetector detector;
    detector.on_message(1, false, 0.0);
    detector.on_message(1000001, false, 0.0);
    CHECK_TEST(detector.get_range_count() == 1, "one range");
    CHECK_GAPS(detector, 0.0, "2-1000000:normal:unseen@0");
    CHECK_TEST(missing(detector, Phase::Normal, Cause::Unseen) == 999999, "huge count");
    detector.on_message(2147483647, false, 100.0);
    detector.on_message(2147483647, true, 100.0);
    detector.on_message(2147483646, false, 100.0);
    CHECK_GAPS(detector, 100.0, "1000002-2147483645:normal:unseen@100");
    CHECK_TEST(missing(detector, Phase::Normal, Cause::Unseen) == 999999 + (2147483645LL - 1000002 + 1), "max count");

    MessageGapDetector baseline;
    baseline.on_message(2147483647, false, 0.0);
    baseline.on_message(1, false, 0.0);
    CHECK_TEST(baseline.get_range_count() == 0 && !baseline.need_check(), "baseline at the maximum");
  }
}

void test_message_gap_names_and_counts() {
  CHECK_TEST(MessageGapDetector::get_phase_name(Phase::Normal) == "normal" &&
                 MessageGapDetector::get_phase_name(Phase::Overlap) == "overlap" &&
                 MessageGapDetector::get_phase_name(Phase::Restart) == "restart",
             "phase names");
  CHECK_TEST(MessageGapDetector::get_cause_name(Cause::Unseen) == "unseen" &&
                 MessageGapDetector::get_cause_name(Cause::RetiredDrop) == "retired_drop",
             "cause names");
  // the precedence of phases: a gap across phases gets the most specific one
  static_assert(Phase::Normal < Phase::Overlap && Phase::Overlap < Phase::Restart, "precedence of phases");

  MessageGapDetector::Counts a;
  MessageGapDetector::Counts b;
  a.checked = 1;
  b.checked = 2;
  a.missing[0][1] = 2;
  a.recovered[2][0] = 3;
  b.missing[0][1] = 5;
  b.missing[1][0] = 7;
  b.recovered[2][0] = 11;
  a.add(b);
  CHECK_TEST(a.checked == 3 && a.missing[0][1] == 7 && a.missing[1][0] == 7 && a.recovered[2][0] == 14 &&
                 a.missing[2][1] == 0 && b.missing[0][1] == 5,
             "Counts::add");

  // every call is checked, also of old, repeated, dropped or invalid identifiers
  MessageGapDetector checked;
  for (td::int32 id : {10, 11, 12, 11, 14, 13, 0, 5}) {
    checked.on_message(id, id == 14, 1.0);
  }
  CHECK_TEST(checked.get_counts().checked == 8, "%lld checked", static_cast<long long>(checked.get_counts().checked));

  // the description of a gap for the log line: no chat identifiers, the time relative to the last switch
  MessageGapDetector detector;
  MessageGapDetector::Gap gap;
  gap.from = 3;
  gap.to = 4;
  gap.phase = Phase::Overlap;
  gap.cause = Cause::RetiredDrop;
  gap.notice_time = 12.5;
  CHECK_TEST(detector.get_gap_description(gap) ==
                 "2 messages 3-4 of private chats and basic groups: phase overlap, cause retired_drop, no hot handover "
                 "since the start of the bot",
             "%s", detector.get_gap_description(gap).c_str());
  detector.set_phase(Phase::Overlap, 10.25);
  CHECK_TEST(detector.get_gap_description(gap) ==
                 "2 messages 3-4 of private chats and basic groups: phase overlap, cause retired_drop, noticed 2.250 "
                 "seconds after the last switch of a hot handover",
             "%s", detector.get_gap_description(gap).c_str());
  gap.from = gap.to = 7;
  gap.phase = Phase::Restart;
  gap.cause = Cause::Unseen;
  gap.notice_time = 10.0;
  CHECK_TEST(detector.get_gap_description(gap) ==
                 "1 message 7 of private chats and basic groups: phase restart, cause unseen, noticed 0.250 seconds "
                 "before the last switch of a hot handover",
             "%s", detector.get_gap_description(gap).c_str());
}

// the metrics and the log lines of the detector with distinct values: a mixed-up label or value is visible
void test_message_gap_metrics_and_log_lines() {
  using telegram_bot_api::MetricsWriter;
  auto write = [](const MessageGapDetector::Counts &counts, td::Slice labels, bool need_zeros) {
    MetricsWriter writer;
    writer.declare("checked", MetricsWriter::Type::Counter, "C");
    writer.declare("missing", MetricsWriter::Type::Counter, "M");
    writer.declare("recovered", MetricsWriter::Type::Counter, "R");
    MessageGapDetector::write_counts(writer, "checked", "missing", "recovered", labels, counts, need_zeros);
    return writer.finish();
  };
  MessageGapDetector::Counts counts;
  CHECK_TEST(write(counts, "bot=\"7\"", false).empty(), "series of a bot without messages");
  CHECK_TEST(
      write(counts, td::Slice(), true) ==
          "# HELP checked C\n# TYPE checked counter\nchecked 0\n"
          "# HELP missing M\n# TYPE missing counter\n"
          "missing{phase=\"normal\",cause=\"unseen\"} 0\nmissing{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"overlap\",cause=\"unseen\"} 0\nmissing{phase=\"overlap\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"restart\",cause=\"unseen\"} 0\nmissing{phase=\"restart\",cause=\"retired_drop\"} 0\n"
          "# HELP recovered R\n# TYPE recovered counter\n"
          "recovered{phase=\"normal\",cause=\"unseen\"} 0\nrecovered{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"overlap\",cause=\"unseen\"} 0\nrecovered{phase=\"overlap\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"restart\",cause=\"unseen\"} 0\nrecovered{phase=\"restart\",cause=\"retired_drop\"} 0\n",
      "server totals without messages:\n%s", write(counts, td::Slice(), true).c_str());
  counts.checked = 1000;
  counts.missing[static_cast<int>(Phase::Normal)][static_cast<int>(Cause::Unseen)] = 1;
  counts.recovered[static_cast<int>(Phase::Overlap)][static_cast<int>(Cause::Unseen)] = 4;
  counts.missing[static_cast<int>(Phase::Overlap)][static_cast<int>(Cause::RetiredDrop)] = 5;
  counts.missing[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::Unseen)] = 6;
  counts.recovered[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::Unseen)] = 7;
  counts.missing[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::RetiredDrop)] = 8;
  counts.recovered[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::RetiredDrop)] = 9;
  auto bot_page = write(counts, "bot=\"7\"", false);
  CHECK_TEST(bot_page ==
                 "# HELP checked C\n# TYPE checked counter\nchecked{bot=\"7\"} 1000\n"
                 "# HELP missing M\n# TYPE missing counter\n"
                 "missing{bot=\"7\",phase=\"normal\",cause=\"unseen\"} 1\n"
                 "missing{bot=\"7\",phase=\"overlap\",cause=\"retired_drop\"} 5\n"
                 "missing{bot=\"7\",phase=\"restart\",cause=\"unseen\"} 6\n"
                 "missing{bot=\"7\",phase=\"restart\",cause=\"retired_drop\"} 8\n"
                 "# HELP recovered R\n# TYPE recovered counter\n"
                 "recovered{bot=\"7\",phase=\"overlap\",cause=\"unseen\"} 4\n"
                 "recovered{bot=\"7\",phase=\"restart\",cause=\"unseen\"} 7\n"
                 "recovered{bot=\"7\",phase=\"restart\",cause=\"retired_drop\"} 9\n",
             "series of a bot:\n%s", bot_page.c_str());
  auto server_page = write(counts, td::Slice(), true);
  CHECK_TEST(
      server_page ==
          "# HELP checked C\n# TYPE checked counter\nchecked 1000\n"
          "# HELP missing M\n# TYPE missing counter\n"
          "missing{phase=\"normal\",cause=\"unseen\"} 1\nmissing{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"overlap\",cause=\"unseen\"} 0\nmissing{phase=\"overlap\",cause=\"retired_drop\"} 5\n"
          "missing{phase=\"restart\",cause=\"unseen\"} 6\nmissing{phase=\"restart\",cause=\"retired_drop\"} 8\n"
          "# HELP recovered R\n# TYPE recovered counter\n"
          "recovered{phase=\"normal\",cause=\"unseen\"} 0\nrecovered{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"overlap\",cause=\"unseen\"} 4\nrecovered{phase=\"overlap\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"restart\",cause=\"unseen\"} 7\nrecovered{phase=\"restart\",cause=\"retired_drop\"} 9\n",
      "server totals:\n%s", server_page.c_str());

  // the log lines: at most MAX_LOGGED_GAPS ranges, then the sum of the others, then the early count
  MessageGapDetector detector;
  MessageGapDetector::CheckResult result;
  CHECK_TEST(detector.get_log_lines(result, "7").empty(), "log lines without gaps");
  for (td::int64 i = 1; i <= 12; i++) {
    MessageGapDetector::Gap gap;
    gap.from = i * 100;
    gap.to = i * 100 + i - 1;  // i messages
    gap.phase = i % 2 == 0 ? Phase::Overlap : Phase::Restart;
    gap.cause = i % 3 == 0 ? Cause::RetiredDrop : Cause::Unseen;
    gap.notice_time = static_cast<double>(i);
    result.gaps.push_back(gap);
  }
  result.early_count = 5;
  auto lines = detector.get_log_lines(result, "7");
  CHECK_TEST(lines.size() == 12, "%zu log lines", lines.size());
  if (lines.size() == 12) {
    CHECK_TEST(lines[0] ==
                   "Bot 7 is missing 1 message 100 of private chats and basic groups: phase restart, cause unseen, no "
                   "hot handover since the start of the bot",
               "%s", lines[0].c_str());
    CHECK_TEST(lines[9] ==
                   "Bot 7 is missing 10 messages 1000-1009 of private chats and basic groups: phase overlap, cause "
                   "unseen, no hot handover since the start of the bot",
               "%s", lines[9].c_str());
    CHECK_TEST(lines[10] == "Bot 7 is missing 23 more messages in 2 more gaps", "%s", lines[10].c_str());
    CHECK_TEST(lines[11] ==
                   "Bot 7 is missing 5 messages, which were counted before the timeout, because more than 1024 gaps "
                   "were open",
               "%s", lines[11].c_str());
  }
  result.gaps.resize(MessageGapDetector::MAX_LOGGED_GAPS);
  result.early_count = 0;
  lines = detector.get_log_lines(result, "7");
  CHECK_TEST(lines.size() == MessageGapDetector::MAX_LOGGED_GAPS && lines.back().find(" more ") == std::string::npos,
             "%zu log lines of %zu gaps", lines.size(), MessageGapDetector::MAX_LOGGED_GAPS);
  // every line starts with "Bot <id> is missing ", which the tests of the servers look for in the log
  for (auto &line : lines) {
    CHECK_TEST(line.find("Bot 7 is missing ") == 0, "%s", line.c_str());
  }
}

// returns the time of one call in nanoseconds
template <class F>
double measure(const char *name, td::int64 call_count, F &&f) {
  auto start = std::chrono::steady_clock::now();
  f();
  auto ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() /
            static_cast<double>(call_count);
  std::printf("  MessageGapDetector::on_message, %s: %.1f ns per call (%lld calls)\n", name, ns,
              static_cast<long long>(call_count));
  // the bound only catches an accidental quadratic algorithm; the numbers are for the reader
  CHECK_TEST(ns < 1000.0, "%s: %.1f ns per call", name, ns);
  return ns;
}

void test_message_gaps_performance() {
  std::printf("micro-benchmark of the detector of missing messages:\n");
  const td::int32 N = 50000000;
  MessageGapDetector in_order;
  measure("in order", N, [&] {
    for (td::int32 id = 1; id <= N; id++) {
      in_order.on_message(id, false, 1.0);
    }
  });
  MessageGapDetector with_clock;
  const td::int32 M = 10000000;
  measure("in order with td::Time::now()", M, [&] {
    for (td::int32 id = 1; id <= M; id++) {
      with_clock.on_message(id, false, td::Time::now());
    }
  });
  MessageGapDetector swapped;
  measure("pairs in reverse order, each opens and fills a gap", M, [&] {
    for (td::int32 id = 1; id + 1 <= M; id += 2) {
      swapped.on_message(id + 1, false, 1.0);
      swapped.on_message(id, false, 1.0);
    }
  });
  MessageGapDetector duplicates;
  measure("each message from both instances", M, [&] {
    for (td::int32 id = 1; id <= M / 2; id++) {
      duplicates.on_message(id, false, 1.0);
      duplicates.on_message(id, false, 1.0);
    }
  });
  MessageGapDetector lookup;
  for (td::int32 id = 1; id < 2050; id += 2) {
    lookup.on_message(id, false, 1.0);
  }
  measure("a duplicate with 1024 open gaps", M, [&] {
    for (td::int32 i = 0; i < M; i++) {
      lookup.on_message(1025, false, 1.0);
    }
  });
  const td::int32 R = 200;
  measure("1024 gaps filled from the lowest, the worst case", static_cast<td::int64>(R) * 2048, [&] {
    for (td::int32 r = 0; r < R; r++) {
      MessageGapDetector detector;
      for (td::int32 id = 1; id < 2050; id += 2) {
        detector.on_message(id, false, 1.0);
      }
      for (td::int32 id = 2; id < 2050; id += 2) {
        detector.on_message(id, false, 1.0);
      }
    }
  });
  CHECK_TEST(in_order.get_range_count() == 0 && swapped.get_range_count() == 0 && duplicates.get_range_count() == 0 &&
                 lookup.get_range_count() == 1024 && with_clock.get_range_count() == 0,
             "benchmark ranges");
}

// returns the source of the function with the header up to its closing brace at the start of a line
std::string get_function_source(const std::string &source, const std::string &header) {
  auto begin = source.find("\n" + header);
  if (begin == std::string::npos) {
    return std::string();
  }
  auto end = source.find("\n}\n", begin);
  return end == std::string::npos ? std::string() : source.substr(begin, end - begin);
}

// checks that text contains the strings in this order
bool has_in_order(const std::string &text, std::initializer_list<const char *> parts) {
  std::size_t pos = 0;
  for (auto part : parts) {
    pos = text.find(part, pos);
    if (pos == std::string::npos) {
      return false;
    }
    pos++;
  }
  return !text.empty();
}

// the detector gets every server message of the common box from the gate of Client::on_update, and the phase from all
// transitions of ClientManager; these calls can't be checked offline otherwise, because no message reaches a TDLib
// instance without Telegram
void test_message_gap_calls(const char *client_source_path) {
  std::string client_path = client_source_path;
  auto slash = client_path.find_last_of("/\\");
  auto dir = slash == std::string::npos ? std::string() : client_path.substr(0, slash + 1);
  auto client = read(client_path);
  auto manager = read(dir + "ClientManager.cpp");
  auto metrics = read(dir + "ClientManagerMetrics.cpp");
  auto bot_metrics = read(dir + "BotMetrics.cpp");

  auto on_update = get_function_source(client, "void Client::on_update(object_ptr<td_api::Object> result) {");
  CHECK_TEST(
      has_in_order(on_update, {"pending_updates_.push_back", "if (is_update_buffering_", "pending_updates_.push_back",
                               "bool is_dropped = is_retired_ && is_dropped_by_retirement(*result);",
                               "track_message_id(*result, is_dropped);", "if (is_dropped) {",
                               "retired_dropped_update_count_++;", "return;", "switch (result->get_id())"}),
      "Client::on_update doesn't pass every update to track_message_id at the gate of the old instance");
  auto track = get_function_source(client,
                                   "void Client::track_message_id(const td_api::Object &update, bool "
                                   "is_dropped) {");
  // the hook runs only live, so its text is compared exactly: a changed hook must be checked by a live run, whose
  // criterion "the detector of missing messages received the private messages" passes, and then copied here
  static const char TRACK_MESSAGE_ID_SOURCE[] = R"(
void Client::track_message_id(const td_api::Object &update, bool is_dropped) {
  const td_api::message *message;
  switch (update.get_id()) {
    case td_api::updateNewMessage::ID:
      message = static_cast<const td_api::updateNewMessage &>(update).message_.get();
      break;
    case td_api::updateMessageSendSucceeded::ID:
      message = static_cast<const td_api::updateMessageSendSucceeded &>(update).message_.get();
      break;
    default:
      return;
  }
  if (message == nullptr || message->sending_state_ != nullptr) {
    return;
  }
  auto message_id = as_client_message_id_unchecked(message->id_);
  if (message_id <= 0) {
    return;  // not a server message
  }
  auto chat_info = get_chat(message->chat_id_);
  if (chat_info == nullptr ||
      (chat_info->type != ChatInfo::Type::Private && chat_info->type != ChatInfo::Type::Group)) {
    return;  // supergroups and channels have their own message boxes; secret chats have no server messages
  }
  metrics_->on_common_box_message(message_id, is_dropped, td::Time::now());)";
  CHECK_TEST(track == TRACK_MESSAGE_ID_SOURCE, "Client::track_message_id: %s",
             track.empty() ? "not found" : "changed; check it by a live run and copy it into handover_test.cpp");

  CHECK_TEST(
      has_in_order(get_function_source(manager, "void ClientManager::start_restart("),
                   {"restart_state_ = ClientInfo::RestartState::Preparing;", "update_message_phase(client_info);",
                    "send_closure(client_info->client_, &Client::prepare_restart"}),
      "the phase isn't set at the start of a restart");
  CHECK_TEST(has_in_order(get_function_source(manager, "void ClientManager::cancel_restart("),
                          {"restart_state_ = ClientInfo::RestartState::None;", "update_message_phase(client_info);"}),
             "the phase isn't set at the cancel of a restart");
  CHECK_TEST(has_in_order(get_function_source(manager, "void ClientManager::finish_restart("),
                          {"restart_state_ = ClientInfo::RestartState::None;", "update_message_phase(client_info);",
                           "create_client_actor(id);"}),
             "the phase isn't set at the end of a restart");
  CHECK_TEST(has_in_order(get_function_source(manager, "void ClientManager::on_restart_closing("),
                          {"client_info->old_client_ = std::move(client_info->client_);", "finish_restart(id);"}),
             "the old instance isn't in old_client_ before finish_restart");
  CHECK_TEST(
      has_in_order(get_function_source(manager, "void ClientManager::hangup_shared() {"),
                   {"info->old_client_.release();", "update_message_phase(info);",
                    "info->metrics_->add_message_gap_counts(removed_bot_message_gaps_);", "clients_.erase(id);"}),
      "the phase isn't set when the old instance is closed, or counts of a removed bot are lost");
  auto phase = get_function_source(manager, "void ClientManager::update_message_phase(ClientInfo *client_info) {");
  CHECK_TEST(has_in_order(phase, {"restart_state_ != ClientInfo::RestartState::None", "Phase::Restart",
                                  "!client_info->old_client_.empty()", "Phase::Overlap", "set_message_phase(phase,"}),
             "ClientManager::update_message_phase: %s", phase.empty() ? "not found" : "changed");
  CHECK_TEST(has_in_order(get_function_source(manager, "void ClientManager::run_periodic_tasks() {"),
                          {"for (auto id : clients_.ids()) {", "need_message_gap_check()", "check_message_gaps(now,",
                           "% TDLIB_STATISTICS_PERIOD != 0"}),
             "missing messages aren't checked every second");
  CHECK_TEST(
      has_in_order(metrics, {"auto message_gaps = removed_bot_message_gaps_;", "add_message_gap_counts(message_gaps);",
                             "MessageGapDetector::write_counts(writer, \"tgbotapi_checked_messages_total\", "
                             "\"tgbotapi_missing_messages_total\",",
                             "\"tgbotapi_recovered_messages_total\", td::Slice(), message_gaps, true);"}),
      "the server totals of missing messages don't include removed bots or zeros");
  CHECK_TEST(
      has_in_order(get_function_source(bot_metrics,
                                       "void BotMetrics::write_metrics(MetricsWriter &writer, td::Slice "
                                       "bot_label, double cpu_sampling_period) const {"),
                   {"MessageGapDetector::write_counts(writer, \"tgbotapi_bot_checked_messages_total\", "
                    "\"tgbotapi_bot_missing_messages_total\",",
                    "\"tgbotapi_bot_recovered_messages_total\", bot_label, message_gaps_.get_counts(),", "false);"}),
      "the series of a bot of missing messages aren't written");
  CHECK_TEST(has_in_order(get_function_source(bot_metrics,
                                              "void BotMetrics::check_message_gaps(double now, td::Slice bot_label) {"),
                          {"auto result = message_gaps_.check(now);", "message_gaps_.get_log_lines(result, bot_label)",
                           "LOG(WARNING) << line;"}),
             "missing messages aren't logged");
  // every transition of restart_state_ to None or Preparing is followed by the phase
  std::size_t transition_count = 0;
  for (auto pos = manager.find("restart_state_ = ClientInfo::RestartState::"); pos != std::string::npos;
       pos = manager.find("restart_state_ = ClientInfo::RestartState::", pos + 1)) {
    auto line_end = manager.find('\n', pos);
    auto line = manager.substr(pos, line_end - pos);
    if (line.find("::None;") != std::string::npos || line.find("::Preparing;") != std::string::npos) {
      transition_count++;
      auto next_line_end = manager.find('\n', line_end + 1);
      auto next_line = manager.substr(line_end + 1, next_line_end - line_end - 1);
      CHECK_TEST(next_line.find("update_message_phase(") != std::string::npos, "the phase isn't updated after '%s'",
                 line.c_str());
    }
  }
  CHECK_TEST(transition_count == 3, "%zu transitions to None or Preparing", transition_count);
}

}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::printf("Usage: %s <path to telegram-bot-api/Client.cpp>\n", argv[0]);
    return 2;
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  test_retired_update_actions(argv[1]);
  test_dedup();
  test_successor_methods();
  test_hooks();
  test_restart_errors();
  test_message_gaps_in_order();
  test_message_gaps_out_of_order();
  test_message_gaps_declared();
  test_message_gaps_phases();
  test_message_gaps_retired_drops();
  test_message_gaps_limits();
  test_message_gap_names_and_counts();
  test_message_gap_metrics_and_log_lines();
  test_message_gap_calls(argv[1]);
  test_message_gaps_performance();

  auto r_work = td::mkdtemp(td::get_temporary_dir(), "handover-test");
  if (r_work.is_error()) {
    CHECK_TEST(false, "can't create a temporary directory");
  } else {
    auto work = r_work.move_as_ok();
    if (work.back() != TD_DIR_SLASH) {
      work += TD_DIR_SLASH;
    }
    test_copy(work);
    td::rmrf(work).ignore();
  }
  std::printf(failures == 0 ? "ALL CHECKS PASSED\n" : "%d CHECKS FAILED\n", failures);
  return failures == 0 ? 0 : 1;
}

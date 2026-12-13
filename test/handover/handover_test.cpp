//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Unit tests of the parts of hot handovers in telegram-bot-api/Handover.cpp: the action of the old instance for each
// TDLib update after the switch, the deduplication of updates delivered by both instances, the methods, which are sent
// to the new instance right after the switch, the parsing of test hooks, the copy of the database with the switch of
// the slot pointer, and the codes of the errors of restarts (telegram-bot-api/BotMetrics.h), which carry the failure
// reason and must never be confused with errno codes or with the code of a changed database.
//
// Usage: handover-test <path to telegram-bot-api/Client.cpp>
// The source of Client::on_update is read to check that every TDLib update handled by it is classified here.
//
#include "telegram-bot-api/BotMetrics.h"
#include "telegram-bot-api/Handover.h"

#include "td/telegram/td_api.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/misc.h"
#include "td/utils/port/FileFd.h"
#include "td/utils/port/path.h"
#include "td/utils/port/Stat.h"
#include "td/utils/Slice.h"
#include "td/utils/Time.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

using telegram_bot_api::HandoverDedup;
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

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

// every update handled by Client::on_update with its origin (design of hot handovers, section 6.2)
const std::vector<UpdateAction> HANDLED_UPDATES = {
    // messages of all message boxes, the common box of private chats and basic groups included: Telegram delivers each
    // update through one randomly chosen session, so only the old instance may receive a message; deduplicated
    HANDLE(updateNewMessage), HANDLE(updateMessageEdited),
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
    // the name of a dropped update for the log line of the close of the old instance
    auto name = telegram_bot_api::get_retired_dropped_update_name(update.id);
    CHECK_TEST(name == (update.action == RetiredUpdateAction::Drop ? td::Slice(update.name) : td::Slice()),
               "%s: dropped update name \"%s\"", update.name, name.str().c_str());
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
    CHECK_TEST(telegram_bot_api::get_retired_dropped_update_name(id).empty(), "update %d", id);
  }
}

// the counts of dropped updates by type in the log line of the close of the old instance
void test_retired_drop_description() {
  using telegram_bot_api::get_retired_drop_description;
  td::FlatHashMap<td::int32, td::int64> counts;
  CHECK_TEST(get_retired_drop_description(counts) == "0 updates dropped", "%s",
             get_retired_drop_description(counts).c_str());
  counts[td_api::updatePollAnswer::ID] = 7;
  CHECK_TEST(get_retired_drop_description(counts) == "7 updates dropped (updatePollAnswer 7)", "%s",
             get_retired_drop_description(counts).c_str());
  // in the order of the names, whatever the order of the identifiers or the counts
  counts[td_api::updateChatMember::ID] = 5;
  counts[td_api::updateUserSubscription::ID] = 1;
  counts[td_api::updateBusinessConnection::ID] = 300;
  auto description = get_retired_drop_description(counts);
  CHECK_TEST(description ==
                 "313 updates dropped (updateBusinessConnection 300, updateChatMember 5, updatePollAnswer 7, "
                 "updateUserSubscription 1)",
             "%s", description.c_str());
  // an update, which isn't dropped, can't be counted, but has a name
  td::FlatHashMap<td::int32, td::int64> other;
  other[td_api::updateNewMessage::ID] = 2;
  CHECK_TEST(get_retired_drop_description(other) == "2 updates dropped (unknown 2)", "%s",
             get_retired_drop_description(other).c_str());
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
  dedup.on_old_instance_closed(a, 4.5);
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

  // HandoverDedup starts, when a hot handover is prepared, before anything is handed over (report RC2, I5): an update,
  // which the old instance delivers in Preparing or Pausing, is skipped once by the next instance, whatever brings its
  // copy there: the push of a continued session, a copy of the relay, its own getDifference
  HandoverDedup prepared;
  auto preparing = prepared.add_instance();
  auto key_p = get_message_dedup_key(-1001234567890, 20 << 20, 1700000010, td_api::messageText::ID);
  auto key_q = get_message_dedup_key(-1001234567890, 21 << 20, 0, td_api::messageText::ID);
  prepared.start();
  CHECK_TEST(!prepared.is_duplicate(preparing, key_p, 1.0) && !prepared.is_duplicate(preparing, key_q, 1.5),
             "deliveries by the old instance in Preparing");
  auto successor = prepared.add_instance();  // created at the commit
  CHECK_TEST(prepared.is_duplicate(successor, key_p, 2.0) && prepared.is_duplicate(successor, key_q, 2.0),
             "the next instance skips the copies of updates, which the old one delivered before the commit");

  // a cancelled hot handover: the updates, which the instance delivered since start(), are forgotten, and nothing new is
  // remembered; the entries of an older instance, whose copies the instance still skips once, stay
  HandoverDedup cancelled;
  auto older = cancelled.add_instance();
  auto current = cancelled.add_instance();
  auto key_older = get_message_dedup_key(-1001234567890, 30 << 20, 0, td_api::messageText::ID);
  auto key_current = get_message_dedup_key(-1001234567890, 31 << 20, 0, td_api::messageText::ID);
  auto key_later = get_message_dedup_key(-1001234567890, 32 << 20, 0, td_api::messageText::ID);
  cancelled.start();
  CHECK_TEST(!cancelled.is_duplicate(older, key_older, 1.0), "a delivery by the older instance");
  cancelled.on_old_instance_closed(older, 2.0);
  cancelled.start();  // the current instance prepares the next handover
  CHECK_TEST(!cancelled.is_duplicate(current, key_current, 3.0) && cancelled.size() == 2,
             "%zu entries before the cancel", cancelled.size());
  cancelled.cancel(current);
  CHECK_TEST(cancelled.size() == 1 && cancelled.is_active(), "%zu entries after the cancel", cancelled.size());
  CHECK_TEST(!cancelled.is_duplicate(current, key_later, 4.0) && cancelled.size() == 1,
             "nothing is remembered after the cancel");
  CHECK_TEST(cancelled.is_duplicate(current, key_older, 5.0) && cancelled.size() == 0,
             "the entry of the older instance stays after the cancel");
  auto retry = cancelled.add_instance();
  cancelled.start();  // the handover is prepared again later
  CHECK_TEST(!cancelled.is_duplicate(retry, key_current, 6.0) && !cancelled.is_duplicate(current, key_later, 6.0) &&
                 cancelled.is_duplicate(retry, key_later, 7.0),
             "the entries of the cancelled handover are forgotten, the next start remembers again");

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

  // messages of private chats and basic groups are deduplicated like messages of supergroups and channels, because the
  // old instance handles them after the switch: each one is delivered once, whichever instance handles it first, also
  // after the old instance is closed
  HandoverDedup common;
  auto old_instance = common.add_instance();
  auto new_instance = common.add_instance();
  common.start();
  const td::int64 user_id = 123456789;    // a private chat
  const td::int64 group_id = -123456789;  // a basic group
  auto private_message = get_message_dedup_key(user_id, 10 << 20, 0, td_api::messageText::ID);
  auto private_edit = get_message_dedup_key(user_id, 10 << 20, 1700000005, td_api::messageText::ID);
  auto group_message = get_message_dedup_key(group_id, 10 << 20, 0, td_api::messagePhoto::ID);
  auto supergroup_message = get_message_dedup_key(-1001234567890, 10 << 20, 0, td_api::messageText::ID);
  CHECK_TEST(private_message != private_edit && private_message != group_message &&
                 private_message != supergroup_message && group_message != supergroup_message,
             "keys of the same message identifier in other chats or of an edit");
  // the old instance first
  CHECK_TEST(!common.is_duplicate(old_instance, private_message, 1.0), "a private message from the old instance");
  CHECK_TEST(common.is_duplicate(new_instance, private_message, 1.5), "a private message again from the new instance");
  // the new instance first
  CHECK_TEST(!common.is_duplicate(new_instance, group_message, 2.0), "a group message from the new instance");
  CHECK_TEST(common.is_duplicate(old_instance, group_message, 2.1), "a group message again from the old instance");
  // the edit of the message and the same identifier in a supergroup are other updates
  CHECK_TEST(!common.is_duplicate(new_instance, private_edit, 2.2), "an edit from the new instance");
  CHECK_TEST(!common.is_duplicate(old_instance, supergroup_message, 2.3), "a supergroup message from the old instance");
  CHECK_TEST(common.is_duplicate(old_instance, private_edit, 2.4), "an edit again from the old instance");
  CHECK_TEST(common.is_duplicate(new_instance, supergroup_message, 2.5), "a supergroup message again");
  CHECK_TEST(common.size() == 0 && common.get_skipped_count() == 4, "%zu entries, %d skipped", common.size(),
             static_cast<int>(common.get_skipped_count()));
  // a message, which only one instance received, is delivered once by it
  auto only_old = get_message_dedup_key(user_id, 11 << 20, 0, td_api::messageText::ID);
  auto only_new = get_message_dedup_key(user_id, 12 << 20, 0, td_api::messageText::ID);
  auto late_new = get_message_dedup_key(group_id, 13 << 20, 0, td_api::messageText::ID);
  auto tail = get_message_dedup_key(group_id, 14 << 20, 0, td_api::messageText::ID);
  CHECK_TEST(!common.is_duplicate(old_instance, only_old, 3.0), "a message only from the old instance");
  CHECK_TEST(!common.is_duplicate(new_instance, only_new, 3.0), "a message only from the new instance");
  CHECK_TEST(!common.is_duplicate(new_instance, late_new, 3.0), "a message from the new instance");
  CHECK_TEST(!common.is_duplicate(old_instance, tail, 3.0), "a message, which the new instance receives later");
  // after the old instance is closed: a message, which it delivered, is skipped once by the new instance; a message,
  // which the new instance delivered, isn't remembered, so its repeat in the new instance is delivered again, as without
  // a hot handover
  common.on_old_instance_closed(old_instance, 3.5);
  CHECK_TEST(common.size() == 2 && common.is_active(), "%zu entries after the close", common.size());
  CHECK_TEST(common.is_duplicate(new_instance, tail, 4.0), "the tail of the old instance");
  CHECK_TEST(!common.is_duplicate(new_instance, tail, 4.0), "the tail is skipped only once");
  CHECK_TEST(!common.is_duplicate(new_instance, late_new, 4.0) && !common.is_duplicate(new_instance, only_new, 4.0),
             "messages of the new instance after the close");
  // a message, which the new instance never receives, keeps the deduplication active until ENTRY_TTL
  CHECK_TEST(common.size() == 1 && common.is_active(), "%zu entries after the tail", common.size());
  auto after = get_message_dedup_key(user_id, 15 << 20, 0, td_api::messageText::ID);
  CHECK_TEST(!common.is_duplicate(new_instance, after, 5.0) && common.size() == 1, "a new message after the overlap");
  CHECK_TEST(!common.is_duplicate(new_instance, after, 4.0 + HandoverDedup::ENTRY_TTL) && common.size() == 0 &&
                 !common.is_active(),
             "the entry of a message, which the new instance never received, didn't expire");
  CHECK_TEST(common.get_skipped_count() == 5, "%d skipped", static_cast<int>(common.get_skipped_count()));
  // the known limit: two edits of a message in the same second with the same content type have the same key, so the
  // second one is skipped, if the other instance delivered the first one during the overlap
  CHECK_TEST(get_message_dedup_key(user_id, 10 << 20, 1700000005, td_api::messageText::ID) == private_edit,
             "two edits in the same second");
  // the copies match only if both instances received the message in the same state (RESTARTS.md, Limits; the design,
  // section 6.8, case 9): getDifference returns a message as it is now
  HandoverDedup edited;
  auto first = edited.add_instance();
  auto second = edited.add_instance();
  edited.start();
  // a message, which one instance received before an edit and the other one after it, is delivered twice as a new
  // message, and the edit isn't delivered
  auto before_edit = get_message_dedup_key(user_id, 20 << 20, 0, td_api::messageText::ID);
  auto after_edit = get_message_dedup_key(user_id, 20 << 20, 1700000010, td_api::messageText::ID);
  CHECK_TEST(!edited.is_duplicate(first, before_edit, 1.0), "a new message before the edit");
  CHECK_TEST(!edited.is_duplicate(second, after_edit, 1.1), "the same new message after the edit is delivered again");
  CHECK_TEST(edited.is_duplicate(first, after_edit, 1.2), "the edit is skipped as a copy of the new message");
  // two edits in the same second: the second one is delivered twice, if one instance handles both first
  auto same_second = get_message_dedup_key(user_id, 21 << 20, 1700000011, td_api::messageText::ID);
  CHECK_TEST(!edited.is_duplicate(first, same_second, 2.0), "the first edit");
  CHECK_TEST(!edited.is_duplicate(first, same_second, 2.1), "the second edit in the same instance");
  CHECK_TEST(edited.is_duplicate(second, same_second, 2.2), "the first edit from the other instance");
  CHECK_TEST(!edited.is_duplicate(second, same_second, 2.3), "the second edit is delivered again");
  // or not at all, if the other instance handles it first, and the first instance never receives it
  auto lost_second = get_message_dedup_key(user_id, 22 << 20, 1700000012, td_api::messageText::ID);
  CHECK_TEST(!edited.is_duplicate(first, lost_second, 3.0), "the first edit");
  CHECK_TEST(edited.is_duplicate(second, lost_second, 3.1), "the second edit from the other instance is skipped");
  CHECK_TEST(edited.get_skipped_count() == 3, "%d skipped", static_cast<int>(edited.get_skipped_count()));

  // the keys of updates without an identifier and of poll states, which the closed old instance leaves, expire
  // CLOSED_CONTENT_KEY_TTL after its close: a later identical update is a new one; keys of messages are kept for a day
  static_assert(HandoverDedup::CLOSED_CONTENT_KEY_TTL == 60.0, "the value documented in RESTARTS.md");
  HandoverDedup content;
  auto old_content = content.add_instance();
  auto new_content = content.add_instance();
  content.start();
  const std::string chosen = "i123456789:result:inline:query";  // as Client::add_new_chosen_inline_result builds it
  const std::string draft = "d123456789:0:5";
  const std::string event = "e{\"a\":1}";
  auto poll_state = get_poll_dedup_key(77, false, 1, {1, 0});
  auto old_message = get_message_dedup_key(user_id, 30 << 20, 0, td_api::messageText::ID);
  for (const auto *k : std::vector<const std::string *>{&chosen, &draft, &event, &poll_state, &old_message}) {
    CHECK_TEST(!content.is_duplicate(old_content, *k, 1.0), "delivered by the old instance: %s", k->c_str());
  }
  content.on_old_instance_closed(old_content, 10.0);
  CHECK_TEST(content.size() == 5 && content.is_active(), "%zu entries after the close", content.size());
  // a copy, which the new instance receives in a continued session within the minute, is skipped
  CHECK_TEST(content.is_duplicate(new_content, chosen, 10.0 + HandoverDedup::CLOSED_CONTENT_KEY_TTL - 1),
             "a copy of the chosen inline result within CLOSED_CONTENT_KEY_TTL");
  // later an identical update is a new one: a user chose the same result again, a draft identifier was reused, the
  // same custom event came, a retracted vote made the state of the poll come back
  for (const auto *k : std::vector<const std::string *>{&draft, &event, &poll_state}) {
    CHECK_TEST(!content.is_duplicate(new_content, *k, 10.0 + HandoverDedup::CLOSED_CONTENT_KEY_TTL + 1),
               "an identical update after CLOSED_CONTENT_KEY_TTL: %s", k->c_str());
  }
  CHECK_TEST(content.size() == 1, "%zu entries: the expired entries must be erased", content.size());
  CHECK_TEST(content.is_duplicate(new_content, old_message, 3600.0), "a message is skipped for a day");
  CHECK_TEST(content.size() == 0 && !content.is_active() && content.get_skipped_count() == 2, "%zu entries, %d skipped",
             content.size(), static_cast<int>(content.get_skipped_count()));
  // a key of an instance, which was closed earlier, keeps its earlier expiry
  HandoverDedup early;
  auto first_old = early.add_instance();
  early.add_instance();
  early.start();
  CHECK_TEST(!early.is_duplicate(first_old, chosen, 1.0), "delivered");
  early.on_old_instance_closed(first_old, HandoverDedup::ENTRY_TTL - 30.0);
  CHECK_TEST(!early.is_duplicate(first_old + 1, chosen, HandoverDedup::ENTRY_TTL + 2.0),
             "a day after the delivery, also if the close was later");
  // a copy, which isn't remembered (can_remember false), is checked against the other instance, but never makes it
  // skip its own copy
  HandoverDedup not_remembered;
  auto x = not_remembered.add_instance();
  auto y = not_remembered.add_instance();
  not_remembered.start();
  CHECK_TEST(!not_remembered.is_duplicate(x, key, 1.0, false) && not_remembered.size() == 0, "not remembered");
  CHECK_TEST(!not_remembered.is_duplicate(y, key, 1.1), "the other instance delivers its copy");
  CHECK_TEST(not_remembered.is_duplicate(x, key, 1.2, false) && not_remembered.size() == 0,
             "the copy of the other instance is found and erased");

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
using Source = MessageGapDetector::Source;
using Outcome = MessageGapDetector::RepeatOutcome;
// the usual source and the source of a drop of the old instance, which isn't expected since the old instance handles
// messages, but is still supported
const Source INCOMING = Source::NewIncoming;
const Source DROPPED = Source::Dropped;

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

td::int64 total_checked(const MessageGapDetector &detector) {
  td::int64 result = 0;
  for (auto count : detector.get_counts().checked) {
    result += count;
  }
  return result;
}

td::int64 repeated(const MessageGapDetector &detector, Phase phase) {
  return detector.get_counts().repeated[static_cast<int>(phase)];
}

td::int64 total_repeated(const MessageGapDetector &detector) {
  td::int64 result = 0;
  for (auto count : detector.get_counts().repeated) {
    result += count;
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
    detector.on_message(id, INCOMING, 1.0);
  }
  CHECK_TEST(detector.get_range_count() == 0 && !detector.need_check(), "%zu ranges in order",
             detector.get_range_count());
  // older messages, duplicates and identifiers, which aren't positive, are ignored
  for (td::int32 id : {5, 999, 1500, 1999, 0, -7}) {
    detector.on_message(id, INCOMING, 2.0);
    detector.on_message(id, DROPPED, 2.0);
  }
  CHECK_TEST(detector.get_range_count() == 0, "%zu ranges after old identifiers", detector.get_range_count());
  // only the identifiers from the first one to the highest one are repeated, from both sources
  CHECK_TEST(repeated(detector, Phase::Normal) == 4 && total_repeated(detector) == 4, "%lld repeated",
             static_cast<long long>(total_repeated(detector)));
  auto result = detector.check(10000.0);
  CHECK_TEST(result.gaps.empty() && result.early_count == 0 && total_missing(detector) == 0, "missing in order");
  CHECK_TEST(detector.get_switch_time() == 0.0, "switch time without a handover");

  // an identifier, which isn't positive, doesn't set the baseline
  MessageGapDetector invalid;
  invalid.on_message(-7, INCOMING, 1.0);
  invalid.on_message(0, DROPPED, 1.0);
  invalid.on_message(5, INCOMING, 1.0);
  CHECK_TEST(invalid.get_range_count() == 0 && !invalid.need_check(), "%zu ranges after invalid identifiers",
             invalid.get_range_count());
}

// report 5.1 and 5.2: a range of missing identifiers, which can be own messages of the bot, which TDLib didn't confirm
// (yet), gets the cause outgoing_unconfirmed instead of unseen, but only if the bot had at least as many unconfirmed
// sends between the arrivals around the range
void test_message_gaps_outgoing_unconfirmed() {
  MessageGapDetector d;
  d.on_message(100, INCOMING, 0.0);
  // the bot sends a message; an incoming message arrives with the identifier after the one, which the send took
  d.on_outgoing_message(true);
  CHECK_TEST(d.get_unconfirmed_outgoing_count() == 1, "one unconfirmed send");
  d.on_message(102, INCOMING, 1.0);
  CHECK_GAPS(d, 1.0, "101-101:normal:outgoing_unconfirmed@1");
  // the send is confirmed 197 seconds later, as in 5.2: the message is recovered under the cause outgoing_unconfirmed
  auto late = d.on_message(101, Source::SendSucceeded, 198.0);
  CHECK_TEST(late.is_recovered && late.range_cause == Cause::OutgoingUnconfirmed &&
                 d.get_counts().recovered[static_cast<int>(Phase::Normal)][static_cast<int>(Cause::OutgoingUnconfirmed)] ==
                     1 &&
                 d.get_unconfirmed_outgoing_count() == 0,
             "the late confirmation is a recovered outgoing_unconfirmed message");
  // without a send a missing message is unseen
  d.on_message(103, INCOMING, 200.0);
  d.on_message(105, INCOMING, 201.0);
  CHECK_GAPS(d, 201.0, "104-104:normal:unseen@201");
  // a range larger than the unconfirmed sends is unseen: a real loss isn't hidden by a send
  d.on_outgoing_message(true);
  d.on_message(108, INCOMING, 202.0);
  CHECK_GAPS(d, 202.0, "106-107:normal:unseen@202");
  // a send, which was confirmed before the next arrival, ends before its identifier is checked: the next gap is unseen
  d.on_message(109, Source::SendSucceeded, 203.0);
  CHECK_TEST(d.get_unconfirmed_outgoing_count() == 0, "the confirmation ends the send");
  d.on_message(111, INCOMING, 204.0);
  CHECK_GAPS(d, 204.0, "110-110:normal:unseen@204");
  // a send, which failed, may have taken an identifier, which never comes (5.1, H-e1): outgoing_unconfirmed
  d.on_outgoing_message(true);
  d.on_outgoing_message(false);
  CHECK_TEST(d.get_unconfirmed_outgoing_count() == 0, "the failure ends the send");
  d.on_message(113, INCOMING, 205.0);
  CHECK_GAPS(d, 205.0, "112-112:normal:outgoing_unconfirmed@205");
  // but only until the next arrival: a later gap is unseen
  d.on_message(114, INCOMING, 206.0);
  d.on_message(116, INCOMING, 207.0);
  CHECK_GAPS(d, 207.0, "115-115:normal:unseen@207");
  // a message, which the old instance of a hot handover drops, in a range of unconfirmed sends is a retired drop
  d.set_phase(Phase::Overlap, 208.0);
  d.on_outgoing_message(true);
  d.on_outgoing_message(true);
  d.on_message(119, INCOMING, 209.0);
  d.on_message(117, DROPPED, 209.5);
  CHECK_GAPS(d, 209.5, "117-117:overlap:retired_drop@209 118-118:overlap:outgoing_unconfirmed@209");
  // a send is never counted below zero
  MessageGapDetector e;
  e.on_outgoing_message(false);
  e.on_message(5, Source::SendSucceeded, 0.0);
  CHECK_TEST(e.get_unconfirmed_outgoing_count() == 0, "no negative count");
  auto names = std::string(MessageGapDetector::get_cause_name(Cause::OutgoingUnconfirmed).str());
  CHECK_TEST(names == "outgoing_unconfirmed", "the name of the cause: %s", names.c_str());
}

void test_message_gaps_out_of_order() {
  // messages in another order within the timeout aren't missing
  MessageGapDetector detector;
  for (td::int32 id : {1, 2, 5, 3, 4, 9, 8, 7, 6, 10}) {
    detector.on_message(id, INCOMING, 0.0);
  }
  CHECK_TEST(detector.get_range_count() == 0, "%zu ranges", detector.get_range_count());
  CHECK_TEST(declare_all(detector, 1.0).empty() && total_missing(detector) == 0, "missing out of order");

  // two instances during an overlap: the old one receives the results of its sends, the new one receives incoming
  // messages and the outgoing messages of the old one; each message is received once or twice in any order
  MessageGapDetector two;
  two.on_message(100, INCOMING, 0.0);
  two.set_phase(Phase::Overlap, 0.5);
  td::int32 old_outgoing[] = {102, 105, 106, 109};
  td::int32 new_incoming[] = {101, 103, 104, 107, 108, 110};
  two.on_message(new_incoming[0], INCOMING, 1.0);
  two.on_message(new_incoming[1], INCOMING, 1.0);               // 102 is open
  two.on_message(old_outgoing[0], Source::SendSucceeded, 1.1);  // the old instance: its send succeeded
  two.on_message(new_incoming[2], INCOMING, 1.2);               // 104
  two.on_message(old_outgoing[0], Source::NewOutgoing, 1.3);  // 102 again from the new instance as an outgoing message
  two.on_message(new_incoming[3], INCOMING, 1.4);             // 107: 105 and 106 are open
  two.on_message(new_incoming[4], INCOMING, 1.5);             // 108
  two.on_message(old_outgoing[2], Source::SendSucceeded, 1.6);   // 106
  two.on_message(new_incoming[5], INCOMING, 1.7);                // 110: 109 is open
  two.on_message(old_outgoing[1], Source::SendSucceeded, 1.8);   // 105
  two.on_message(old_outgoing[3], Source::SendSucceeded, 50.0);  // 109 just before the timeout
  for (auto id : old_outgoing) {
    two.on_message(id, Source::NewOutgoing, 51.0);  // the new instance receives them again
  }
  CHECK_TEST(two.get_range_count() == 0, "%zu ranges with two instances", two.get_range_count());
  CHECK_TEST(declare_all(two, 100.0).empty() && total_missing(two) == 0, "missing with two instances");
  // a message received by the second instance is repeated: 102 at 1.3 and the four at 51.0
  CHECK_TEST(repeated(two, Phase::Overlap) == 5 && total_repeated(two) == 5, "%lld repeated with two instances",
             static_cast<long long>(total_repeated(two)));
  CHECK_TEST(total_repeated(detector) == 0, "%lld repeated out of order",
             static_cast<long long>(total_repeated(detector)));
}

void test_message_gaps_declared() {
  MessageGapDetector detector;
  detector.on_message(1, INCOMING, 0.0);
  detector.on_message(2, INCOMING, 0.0);
  detector.on_message(5, INCOMING, 0.0);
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
  detector.on_message(3, INCOMING, 70.0);
  CHECK_TEST(recovered(detector, Phase::Normal, Cause::Unseen) == 1, "recovered 3");
  detector.on_message(3, INCOMING, 71.0);
  CHECK_TEST(recovered(detector, Phase::Normal, Cause::Unseen) == 1, "recovered 3 twice");
  detector.on_message(4, DROPPED, 72.0);  // a drop of a declared message changes nothing
  CHECK_TEST(detector.get_range_count() == 1 && total_recovered(detector) == 1, "a drop of a declared message");
  detector.on_message(4, INCOMING, 73.0);
  CHECK_TEST(recovered(detector, Phase::Normal, Cause::Unseen) == 2 && detector.get_range_count() == 0, "recovered 4");
  CHECK_TEST(total_missing(detector) == 2 && total_recovered(detector) == 2 && !detector.need_check(), "final counts");

  // a declared range is forgotten after DECLARED_TTL; a later message is neither recovered nor missing
  MessageGapDetector ttl;
  ttl.on_message(10, INCOMING, 0.0);
  ttl.on_message(13, INCOMING, 0.0);
  CHECK_TEST(gaps_to_string(ttl.check(60.0).gaps) == "11-12:normal:unseen@0", "declared");
  ttl.check(60.0 + MessageGapDetector::DECLARED_TTL - 1);
  ttl.on_message(11, INCOMING, 60.0 + MessageGapDetector::DECLARED_TTL - 1);
  CHECK_TEST(total_recovered(ttl) == 1 && ttl.get_range_count() == 1, "recovered before the end of TTL");
  ttl.check(60.0 + MessageGapDetector::DECLARED_TTL);
  CHECK_TEST(ttl.get_range_count() == 0 && !ttl.need_check(), "%zu ranges after TTL", ttl.get_range_count());
  ttl.on_message(12, INCOMING, 60.0 + MessageGapDetector::DECLARED_TTL + 1);
  CHECK_TEST(total_recovered(ttl) == 1 && total_missing(ttl) == 2 && ttl.get_range_count() == 0, "after TTL");

  // messages in the middle of a declared range split it
  MessageGapDetector split;
  split.on_message(1, INCOMING, 0.0);
  split.on_message(10, INCOMING, 0.0);
  split.check(60.0);
  split.on_message(5, INCOMING, 61.0);
  split.on_message(2, INCOMING, 61.0);
  split.on_message(9, INCOMING, 61.0);
  CHECK_TEST(split.get_range_count() == 2 && recovered(split, Phase::Normal, Cause::Unseen) == 3, "split %zu",
             split.get_range_count());
  for (td::int32 id = 1; id <= 10; id++) {
    split.on_message(id, INCOMING, 62.0);
  }
  CHECK_TEST(split.get_range_count() == 0 && total_recovered(split) == 8 && total_missing(split) == 8, "all recovered");
}

void test_message_gaps_phases() {
  {
    // a gap, which opened and closed during a restart
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.on_message(3, INCOMING, 2.0);
    CHECK_GAPS(detector, 2.0, "2-2:restart:unseen@2");
    CHECK_TEST(detector.get_switch_time() == 0.0, "switch time of a restart");
  }
  {
    // a gap across the cut of a hot handover is counted in the restart, even if the next message comes in the overlap
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Overlap, 5.0);
    CHECK_TEST(detector.get_switch_time() == 5.0, "switch time %g", detector.get_switch_time());
    detector.set_phase(Phase::Overlap, 6.0);  // the switch time is set only on the transition
    CHECK_TEST(detector.get_switch_time() == 5.0, "switch time %g", detector.get_switch_time());
    detector.on_message(4, INCOMING, 7.0);
    // later gaps of the overlap are counted in the overlap, also gaps in TIMEOUT after the old instance was closed,
    // when the new instance may still be catching up, and a gap from that time to a later message
    detector.on_message(6, INCOMING, 8.0);
    detector.set_phase(Phase::Normal, 100.0);
    CHECK_TEST(detector.get_phase() == Phase::Overlap && detector.need_check(), "the overlap isn't kept");
    detector.on_message(8, INCOMING, 101.0);
    detector.on_message(10, INCOMING, 102.0);
    auto gaps = gaps_to_string(detector.check(159.9).gaps);
    CHECK_TEST(gaps == "2-3:restart:unseen@7 5-5:overlap:unseen@8" && detector.get_phase() == Phase::Overlap,
               "%s; the overlap ended early", gaps.c_str());
    CHECK_GAPS(detector, 102.0, "7-7:overlap:unseen@101 9-9:overlap:unseen@102");
    CHECK_TEST(detector.get_phase() == Phase::Normal, "the overlap didn't end");
    detector.on_message(12, INCOMING, 163.0);
    detector.on_message(13, INCOMING, 164.0);
    detector.on_message(15, INCOMING, 165.0);
    CHECK_GAPS(detector, 165.0, "11-11:overlap:unseen@163 14-14:normal:unseen@165");
    CHECK_TEST(missing(detector, Phase::Restart, Cause::Unseen) == 2 &&
                   missing(detector, Phase::Overlap, Cause::Unseen) == 4 &&
                   missing(detector, Phase::Normal, Cause::Unseen) == 1,
               "counts by phase");
  }
  {
    // a usual restart: the catch-up in TIMEOUT after the new instance is created is counted in the restart
    MessageGapDetector detector;
    detector.on_message(10, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Normal, 3.0);
    detector.on_message(11, INCOMING, 4.0);  // the first message after the restart in order
    detector.on_message(13, INCOMING, 4.0);  // a gap after it in the catch-up
    detector.on_message(14, INCOMING, 62.9);
    detector.on_message(16, INCOMING, 62.9);
    CHECK_GAPS(detector, 4.0, "12-12:restart:unseen@4");  // the check at 64 ends the kept phase
    CHECK_GAPS(detector, 62.9, "15-15:restart:unseen@62.9");
    detector.on_message(17, INCOMING, 130.0);
    detector.on_message(19, INCOMING, 130.0);
    CHECK_GAPS(detector, 130.0, "18-18:normal:unseen@130");

    MessageGapDetector skipped;
    skipped.on_message(10, INCOMING, 0.0);
    skipped.set_phase(Phase::Restart, 1.0);
    skipped.set_phase(Phase::Normal, 3.0);
    skipped.on_message(12, INCOMING, 4.0);  // the first message after the restart skips 11
    CHECK_GAPS(skipped, 4.0, "11-11:restart:unseen@4");
  }
  {
    // a gap between messages of the overlap, between messages in TIMEOUT after the old instance was closed, and later
    MessageGapDetector detector;
    detector.set_phase(Phase::Restart, 0.0);
    detector.set_phase(Phase::Overlap, 1.0);
    detector.on_message(20, INCOMING, 2.0);
    detector.on_message(22, INCOMING, 3.0);
    detector.set_phase(Phase::Normal, 10.0);
    detector.on_message(23, INCOMING, 11.0);
    detector.on_message(25, INCOMING, 12.0);
    CHECK_GAPS(detector, 12.0, "21-21:overlap:unseen@3 24-24:overlap:unseen@12");
    detector.on_message(26, INCOMING, 73.0);
    detector.on_message(28, INCOMING, 74.0);
    CHECK_GAPS(detector, 74.0, "27-27:normal:unseen@74");
  }
  {
    // a gap across a cancelled restart and in TIMEOUT after it is counted in the restart; a gap later is normal
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Normal, 2.0);
    detector.on_message(3, INCOMING, 3.0);
    detector.on_message(5, INCOMING, 4.0);
    CHECK_GAPS(detector, 4.0, "2-2:restart:unseen@3 4-4:restart:unseen@4");
    detector.on_message(6, INCOMING, 65.0);
    detector.on_message(8, INCOMING, 66.0);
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
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.set_phase(Phase::Overlap, 2.0);
    detector.on_message(2, DROPPED, 3.0);
    CHECK_TEST(detector.get_range_count() == 1, "an open drop");
    detector.on_message(3, INCOMING, 3.5);  // the next message in order isn't missing
    detector.on_message(2, INCOMING, 4.0);  // the new instance receives the dropped message
    CHECK_TEST(detector.get_range_count() == 0 && declare_all(detector, 5.0).empty(), "a received drop");
    detector.on_message(4, DROPPED, 6.0);  // no instance receives it
    CHECK_GAPS(detector, 6.0, "4-4:overlap:retired_drop@6");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 1 && total_missing(detector) == 1, "count");
    detector.on_message(4, INCOMING, 100.0);
    CHECK_TEST(recovered(detector, Phase::Overlap, Cause::RetiredDrop) == 1, "a recovered drop");
  }
  {
    // the replay of the updates after the cut at the commit is in the restart; drops after the switch in the overlap
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 1.0);
    detector.on_message(2, DROPPED, 2.0);
    detector.set_phase(Phase::Overlap, 2.1);
    detector.on_message(3, DROPPED, 3.0);
    CHECK_GAPS(detector, 3.0, "2-2:restart:retired_drop@2 3-3:overlap:retired_drop@3");
    CHECK_TEST(missing(detector, Phase::Restart, Cause::RetiredDrop) == 1 &&
                   missing(detector, Phase::Overlap, Cause::RetiredDrop) == 1,
               "counts");
  }
  {
    // the first message after the start may be dropped too
    MessageGapDetector detector;
    detector.set_phase(Phase::Overlap, 0.0);
    detector.on_message(50, DROPPED, 1.0);
    CHECK_GAPS(detector, 1.0, "50-50:overlap:retired_drop@1");
  }
  {
    // contiguous drops of a getDifference are kept in one range, but not after DROP_MERGE_TIME, after a message of
    // the new instance or across phases
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Overlap, 0.5);
    for (td::int32 id = 2; id <= 6; id++) {
      detector.on_message(id, DROPPED, 1.0 + id * 0.01);
    }
    CHECK_TEST(detector.get_range_count() == 1, "%zu ranges of contiguous drops", detector.get_range_count());
    detector.on_message(4, DROPPED, 1.1);  // a repeated drop changes nothing
    CHECK_TEST(detector.get_range_count() == 1, "%zu ranges after a repeated drop", detector.get_range_count());
    detector.on_message(7, DROPPED, 1.0 + MessageGapDetector::DROP_MERGE_TIME + 0.5);
    CHECK_TEST(detector.get_range_count() == 2, "%zu ranges after the merge time", detector.get_range_count());
    detector.on_message(9, DROPPED, 3.0);  // 8 is unseen
    CHECK_TEST(detector.get_range_count() == 4, "%zu ranges after a gap", detector.get_range_count());
    detector.on_message(10, INCOMING, 3.0);
    detector.on_message(11, DROPPED, 3.0);
    detector.set_phase(Phase::Restart, 3.0);
    detector.on_message(12, DROPPED, 3.0);  // only for the test: a drop at the commit of the next restart
    CHECK_GAPS(detector, 3.0,
               "2-6:overlap:retired_drop@1.02 7-7:overlap:retired_drop@2.5 8-8:overlap:unseen@3 "
               "9-9:overlap:retired_drop@3 11-11:overlap:retired_drop@3 12-12:restart:retired_drop@3");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 8, "dropped count");
  }
  {
    // a drop inside an unseen range splits it; the dropped message is missing since the range was opened
    MessageGapDetector detector;
    detector.on_message(10, INCOMING, 0.0);
    detector.set_phase(Phase::Restart, 0.5);
    detector.set_phase(Phase::Overlap, 0.6);
    detector.on_message(20, INCOMING, 1.0);  // the new instance
    detector.on_message(15, DROPPED, 2.0);   // the old instance
    CHECK_TEST(detector.get_range_count() == 3, "%zu ranges after a split", detector.get_range_count());
    detector.on_message(15, DROPPED, 2.0);  // a repeated drop changes nothing
    detector.on_message(16, DROPPED, 2.1);  // contiguous drops inside the range are merged
    detector.on_message(17, DROPPED, 2.2);
    detector.on_message(11, DROPPED, 2.3);  // at the beginning of the range
    detector.on_message(19, DROPPED, 2.4);  // at its end
    detector.on_message(30, INCOMING, 2.5);
    detector.on_message(25, INCOMING, 2.5);  // received: a drop of it changes nothing
    detector.on_message(25, DROPPED, 2.5);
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
    detector.on_message(10, INCOMING, 0.0);
    detector.set_phase(Phase::Overlap, 0.6);
    detector.on_message(20, INCOMING, 1.0);
    for (td::int32 id = 11; id <= 19; id++) {
      detector.on_message(id, DROPPED, 1.1);
      CHECK_TEST(detector.get_range_count() == (id == 19 ? 1u : 2u), "%zu ranges after the drop of %d",
                 detector.get_range_count(), id);
    }
    CHECK_GAPS(detector, 1.1, "11-19:overlap:retired_drop@1");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 9 && total_missing(detector) == 9, "count");
  }
  {
    // a drop after a declared range of drops starts a new range, also within DROP_MERGE_TIME of its declaration
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Overlap, 0.5);
    detector.on_message(2, DROPPED, 1.0);
    auto gaps = gaps_to_string(detector.check(61.0).gaps);
    CHECK_TEST(gaps == "2-2:overlap:retired_drop@1", "%s", gaps.c_str());
    detector.on_message(3, DROPPED, 61.5);
    CHECK_GAPS(detector, 61.5, "3-3:overlap:retired_drop@61.5");
    CHECK_TEST(missing(detector, Phase::Overlap, Cause::RetiredDrop) == 2, "count");
  }
  {
    // the new instance receives all messages, which the old instance dropped, within the timeout
    MessageGapDetector detector;
    detector.on_message(10, INCOMING, 0.0);
    detector.set_phase(Phase::Overlap, 0.0);
    detector.on_message(20, INCOMING, 0.0);
    detector.on_message(15, DROPPED, 1.0);
    for (td::int32 id = 11; id < 20; id++) {
      detector.on_message(id, id % 2 == 0 ? DROPPED : INCOMING, 2.0);
      detector.on_message(id, INCOMING, 3.0);
    }
    CHECK_TEST(detector.get_range_count() == 0 && declare_all(detector, 1000.0).empty(), "all received");
  }
}

// the identifiers received again: the metric of the safety of td-patch 0005 against duplicates; during an overlap the
// second instance repeats most messages, so repeats are counted by phase
void test_message_gap_repeats() {
  MessageGapDetector detector;
  detector.on_message(100, INCOMING, 0.0);  // the baseline is 99
  for (td::int32 id = 101; id <= 105; id++) {
    detector.on_message(id, INCOMING, 0.0);
  }
  CHECK_TEST(total_repeated(detector) == 0, "repeated in order");
  detector.on_message(103, INCOMING, 1.0);
  detector.on_message(100, Source::SendSucceeded, 1.0);  // the first message
  CHECK_TEST(repeated(detector, Phase::Normal) == 2 && total_repeated(detector) == 2, "%lld repeated",
             static_cast<long long>(total_repeated(detector)));
  // identifiers before the first message are unknown, not repeated: for example, the first getDifference after the
  // start of the bot may return them after a newer pushed message
  detector.on_message(99, INCOMING, 1.0);
  detector.on_message(50, INCOMING, 1.0);
  detector.on_message(0, INCOMING, 1.0);
  detector.on_message(-5, INCOMING, 1.0);
  CHECK_TEST(total_repeated(detector) == 2, "%lld repeated after old identifiers",
             static_cast<long long>(total_repeated(detector)));

  // a late message of an open range isn't repeated, but its next receipt is
  detector.on_message(110, INCOMING, 2.0);  // 106-109 are open
  detector.on_message(107, INCOMING, 3.0);
  CHECK_TEST(total_repeated(detector) == 2, "a late message is repeated");
  detector.on_message(107, INCOMING, 4.0);
  detector.on_message(110, INCOMING, 4.0);
  CHECK_TEST(repeated(detector, Phase::Normal) == 4, "%lld repeated after a late message",
             static_cast<long long>(repeated(detector, Phase::Normal)));
  // a recovered message of a declared range isn't repeated, but its next receipt is; a drop of a declared message isn't
  CHECK_GAPS(detector, 4.0, "106-106:normal:unseen@2 108-109:normal:unseen@2");
  detector.on_message(108, INCOMING, 70.0);
  CHECK_TEST(total_recovered(detector) == 1 && total_repeated(detector) == 4, "a recovered message is repeated");
  detector.on_message(108, INCOMING, 71.0);
  detector.on_message(109, DROPPED, 71.0);
  CHECK_TEST(repeated(detector, Phase::Normal) == 5, "%lld repeated after a recovered message",
             static_cast<long long>(repeated(detector, Phase::Normal)));

  // the phase is the current one, also a kept phase after the old instance is closed; every source counts
  detector.set_phase(Phase::Restart, 80.0);
  detector.on_message(105, Source::NewOutgoing, 80.0);
  detector.set_phase(Phase::Overlap, 81.0);
  detector.on_message(104, Source::SendSucceeded, 81.0);
  detector.on_message(104, Source::NewOutgoing, 81.0);
  detector.on_message(111, INCOMING, 81.0);
  detector.on_message(111, DROPPED, 81.0);
  detector.set_phase(Phase::Normal, 82.0);
  detector.on_message(111, INCOMING, 83.0);
  CHECK_TEST(repeated(detector, Phase::Restart) == 1 && repeated(detector, Phase::Overlap) == 4 &&
                 repeated(detector, Phase::Normal) == 5,
             "repeated by phase: normal %lld, overlap %lld, restart %lld",
             static_cast<long long>(repeated(detector, Phase::Normal)),
             static_cast<long long>(repeated(detector, Phase::Overlap)),
             static_cast<long long>(repeated(detector, Phase::Restart)));
  detector.check(82.0 + MessageGapDetector::TIMEOUT);
  detector.on_message(111, INCOMING, 150.0);
  CHECK_TEST(repeated(detector, Phase::Normal) == 6, "%lld repeated after the kept phase",
             static_cast<long long>(repeated(detector, Phase::Normal)));

  // a message of a range, which was forgotten after DECLARED_TTL, is counted as repeated: the documented false positive
  MessageGapDetector ttl;
  ttl.on_message(10, INCOMING, 0.0);
  ttl.on_message(12, INCOMING, 0.0);
  ttl.check(60.0);
  ttl.check(60.0 + MessageGapDetector::DECLARED_TTL);
  ttl.on_message(11, INCOMING, 61.0 + MessageGapDetector::DECLARED_TTL);
  CHECK_TEST(total_recovered(ttl) == 0 && repeated(ttl, Phase::Normal) == 1, "a message of a forgotten range");

  // outside of a restart and an overlap a repeat is a message, which TDLib delivered twice in one instance
  MessageGapDetector twice;
  twice.on_message(1, INCOMING, 0.0);
  twice.on_message(2, INCOMING, 0.0);
  twice.on_message(2, INCOMING, 30.0);
  CHECK_TEST(repeated(twice, Phase::Normal) == 1 && total_repeated(twice) == 1 && total_missing(twice) == 0 &&
                 twice.get_range_count() == 0,
             "a repeated update of TDLib");
}

// what the detector tells about a message for the log lines of anomalies: a repeat with the first receipt, which is
// written once for each of the last FIRST_RECEIPT_COUNT identifiers and never by a repeat, and a recovered message with
// the labels and the time of its declared range
void test_message_gap_receipts() {
  static_assert(MessageGapDetector::FIRST_RECEIPT_COUNT == 1024, "the value documented in METRICS.md");
  auto same_receipt = [](const MessageGapDetector::MessageResult &r, Source source, td::int32 instance, double time) {
    return r.is_repeated && r.has_first_receipt && r.first_receipt.source == source &&
           r.first_receipt.instance == instance && r.first_receipt.time == time;
  };
  MessageGapDetector detector;
  CHECK_TEST(detector.get_first_receipt_memory() == 0, "%zu bytes of first receipts before the first message",
             detector.get_first_receipt_memory());
  auto r = detector.on_message(1000, INCOMING, 1.0, 1);  // the baseline is 999
  CHECK_TEST(!r.is_repeated && !r.is_recovered && !r.has_first_receipt && r.max_id == 1000 && r.phase == Phase::Normal,
             "the first message");
  // allocated once at the first message: 16 bytes per identifier
  CHECK_TEST(detector.get_first_receipt_memory() == 16384, "%zu bytes of first receipts",
             detector.get_first_receipt_memory());
  r = detector.on_message(1001, Source::SendSucceeded, 2.0, 1);
  CHECK_TEST(!r.is_repeated && r.max_id == 1001, "a message in order");
  detector.on_message(1002, Source::NewOutgoing, 3.0, 2);
  // a repeat tells the first receipt and the highest identifier; repeats don't overwrite the first receipt
  r = detector.on_message(1001, Source::NewOutgoing, 5.5, 2);
  CHECK_TEST(
      same_receipt(r, Source::SendSucceeded, 1, 2.0) && r.max_id == 1002 && r.phase == Phase::Normal && !r.is_recovered,
      "the first receipt of 1001");
  r = detector.on_message(1001, INCOMING, 6.0, 3);
  CHECK_TEST(same_receipt(r, Source::SendSucceeded, 1, 2.0), "the first receipt of 1001 after a repeat");
  CHECK_TEST(same_receipt(detector.on_message(1002, INCOMING, 7.0, 1), Source::NewOutgoing, 2, 3.0),
             "the first receipt of 1002");
  CHECK_TEST(same_receipt(detector.on_message(1000, INCOMING, 7.0, 4), INCOMING, 1, 1.0),
             "the first receipt of the first message");
  // identifiers before the first message aren't repeated and have no first receipt
  r = detector.on_message(999, INCOMING, 7.0, 4);
  CHECK_TEST(!r.is_repeated && !r.has_first_receipt && r.max_id == 1002, "an identifier before the first message");
  // the phase is the current one
  detector.set_phase(Phase::Restart, 8.0);
  r = detector.on_message(1002, INCOMING, 8.0, 1);
  CHECK_TEST(r.is_repeated && r.phase == Phase::Restart, "the phase restart of a repeat");
  detector.set_phase(Phase::Overlap, 9.0);
  r = detector.on_message(1002, INCOMING, 9.0, 1);
  CHECK_TEST(r.is_repeated && r.phase == Phase::Overlap && same_receipt(r, Source::NewOutgoing, 2, 3.0),
             "the phase overlap of a repeat");
  CHECK_TEST(repeated(detector, Phase::Normal) == 4 && repeated(detector, Phase::Restart) == 1 &&
                 repeated(detector, Phase::Overlap) == 1,
             "the counts of repeats");

  // the first receipts of the last 1024 identifiers are kept; the next identifier takes the entry of the oldest one
  MessageGapDetector window;
  for (td::int32 id = 1; id <= 1024; id++) {
    window.on_message(id, INCOMING, static_cast<double>(id), id == 1 ? 1 : 2);
  }
  CHECK_TEST(same_receipt(window.on_message(1, INCOMING, 2000.0, 3), INCOMING, 1, 1.0) &&
                 same_receipt(window.on_message(2, INCOMING, 2000.0, 3), INCOMING, 2, 2.0) &&
                 same_receipt(window.on_message(1024, INCOMING, 2000.0, 3), INCOMING, 2, 1024.0),
             "the first receipts of 1024 identifiers");
  window.on_message(1025, Source::NewOutgoing, 2001.0, 5);
  r = window.on_message(1, INCOMING, 2002.0, 3);
  CHECK_TEST(r.is_repeated && !r.has_first_receipt && r.max_id == 1025, "the first receipt of 1 after 1025");
  CHECK_TEST(same_receipt(window.on_message(1025, INCOMING, 2003.0, 3), Source::NewOutgoing, 5, 2001.0) &&
                 same_receipt(window.on_message(2, INCOMING, 2003.0, 3), INCOMING, 2, 2.0),
             "the first receipts of 1025 and 2");
  for (td::int32 id = 1026; id <= 5000; id++) {
    window.on_message(id, INCOMING, 3000.0, 6);
  }
  CHECK_TEST(window.get_first_receipt_memory() == 16384, "%zu bytes of first receipts after 5000 messages",
             window.get_first_receipt_memory());
  CHECK_TEST(!window.on_message(2, INCOMING, 3001.0, 3).has_first_receipt &&
                 same_receipt(window.on_message(3977, INCOMING, 3001.0, 3), INCOMING, 6, 3000.0),
             "the first receipts after 5000 messages");

  // a late message of an open range is a first receipt; a drop of the old instance stays the first receipt
  MessageGapDetector late;
  late.on_message(10, INCOMING, 0.0, 1);
  late.on_message(13, INCOMING, 1.0, 1);                 // 11-12 are open
  r = late.on_message(12, Source::NewOutgoing, 2.0, 2);  // fills the range
  CHECK_TEST(!r.is_repeated && !r.is_recovered && r.max_id == 13, "a late message");
  CHECK_TEST(same_receipt(late.on_message(12, INCOMING, 3.0, 1), Source::NewOutgoing, 2, 2.0),
             "the first receipt of a late message");
  late.on_message(15, DROPPED, 4.0, 1);  // 14 is open, 15 is dropped
  late.on_message(11, DROPPED, 4.5, 1);  // a drop in an open range
  r = late.on_message(15, INCOMING, 5.0, 2);
  CHECK_TEST(!r.is_repeated && !r.is_recovered, "a dropped message received by the other instance");
  r = late.on_message(11, INCOMING, 5.5, 2);
  CHECK_TEST(!r.is_repeated && !r.is_recovered && late.get_range_count() == 1, "a dropped late message received");
  CHECK_TEST(same_receipt(late.on_message(15, INCOMING, 6.0, 2), DROPPED, 1, 4.0) &&
                 same_receipt(late.on_message(11, INCOMING, 6.0, 2), DROPPED, 1, 4.5),
             "the first receipt of a dropped message");

  // a late message older than the last 1024 identifiers doesn't take the entry of a newer identifier
  MessageGapDetector old_fill;
  old_fill.on_message(100, INCOMING, 0.0, 1);
  for (td::int32 id = 102; id <= 1125; id++) {  // 101 is open; 1125 has the entry of 101
    old_fill.on_message(id, INCOMING, 10.0, 2);
  }
  r = old_fill.on_message(101, INCOMING, 20.0, 3);
  CHECK_TEST(!r.is_repeated && !r.is_recovered && old_fill.get_range_count() == 0, "a late old message");
  CHECK_TEST(same_receipt(old_fill.on_message(1125, INCOMING, 30.0, 3), INCOMING, 2, 10.0),
             "a late old message took the first receipt of 1125");
  r = old_fill.on_message(101, INCOMING, 31.0, 3);
  CHECK_TEST(r.is_repeated && !r.has_first_receipt, "the first receipt of a late old message");

  // a recovered message: the labels and the declaration time of its range; it becomes the first receipt
  MessageGapDetector recovery;
  recovery.on_message(1, INCOMING, 0.0, 1);
  recovery.set_phase(Phase::Restart, 1.0);
  recovery.on_message(4, INCOMING, 2.0, 1);  // 2-3 are open in the phase restart
  recovery.on_message(6, DROPPED, 3.0, 1);   // 5 is open, 6 is dropped
  recovery.check(70.0);                      // declares 2-3, 5 and 6
  r = recovery.on_message(3, INCOMING, 82.5, 2);
  CHECK_TEST(r.is_recovered && !r.is_repeated && r.range_phase == Phase::Restart && r.range_cause == Cause::Unseen &&
                 r.declared_time == 70.0 && r.phase == Phase::Restart && r.max_id == 6,
             "a recovered message: %d %s %s %g", r.is_recovered ? 1 : 0,
             MessageGapDetector::get_phase_name(r.range_phase).str().c_str(),
             MessageGapDetector::get_cause_name(r.range_cause).str().c_str(), r.declared_time);
  recovery.set_phase(Phase::Overlap, 90.0);
  r = recovery.on_message(6, INCOMING, 91.0, 3);
  CHECK_TEST(r.is_recovered && r.range_phase == Phase::Restart && r.range_cause == Cause::RetiredDrop &&
                 r.declared_time == 70.0 && r.phase == Phase::Overlap,
             "a recovered dropped message");
  CHECK_TEST(same_receipt(recovery.on_message(3, INCOMING, 92.0, 1), INCOMING, 2, 82.5) &&
                 same_receipt(recovery.on_message(6, INCOMING, 92.0, 1), DROPPED, 1, 3.0),
             "the first receipts of recovered messages");
  CHECK_TEST(recovered(recovery, Phase::Restart, Cause::Unseen) == 1 &&
                 recovered(recovery, Phase::Restart, Cause::RetiredDrop) == 1 && total_recovered(recovery) == 2,
             "the counts of recovered messages");
  r = recovery.on_message(5, INCOMING, 93.0, 1);
  CHECK_TEST(r.is_recovered && r.range_phase == Phase::Restart && r.range_cause == Cause::Unseen, "5 is recovered");

  // the counts of the outcomes of repeats
  for (auto outcome : {Outcome::Queued, Outcome::Queued, Outcome::Skipped, Outcome::Unknown}) {
    recovery.on_repeat_outcome(outcome);
  }
  const auto &outcomes = recovery.get_counts().repeat_outcomes;
  CHECK_TEST(outcomes[static_cast<int>(Outcome::Queued)] == 2 && outcomes[static_cast<int>(Outcome::Skipped)] == 1 &&
                 outcomes[static_cast<int>(Outcome::Unknown)] == 1 &&
                 outcomes[static_cast<int>(Outcome::NotQueued)] == 0,
             "the counts of outcomes");
}

// at most 10 lines of anomalies of a bot in 60 seconds; the next logged line tells how many were suppressed
void test_log_line_limiter() {
  using telegram_bot_api::LogLineLimiter;
  static_assert(LogLineLimiter::MAX_LINES == 10 && LogLineLimiter::PERIOD == 60.0,
                "the values documented in METRICS.md");
  LogLineLimiter limiter;
  td::int64 suppressed_count = -1;
  bool ok = true;
  for (int i = 0; i < 10; i++) {
    suppressed_count = -1;
    ok &= limiter.allow(i * 0.5, suppressed_count) && suppressed_count == 0;
  }
  CHECK_TEST(ok, "the first 10 lines");
  CHECK_TEST(!limiter.allow(5.0, suppressed_count) && !limiter.allow(30.0, suppressed_count) &&
                 !limiter.allow(59.9, suppressed_count),
             "the 11th line in a minute");
  CHECK_TEST(limiter.allow(60.0, suppressed_count) && suppressed_count == 3, "after a minute: %lld suppressed",
             static_cast<long long>(suppressed_count));
  CHECK_TEST(limiter.allow(60.5, suppressed_count) && suppressed_count == 0, "the suppressed lines are reported once");
  for (int i = 0; i < 8; i++) {
    limiter.allow(61.0, suppressed_count);
  }
  CHECK_TEST(!limiter.allow(119.0, suppressed_count), "the 11th line in the second minute");
  CHECK_TEST(limiter.allow(1000.0, suppressed_count) && suppressed_count == 1, "%lld suppressed after a pause",
             static_cast<long long>(suppressed_count));
}

// the log lines of anomalies: no chat identifiers and no contents, only the identifiers in the common message box of
// the bot, which TDLib logs too
void test_message_anomaly_lines() {
  MessageGapDetector::MessageResult result;
  result.is_repeated = true;
  result.max_id = 130919960;
  result.has_first_receipt = true;
  result.first_receipt.source = INCOMING;
  result.first_receipt.instance = 3;
  result.first_receipt.time = 100.0;
  auto line = MessageGapDetector::get_repeat_line("123", 130919955, INCOMING, false, 3, false, result, 100.25, 0);
  CHECK_TEST(line ==
                 "Bot 123 received message 130919955 again: source new_incoming, instance 3 (active), incoming, phase "
                 "normal, highest message 130919960; first receipt: source new_incoming, instance 3, 0.250 seconds ago",
             "%s", line.c_str());
  result.phase = Phase::Restart;
  result.max_id = 9;
  result.has_first_receipt = false;
  line = MessageGapDetector::get_repeat_line("123_test", 7, Source::NewOutgoing, true, 2, true, result, 5.0, 4);
  CHECK_TEST(line ==
                 "Bot 123_test received message 7 again: source new_outgoing, instance 2 (old), outgoing, phase "
                 "restart, highest message 9; first receipt unknown; 4 earlier lines about repeated or recovered "
                 "messages were suppressed",
             "%s", line.c_str());

  MessageGapDetector::MessageResult recovered_result;
  recovered_result.is_recovered = true;
  recovered_result.phase = Phase::Normal;
  recovered_result.range_phase = Phase::Overlap;
  recovered_result.range_cause = Cause::Unseen;
  recovered_result.declared_time = 50.0;
  line = MessageGapDetector::get_recovered_line("123", 130825757, INCOMING, 4, false, recovered_result, 62.5, 0);
  CHECK_TEST(line ==
                 "Bot 123 received message 130825757 declared missing: phase overlap, cause unseen, declared 12.500 "
                 "seconds ago; source new_incoming, instance 4 (active)",
             "%s", line.c_str());
  recovered_result.range_phase = Phase::Restart;
  recovered_result.range_cause = Cause::RetiredDrop;
  line = MessageGapDetector::get_recovered_line("123", 11, DROPPED, 1, true, recovered_result, 51.0, 1);
  CHECK_TEST(line ==
                 "Bot 123 received message 11 declared missing: phase restart, cause retired_drop, declared 1.000 "
                 "seconds ago; source dropped, instance 1 (old); 1 earlier lines about repeated or recovered messages "
                 "were suppressed",
             "%s", line.c_str());

  const std::pair<Outcome, const char *> outcomes[] = {
      {Outcome::Queued, "queued as update 456"},
      {Outcome::NotQueued, "not queued: filtered by allowed_updates or failed"},
      {Outcome::Skipped, "skipped: outgoing"},
      {Outcome::Deduplicated, "skipped as a duplicate of the other instance"},
      {Outcome::NotUpdate, "not an update: sent by the bot"},
      {Outcome::Dropped, "dropped by the old instance"},
      {Outcome::Unknown, "unknown: the instance was closed before the message was handled"},
      {Outcome::AlreadyQueued, "skipped: already queued as a message update"}};
  static_assert(sizeof(outcomes) / sizeof(outcomes[0]) == MessageGapDetector::OUTCOME_COUNT, "");
  for (auto &outcome : outcomes) {
    line = MessageGapDetector::get_outcome_line("123", 130919955, 3, outcome.first, "outgoing", 456);
    auto expected = std::string("Bot 123 handled message 130919955 received again by instance 3: ") + outcome.second;
    CHECK_TEST(line == expected, "%s instead of %s", line.c_str(), expected.c_str());
  }
  // an outcome line without a repeat line, during the overlap, reports the suppressed lines
  line = MessageGapDetector::get_outcome_line("123", 41, 2, Outcome::AlreadyQueued, td::Slice(), 0, 3);
  CHECK_TEST(line ==
                 "Bot 123 handled message 41 received again by instance 2: skipped: already queued as a message "
                 "update; 3 earlier lines about repeated or recovered messages were suppressed",
             "%s", line.c_str());
}

void test_message_gaps_limits() {
  {
    // too many open ranges: the lowest ones are declared missing before the timeout
    MessageGapDetector detector;
    td::int64 range_count = 0;
    for (td::int32 id = 1; id < 6000; id += 2) {
      detector.on_message(id, INCOMING, 0.0);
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
    detector.on_message(2, INCOMING, 3.0);
    CHECK_TEST(total_recovered(detector) == 0, "an evicted message is recovered");
    result = detector.check(60.0);
    CHECK_TEST(static_cast<td::int64>(result.gaps.size()) == static_cast<td::int64>(MessageGapDetector::MAX_RANGES) &&
                   total_missing(detector) == range_count,
               "%zu gaps", result.gaps.size());
    // declared ranges are evicted without counting them again
    for (td::int32 id = 6001; id < 6101; id += 2) {
      detector.on_message(id, INCOMING, 61.0);
    }
    CHECK_TEST(detector.get_range_count() == MessageGapDetector::MAX_RANGES && total_missing(detector) == range_count &&
                   detector.check(62.0).early_count == 0,
               "eviction of declared ranges");
  }
  {
    // splits of ranges are limited too
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.on_message(100000, INCOMING, 0.0);
    for (td::int32 id = 3; id < 100000; id += 2) {
      detector.on_message(id, INCOMING, 1.0);
    }
    CHECK_TEST(detector.get_range_count() == MessageGapDetector::MAX_RANGES, "%zu ranges after splits",
               detector.get_range_count());
    CHECK_TEST(detector.check(2.0).early_count == total_missing(detector) && total_missing(detector) > 0,
               "early count after splits");
  }
  {
    // splits of an unseen range by drops of the old instance are limited too
    MessageGapDetector detector;
    detector.on_message(1, INCOMING, 0.0);
    detector.set_phase(Phase::Overlap, 0.5);
    detector.on_message(100000, INCOMING, 0.5);
    std::size_t max_range_count = 0;
    for (td::int32 id = 3; id < 5000; id += 2) {
      detector.on_message(id, DROPPED, 1.0);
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
    detector.on_message(1, INCOMING, 0.0);
    detector.on_message(1000001, INCOMING, 0.0);
    CHECK_TEST(detector.get_range_count() == 1, "one range");
    CHECK_GAPS(detector, 0.0, "2-1000000:normal:unseen@0");
    CHECK_TEST(missing(detector, Phase::Normal, Cause::Unseen) == 999999, "huge count");
    detector.on_message(2147483647, INCOMING, 100.0);
    detector.on_message(2147483647, DROPPED, 100.0);
    detector.on_message(2147483646, INCOMING, 100.0);
    CHECK_GAPS(detector, 100.0, "1000002-2147483645:normal:unseen@100");
    CHECK_TEST(missing(detector, Phase::Normal, Cause::Unseen) == 999999 + (2147483645LL - 1000002 + 1), "max count");

    MessageGapDetector baseline;
    baseline.on_message(2147483647, INCOMING, 0.0);
    baseline.on_message(1, INCOMING, 0.0);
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

  CHECK_TEST(MessageGapDetector::get_source_name(Source::SendSucceeded) == "send_succeeded" &&
                 MessageGapDetector::get_source_name(Source::NewIncoming) == "new_incoming" &&
                 MessageGapDetector::get_source_name(Source::NewOutgoing) == "new_outgoing" &&
                 MessageGapDetector::get_source_name(Source::Dropped) == "dropped",
             "source names");

  MessageGapDetector::Counts a;
  MessageGapDetector::Counts b;
  a.checked[0] = 1;
  b.checked[0] = 2;
  b.checked[3] = 13;
  a.repeated[1] = 17;
  b.repeated[1] = 19;
  b.repeated[2] = 23;
  a.missing[0][1] = 2;
  a.recovered[2][0] = 3;
  b.missing[0][1] = 5;
  b.missing[1][0] = 7;
  b.recovered[2][0] = 11;
  a.repeat_outcomes[0] = 29;
  b.repeat_outcomes[0] = 31;
  b.repeat_outcomes[6] = 37;
  a.add(b);
  CHECK_TEST(a.checked[0] == 3 && a.checked[1] == 0 && a.checked[3] == 13 && a.repeated[0] == 0 &&
                 a.repeated[1] == 36 && a.repeated[2] == 23 && a.missing[0][1] == 7 && a.missing[1][0] == 7 &&
                 a.recovered[2][0] == 14 && a.missing[2][1] == 0 && b.missing[0][1] == 5 && b.checked[0] == 2 &&
                 a.repeat_outcomes[0] == 60 && a.repeat_outcomes[1] == 0 && a.repeat_outcomes[6] == 37,
             "Counts::add");
  static_assert(MessageGapDetector::OUTCOME_COUNT == 8, "the outcomes documented in METRICS.md");

  // every call is checked by its source, also of old, repeated, dropped or invalid identifiers
  MessageGapDetector checked;
  for (td::int32 id : {10, 11, 12, 11, 14, 13, 0, 5}) {
    checked.on_message(id, id == 14 ? DROPPED : INCOMING, 1.0);
  }
  checked.on_message(15, Source::SendSucceeded, 1.0);
  checked.on_message(16, Source::NewOutgoing, 1.0);
  checked.on_message(16, Source::NewOutgoing, 1.0);
  const auto &checked_counts = checked.get_counts().checked;
  CHECK_TEST(checked_counts[static_cast<int>(Source::NewIncoming)] == 7 &&
                 checked_counts[static_cast<int>(Source::Dropped)] == 1 &&
                 checked_counts[static_cast<int>(Source::SendSucceeded)] == 1 &&
                 checked_counts[static_cast<int>(Source::NewOutgoing)] == 2 && total_checked(checked) == 11,
             "%lld checked", static_cast<long long>(total_checked(checked)));
  // the source doesn't change the detection: 11 and 16 are repeated, 5 is older than the first message, and the drop of
  // 14 is open
  CHECK_TEST(checked.get_range_count() == 1 && repeated(checked, Phase::Normal) == 2, "%zu ranges, %lld repeated",
             checked.get_range_count(), static_cast<long long>(repeated(checked, Phase::Normal)));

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
    writer.declare("repeated", MetricsWriter::Type::Counter, "P");
    writer.declare("missing", MetricsWriter::Type::Counter, "M");
    writer.declare("recovered", MetricsWriter::Type::Counter, "R");
    writer.declare("outcomes", MetricsWriter::Type::Counter, "O");
    MessageGapDetector::write_counts(writer, "checked", "repeated", "missing", "recovered", "outcomes", labels, counts,
                                     need_zeros);
    return writer.finish();
  };
  MessageGapDetector::Counts counts;
  CHECK_TEST(write(counts, "bot=\"7\"", false).empty(), "series of a bot without messages");
  CHECK_TEST(
      write(counts, td::Slice(), true) ==
          "# HELP checked C\n# TYPE checked counter\n"
          "checked{source=\"send_succeeded\"} 0\nchecked{source=\"new_incoming\"} 0\n"
          "checked{source=\"new_outgoing\"} 0\nchecked{source=\"dropped\"} 0\n"
          "# HELP repeated P\n# TYPE repeated counter\n"
          "repeated{phase=\"normal\"} 0\nrepeated{phase=\"overlap\"} 0\nrepeated{phase=\"restart\"} 0\n"
          "# HELP missing M\n# TYPE missing counter\n"
          "missing{phase=\"normal\",cause=\"unseen\"} 0\nmissing{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"normal\",cause=\"outgoing_unconfirmed\"} 0\n"
          "missing{phase=\"overlap\",cause=\"unseen\"} 0\nmissing{phase=\"overlap\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"overlap\",cause=\"outgoing_unconfirmed\"} 0\n"
          "missing{phase=\"restart\",cause=\"unseen\"} 0\nmissing{phase=\"restart\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"restart\",cause=\"outgoing_unconfirmed\"} 0\n"
          "# HELP recovered R\n# TYPE recovered counter\n"
          "recovered{phase=\"normal\",cause=\"unseen\"} 0\nrecovered{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"normal\",cause=\"outgoing_unconfirmed\"} 0\n"
          "recovered{phase=\"overlap\",cause=\"unseen\"} 0\nrecovered{phase=\"overlap\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"overlap\",cause=\"outgoing_unconfirmed\"} 0\n"
          "recovered{phase=\"restart\",cause=\"unseen\"} 0\nrecovered{phase=\"restart\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"restart\",cause=\"outgoing_unconfirmed\"} 0\n"
          "# HELP outcomes O\n# TYPE outcomes counter\n"
          "outcomes{outcome=\"queued\"} 0\noutcomes{outcome=\"not_queued\"} 0\noutcomes{outcome=\"skipped\"} 0\n"
          "outcomes{outcome=\"deduplicated\"} 0\noutcomes{outcome=\"not_update\"} 0\n"
          "outcomes{outcome=\"dropped\"} 0\noutcomes{outcome=\"unknown\"} 0\n"
          "outcomes{outcome=\"already_queued\"} 0\n",
      "server totals without messages:\n%s", write(counts, td::Slice(), true).c_str());
  counts.checked[static_cast<int>(Source::NewIncoming)] = 1000;
  counts.checked[static_cast<int>(Source::SendSucceeded)] = 20;
  counts.checked[static_cast<int>(Source::NewOutgoing)] = 30;
  counts.repeated[static_cast<int>(Phase::Overlap)] = 40;
  counts.repeated[static_cast<int>(Phase::Restart)] = 50;
  counts.missing[static_cast<int>(Phase::Normal)][static_cast<int>(Cause::Unseen)] = 1;
  counts.recovered[static_cast<int>(Phase::Overlap)][static_cast<int>(Cause::Unseen)] = 4;
  counts.missing[static_cast<int>(Phase::Overlap)][static_cast<int>(Cause::RetiredDrop)] = 5;
  counts.missing[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::Unseen)] = 6;
  counts.recovered[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::Unseen)] = 7;
  counts.missing[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::RetiredDrop)] = 8;
  counts.recovered[static_cast<int>(Phase::Restart)][static_cast<int>(Cause::RetiredDrop)] = 9;
  counts.repeat_outcomes[static_cast<int>(Outcome::Queued)] = 2;
  counts.repeat_outcomes[static_cast<int>(Outcome::NotUpdate)] = 3;
  counts.repeat_outcomes[static_cast<int>(Outcome::Unknown)] = 12;
  auto bot_page = write(counts, "bot=\"7\"", false);
  CHECK_TEST(bot_page ==
                 "# HELP checked C\n# TYPE checked counter\nchecked{bot=\"7\",source=\"send_succeeded\"} 20\n"
                 "checked{bot=\"7\",source=\"new_incoming\"} 1000\nchecked{bot=\"7\",source=\"new_outgoing\"} 30\n"
                 "# HELP repeated P\n# TYPE repeated counter\n"
                 "repeated{bot=\"7\",phase=\"overlap\"} 40\nrepeated{bot=\"7\",phase=\"restart\"} 50\n"
                 "# HELP missing M\n# TYPE missing counter\n"
                 "missing{bot=\"7\",phase=\"normal\",cause=\"unseen\"} 1\n"
                 "missing{bot=\"7\",phase=\"overlap\",cause=\"retired_drop\"} 5\n"
                 "missing{bot=\"7\",phase=\"restart\",cause=\"unseen\"} 6\n"
                 "missing{bot=\"7\",phase=\"restart\",cause=\"retired_drop\"} 8\n"
                 "# HELP recovered R\n# TYPE recovered counter\n"
                 "recovered{bot=\"7\",phase=\"overlap\",cause=\"unseen\"} 4\n"
                 "recovered{bot=\"7\",phase=\"restart\",cause=\"unseen\"} 7\n"
                 "recovered{bot=\"7\",phase=\"restart\",cause=\"retired_drop\"} 9\n"
                 "# HELP outcomes O\n# TYPE outcomes counter\n"
                 "outcomes{bot=\"7\",outcome=\"queued\"} 2\noutcomes{bot=\"7\",outcome=\"not_update\"} 3\n"
                 "outcomes{bot=\"7\",outcome=\"unknown\"} 12\n",
             "series of a bot:\n%s", bot_page.c_str());
  auto server_page = write(counts, td::Slice(), true);
  CHECK_TEST(
      server_page ==
          "# HELP checked C\n# TYPE checked counter\n"
          "checked{source=\"send_succeeded\"} 20\nchecked{source=\"new_incoming\"} 1000\n"
          "checked{source=\"new_outgoing\"} 30\nchecked{source=\"dropped\"} 0\n"
          "# HELP repeated P\n# TYPE repeated counter\n"
          "repeated{phase=\"normal\"} 0\nrepeated{phase=\"overlap\"} 40\nrepeated{phase=\"restart\"} 50\n"
          "# HELP missing M\n# TYPE missing counter\n"
          "missing{phase=\"normal\",cause=\"unseen\"} 1\nmissing{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "missing{phase=\"normal\",cause=\"outgoing_unconfirmed\"} 0\n"
          "missing{phase=\"overlap\",cause=\"unseen\"} 0\nmissing{phase=\"overlap\",cause=\"retired_drop\"} 5\n"
          "missing{phase=\"overlap\",cause=\"outgoing_unconfirmed\"} 0\n"
          "missing{phase=\"restart\",cause=\"unseen\"} 6\nmissing{phase=\"restart\",cause=\"retired_drop\"} 8\n"
          "missing{phase=\"restart\",cause=\"outgoing_unconfirmed\"} 0\n"
          "# HELP recovered R\n# TYPE recovered counter\n"
          "recovered{phase=\"normal\",cause=\"unseen\"} 0\nrecovered{phase=\"normal\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"normal\",cause=\"outgoing_unconfirmed\"} 0\n"
          "recovered{phase=\"overlap\",cause=\"unseen\"} 4\nrecovered{phase=\"overlap\",cause=\"retired_drop\"} 0\n"
          "recovered{phase=\"overlap\",cause=\"outgoing_unconfirmed\"} 0\n"
          "recovered{phase=\"restart\",cause=\"unseen\"} 7\nrecovered{phase=\"restart\",cause=\"retired_drop\"} 9\n"
          "recovered{phase=\"restart\",cause=\"outgoing_unconfirmed\"} 0\n"
          "# HELP outcomes O\n# TYPE outcomes counter\n"
          "outcomes{outcome=\"queued\"} 2\noutcomes{outcome=\"not_queued\"} 0\noutcomes{outcome=\"skipped\"} 0\n"
          "outcomes{outcome=\"deduplicated\"} 0\noutcomes{outcome=\"not_update\"} 3\n"
          "outcomes{outcome=\"dropped\"} 0\noutcomes{outcome=\"unknown\"} 12\n"
          "outcomes{outcome=\"already_queued\"} 0\n",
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
    CHECK_TEST(lines[10] == "Bot 7 is missing 23 more messages in 2 more gaps: 1100-1110 1200-1211", "%s",
               lines[10].c_str());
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

  // the summary line lists at most MAX_LISTED_GAPS hidden ranges as compact pairs, a single message as its identifier
  static_assert(MessageGapDetector::MAX_LOGGED_GAPS == 10 && MessageGapDetector::MAX_LISTED_GAPS == 100,
                "the values documented in METRICS.md");
  result.gaps.clear();
  std::string expected_list;
  td::int64 hidden_count = 0;
  for (td::int64 i = 0; i < 113; i++) {
    MessageGapDetector::Gap gap;
    gap.from = 1000 + i * 10;
    gap.to = gap.from + i % 3;  // 1, 2 or 3 messages
    result.gaps.push_back(gap);
    if (i >= 10) {
      hidden_count += gap.to - gap.from + 1;
      if (i < 110) {
        expected_list += " " + std::to_string(gap.from);
        if (gap.to != gap.from) {
          expected_list += "-" + std::to_string(gap.to);
        }
      }
    }
  }
  lines = detector.get_log_lines(result, "7");
  auto expected = "Bot 7 is missing " + std::to_string(hidden_count) +
                  " more messages in 103 more gaps:" + expected_list + " and 3 more gaps";
  CHECK_TEST(lines.size() == 11 && lines.back() == expected, "%zu lines, the last one:\n%s\ninstead of\n%s",
             lines.size(), lines.back().c_str(), expected.c_str());
  CHECK_TEST(expected.find(": 1100-1101 1110-1112 1120 1130-1131 ") != std::string::npos, "%s", expected.c_str());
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
  // the numbers are for the reader: no test asserts elapsed time (round 3 review, F1); an accidental quadratic
  // algorithm wouldn't finish the 10-50 million calls
  return ns;
}

void test_message_gaps_performance() {
  std::printf("micro-benchmark of the detector of missing messages:\n");
  const td::int32 N = 50000000;
  MessageGapDetector in_order;
  measure("in order", N, [&] {
    for (td::int32 id = 1; id <= N; id++) {
      in_order.on_message(id, INCOMING, 1.0);
    }
  });
  MessageGapDetector with_clock;
  const td::int32 M = 10000000;
  measure("in order with td::Time::now()", M, [&] {
    for (td::int32 id = 1; id <= M; id++) {
      with_clock.on_message(id, INCOMING, td::Time::now());
    }
  });
  MessageGapDetector swapped;
  measure("pairs in reverse order, each opens and fills a gap", M, [&] {
    for (td::int32 id = 1; id + 1 <= M; id += 2) {
      swapped.on_message(id + 1, INCOMING, 1.0);
      swapped.on_message(id, INCOMING, 1.0);
    }
  });
  MessageGapDetector duplicates;
  measure("each message from both instances", M, [&] {
    for (td::int32 id = 1; id <= M / 2; id++) {
      duplicates.on_message(id, INCOMING, 1.0);
      duplicates.on_message(id, INCOMING, 1.0);
    }
  });
  MessageGapDetector lookup;
  for (td::int32 id = 1; id < 2050; id += 2) {
    lookup.on_message(id, INCOMING, 1.0);
  }
  measure("a duplicate with 1024 open gaps", M, [&] {
    for (td::int32 i = 0; i < M; i++) {
      lookup.on_message(1025, INCOMING, 1.0);
    }
  });
  const td::int32 R = 200;
  measure("1024 gaps filled from the lowest, the worst case", static_cast<td::int64>(R) * 2048, [&] {
    for (td::int32 r = 0; r < R; r++) {
      MessageGapDetector detector;
      for (td::int32 id = 1; id < 2050; id += 2) {
        detector.on_message(id, INCOMING, 1.0);
      }
      for (td::int32 id = 2; id < 2050; id += 2) {
        detector.on_message(id, INCOMING, 1.0);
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

bool has_in_order(const std::string &text, const std::vector<std::string> &parts) {
  std::size_t pos = 0;
  for (auto &part : parts) {
    pos = text.find(part, pos);
    if (pos == std::string::npos) {
      return false;
    }
    pos++;
  }
  return !text.empty();
}

std::size_t count_substrings(const std::string &text, const std::string &part) {
  std::size_t result = 0;
  for (auto pos = text.find(part); pos != std::string::npos; pos = text.find(part, pos + 1)) {
    result++;
  }
  return result;
}

// the detector gets every server message of the common box from the gate of Client::on_update, and the phase from all
// transitions of ClientManager, and every repeated new message gets one outcome; offline only the messages of the fake
// DC of test/restart/repeated_message_test.py reach a TDLib instance, so the other paths are checked in the sources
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
      has_in_order(on_update,
                   {"pending_updates_.push_back", "if (is_update_buffering_ && is_dropped_by_retirement(*result)) {",
                    "pending_updates_.push_back", "return;",
                    "bool is_dropped = is_retired_ && is_dropped_by_retirement(*result);",
                    "auto repeat_mark = track_message_id(*result, is_dropped);", "if (is_dropped) {",
                    "retired_dropped_update_counts_[result->get_id()]++;", "return;", "switch (result->get_id())",
                    "case td_api::updateNewMessage::ID: {",
                    "add_new_message(std::move(update->message_), false, repeat_mark);", "break;"}),
      "Client::on_update keeps other updates between the cut and the commit than those, which the commit gives to the "
      "new instance, so that an answer of TDLib is handled before the updates, which it needs, or doesn't pass every "
      "update to track_message_id at the gate of the old instance, or doesn't pass the repeat mark of a new message");
  auto track = get_function_source(client,
                                   "Client::RepeatMark Client::track_message_id(const td_api::Object &update, bool "
                                   "is_dropped) {");
  // the hook is compared exactly: a changed hook must be checked by a live run, whose criterion "the detector of missing
  // messages received the private messages" passes, and by the offline server test of repeated messages
  // (test/restart/repeated_message_test.py), and then copied here
  static const char TRACK_MESSAGE_ID_SOURCE[] = R"(
Client::RepeatMark Client::track_message_id(const td_api::Object &update, bool is_dropped) {
  const td_api::message *message;
  auto source = MessageGapDetector::Source::SendSucceeded;
  switch (update.get_id()) {
    case td_api::updateNewMessage::ID:
      message = static_cast<const td_api::updateNewMessage &>(update).message_.get();
      source = MessageGapDetector::Source::NewIncoming;
      break;
    case td_api::updateMessageSendSucceeded::ID:
      message = static_cast<const td_api::updateMessageSendSucceeded &>(update).message_.get();
      break;
    default:
      return RepeatMark::None;
  }
  if (message == nullptr || message->sending_state_ != nullptr) {
    return RepeatMark::None;
  }
  if (is_dropped) {
    source = MessageGapDetector::Source::Dropped;
  } else if (source == MessageGapDetector::Source::NewIncoming && message->is_outgoing_) {
    source = MessageGapDetector::Source::NewOutgoing;
  }
  auto message_id = get_common_box_message_id(message->chat_id_, message->id_);
  if (message_id == 0) {
    return RepeatMark::None;
  }
  auto now = td::Time::now();
  auto result = metrics_->on_common_box_message(message_id, source, instance_number_, now);
  // during the overlap of a hot handover each message is usually received by both instances
  bool is_repeat = result.is_repeated && result.phase != MessageGapDetector::Phase::Overlap;
  if (!is_repeat && !result.is_recovered) {
    return RepeatMark::None;
  }
  td::int64 suppressed_count = 0;
  bool need_log = metrics_->allow_message_anomaly_line(now, suppressed_count);
  if (need_log) {
    LOG(WARNING) << (is_repeat
                         ? MessageGapDetector::get_repeat_line(get_bot_label(), message_id, source,
                                                               message->is_outgoing_, instance_number_, is_retired_,
                                                               result, now, suppressed_count)
                         : MessageGapDetector::get_recovered_line(get_bot_label(), message_id, source, instance_number_,
                                                                  is_retired_, result, now, suppressed_count));
  }
  if (!is_repeat) {
    return RepeatMark::None;
  }
  auto repeat_mark = need_log ? RepeatMark::Logged : RepeatMark::Counted;
  switch (source) {
    case MessageGapDetector::Source::SendSucceeded:
      on_repeated_message_outcome(message_id, repeat_mark, MessageGapDetector::RepeatOutcome::NotUpdate, td::Slice(),
                                  0);
      return RepeatMark::None;
    case MessageGapDetector::Source::Dropped:
      on_repeated_message_outcome(message_id, repeat_mark, MessageGapDetector::RepeatOutcome::Dropped, td::Slice(), 0);
      return RepeatMark::None;
    default:
      // the outcome is known, when the message is handled by process_new_message_queue
      return repeat_mark;
  })";
  CHECK_TEST(track == TRACK_MESSAGE_ID_SOURCE, "Client::track_message_id: %s",
             track.empty() ? "not found" : "changed; check it by a live run and copy it into handover_test.cpp");
  // the predicate of the common message box, which the detector and the guard of process_new_message_queue share
  static const char COMMON_BOX_SOURCE[] = R"(
td::int32 Client::get_common_box_message_id(int64 chat_id, int64 message_id) const {
  auto client_message_id = as_client_message_id_unchecked(message_id);
  if (client_message_id <= 0) {
    return 0;  // not a server message
  }
  auto chat_info = get_chat(chat_id);
  if (chat_info == nullptr ||
      (chat_info->type != ChatInfo::Type::Private && chat_info->type != ChatInfo::Type::Group)) {
    // supergroups and channels have their own message boxes; secret chats have no server messages
    return 0;
  }
  return client_message_id;)";
  auto common_box = get_function_source(client, "td::int32 Client::get_common_box_message_id(");
  CHECK_TEST(common_box == COMMON_BOX_SOURCE, "Client::get_common_box_message_id: %s",
             common_box.empty() ? "not found" : "changed");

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
                             "\"tgbotapi_repeated_messages_total\",",
                             "\"tgbotapi_missing_messages_total\", \"tgbotapi_recovered_messages_total\",",
                             "\"tgbotapi_repeated_message_outcomes_total\", td::Slice(), message_gaps, true);"}),
      "the server totals of missing messages don't include removed bots or zeros");
  CHECK_TEST(has_in_order(get_function_source(bot_metrics,
                                              "void BotMetrics::write_metrics(MetricsWriter &writer, td::Slice "
                                              "bot_label, double cpu_sampling_period) const {"),
                          {"MessageGapDetector::write_counts(",
                           "writer, \"tgbotapi_bot_checked_messages_total\", \"tgbotapi_bot_repeated_messages_total\",",
                           "\"tgbotapi_bot_missing_messages_total\", \"tgbotapi_bot_recovered_messages_total\",",
                           "\"tgbotapi_bot_repeated_message_outcomes_total\", bot_label, message_gaps_.get_counts(), "
                           "false);"}),
             "the series of a bot of missing messages aren't written");

  // the log tag of the Client and its TDLib instance: the bot and the number of the instance
  CHECK_TEST(
      has_in_order(get_function_source(client, "void Client::start_up() {"),
                   {"bot_token_id_ = bot_token_.substr(0, colon_pos);", "instance_number_ = metrics_->add_instance();",
                    "set_context(context);", "set_tag(PSTRING() << bot_token_id_ << '.' << instance_number_);",
                    "td_client_ = td::create_actor_on_scheduler<td::ClientActor>("}),
      "the log tag isn't \"<bot id>.<instance number>\" before the creation of the TDLib instance");
  CHECK_TEST(client.find("set_tag(") == client.rfind("set_tag("), "the log tag is set more than once");

  // every repeated new message gets one outcome, when it is handled or dropped at the close of the instance
  auto queue = get_function_source(client, "void Client::process_new_message_queue(int64 chat_id, int state) {");
  CHECK_TEST(has_in_order(queue, {"if (logging_out_ || closing_) {",
                                  "for (; !queue.queue_.empty(); queue.queue_.pop()) {",
                                  "if (message.repeat_mark_ != RepeatMark::None) {",
                                  "RepeatOutcome::Unknown",
                                  "new_message_queues_.erase(chat_id);",
                                  "return;",
                                  "while (!queue.queue_.empty()) {",
                                  "auto repeat_mark = queue.queue_.front().repeat_mark_;",
                                  "queue.queue_.pop();",
                                  "td::Slice skip_reason(\"another filter\");",
                                  "if (need_skip_update_message(chat_id, message_info, is_edited, &skip_reason)) {",
                                  "if (repeat_mark != RepeatMark::None) {",
                                  "RepeatOutcome::Skipped, skip_reason, 0);",
                                  "continue;",
                                  "update_type == UpdateType::Message ? get_common_box_message_id(chat_id, "
                                  "message_info->id) : 0;",
                                  "bool is_already_queued = common_box_message_id != 0 && "
                                  "metrics_->is_message_queued(common_box_message_id);",
                                  "dedup_->is_duplicate(",
                                  "td::Time::now(),", "!is_already_queued && !is_version_queued)) {",
                                  "if (repeat_mark != RepeatMark::None) {",
                                  "RepeatOutcome::Deduplicated, td::Slice(), 0);",
                                  "continue;",
                                  "if (is_already_queued) {",
                                  "on_already_queued_message(common_box_message_id, repeat_mark);",
                                  "continue;",
                                  "auto update_id = add_message_update(update_type, message_info, chat_id);",
                                  "if (common_box_message_id != 0 && update_id != 0) {",
                                  "metrics_->set_message_queued(common_box_message_id);",
                                  "if (repeat_mark != RepeatMark::None) {",
                                  "update_id != 0 ? MessageGapDetector::RepeatOutcome::Queued",
                                  ": MessageGapDetector::RepeatOutcome::NotQueued,",
                                  "td::Slice(), update_id);",
                                  "new_message_queues_.erase(chat_id);"}),
             "Client::process_new_message_queue doesn't give every repeated new message one outcome");
  CHECK_TEST(has_in_order(get_function_source(client,
                                              "void Client::add_new_message(object_ptr<td_api::message> "
                                              "&&message, bool is_edited, RepeatMark repeat_mark) {"),
                          {"if (message->sending_state_ != nullptr) {", "return;",
                           "queue_.emplace(create_message(std::move(message)), is_edited, repeat_mark);",
                           "process_new_message_queue(chat_id, 0);"}),
             "Client::add_new_message doesn't keep the repeat mark");
  CHECK_TEST(
      has_in_order(get_function_source(client, "td::int64 Client::add_update_impl("),
                   {"if (((allowed_update_types_ >> static_cast<int32>(update_type)) & 1) == 0) {",
                    "UpdateResult::Filtered);", "return 0;", "JSON buffer overflow", "return 0;", "if (r_id.is_ok()) {",
                    "UpdateResult::Queued);", "return id.value();", "UpdateResult::Failed);", "return 0;"}),
      "Client::add_update_impl doesn't return the identifier of the update");
  CHECK_TEST(has_in_order(get_function_source(client, "td::int64 Client::add_message_update("),
                          {"return add_update(update_type, JsonMessage("}),
             "Client::add_message_update doesn't return the identifier of the update");
  CHECK_TEST(has_in_order(get_function_source(client, "void Client::on_repeated_message_outcome("),
                          {"CHECK(repeat_mark != RepeatMark::None);", "metrics_->on_repeated_message_outcome(outcome);",
                           "if (repeat_mark == RepeatMark::Logged) {",
                           "LOG(WARNING) << MessageGapDetector::get_outcome_line(get_bot_label(),"}),
             "the outcome of a repeat isn't counted or logged");
  // need_skip_update_message names the reason, for which it skips a message: "outgoing" only for an outgoing message,
  // whose content isn't let through, and "older than a day" only for the date; every other return is another filter
  auto need_skip = get_function_source(client,
                                       "bool Client::need_skip_update_message(int64 chat_id, const MessageInfo "
                                       "*message_info, bool is_edited,");
  CHECK_TEST(has_in_order(need_skip, {"if (message_info->is_outgoing && chat_id != 0) {", "// don't skip", "break;",
                                      "default:", "if (skip_reason != nullptr) {",
                                      "*skip_reason = td::Slice(\"outgoing\");", "return true;",
                                      "if (message_date <= get_unix_time() - 86400) {", "if (skip_reason != nullptr) {",
                                      "*skip_reason = td::Slice(\"older than a day\");", "return true;"}) &&
                 count_substrings(need_skip, "*skip_reason = ") == 2,
             "the skip reason of a repeated message doesn't follow need_skip_update_message");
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

// the old instance handles messages of all chats since the switch, so the deduplication of messages must not depend on
// the type of the chat, and the log line of its close has the counts of the updates, which it dropped, by type
void test_dedup_calls(const char *client_source_path) {
  auto client = read(client_source_path);
  auto queue = get_function_source(client, "void Client::process_new_message_queue(int64 chat_id, int state) {");
  CHECK_TEST(has_in_order(queue, {"if (need_skip_update_message(chat_id, message_info, is_edited, &skip_reason)) {",
                                  "get_message_dedup_key(chat_id, message_info->id, message_info->edit_date, "
                                  "message_info->content->get_id());",
                                  "if (need_deduplicate_update(update_type) &&",
                                  "dedup_->is_duplicate(dedup_instance_id_, get_dedup_key(),", "continue;",
                                  "add_message_update(update_type, message_info, chat_id);"}),
             "Client::process_new_message_queue doesn't deduplicate messages of all chats");
  CHECK_TEST(queue.find("Supergroup && need_deduplicate_update") == std::string::npos,
             "the deduplication of messages depends on the type of the chat");
  auto dropped =
      get_function_source(client, "bool Client::is_dropped_by_retirement(const td_api::Object &update) const {");
  CHECK_TEST(has_in_order(dropped, {"switch (get_retired_update_action(update.get_id())) {",
                                    "case RetiredUpdateAction::Handle:", "return false;",
                                    "case RetiredUpdateAction::Drop:", "return true;"}) &&
                 dropped.find("get_chat(") == std::string::npos,
             "Client::is_dropped_by_retirement: %s", dropped.empty() ? "not found" : "changed");
  // HandoverDedup starts in Preparing, before anything is handed over, and is reset, when the handover is cancelled
  // (report RC2, I5 and 4.7; the mutation guard_from_commit of the model)
  CHECK_TEST(has_in_order(get_function_source(client, "void Client::prepare_hot_restart(int64 session_count) {"),
                          {"is_hot_restart_ = true;", "if (dedup_ != nullptr) {", "dedup_->start();",
                           "if (session_count < 2) {"}),
             "HandoverDedup doesn't start, when the hot handover is prepared");
  auto commit = get_function_source(client, "void Client::on_restart_database_copied(");
  CHECK_TEST(!commit.empty() && commit.find("dedup_->start()") == std::string::npos,
             "HandoverDedup starts again at the commit");
  CHECK_TEST(has_in_order(get_function_source(client, "void Client::cancel_restart("),
                          {"if (is_hot_restart_) {", "is_hot_restart_ = false;", "dedup_->cancel(dedup_instance_id_);"}),
             "a cancelled hot handover doesn't reset HandoverDedup");
  CHECK_TEST(has_in_order(get_function_source(client, "void Client::restart(double drain_timeout,"),
                          {"if (!can_restart()) {", "is_hot_restart_ = false;", "dedup_->cancel(dedup_instance_id_);",
                           "return promise.set_error("}),
             "a hot handover, which can't start, doesn't reset HandoverDedup");
  CHECK_TEST(has_in_order(get_function_source(client, "void Client::close_retired("),
                          {"Close retired TDLib instance of bot ",
                           "get_retired_drop_description(retired_dropped_update_counts_) << \", \"",
                           "retired_forwarded_update_count_ << \" forwarded, \"", " duplicates skipped\";"}),
             "the log line of the close of the old instance doesn't have the counts of dropped updates by type");
}

// the main session #0 is handed over at the cut by facts (report RC2, 4.3 and 4.7; td-patch 0008): with session
// continuation the key step of td-patch 0004 is skipped; the preparation, during which nothing is delayed and the bot
// gets its updates as usual, sets xfirst_main_session and ends only after xfirst_main_session_idle received after its
// answer, and only then the ClientManager delays getUpdates and the Client pauses the delivery; the cut releases #0 with xrelease_first_main_session and saves
// and copies the database only after its answer, when the session is published for the next instance; a cancel resets
// xfirst_main_session, so that a new #0 of the instance continues the released one; every start resets it, because the
// database of the next instance is a copy, in which #0 was excluded
void test_first_session_calls(const char *client_source_path) {
  std::string client_path = client_source_path;
  auto slash = client_path.find_last_of("/\\");
  auto dir = slash == std::string::npos ? std::string() : client_path.substr(0, slash + 1);
  auto client = read(client_path);
  auto manager = read(dir + "ClientManager.cpp");
  struct Call {
    const char *function;
    std::vector<std::string> parts;
    const char *error;
  };
  std::vector<Call> calls = {
      {"void Client::prepare_hot_restart(int64 session_count) {",
       {"if (session_count < 0 && is_session_continuation_enabled()) {",
        "return cancel_restart(RestartFailReason::Other, \"session_count wasn't received\");",
        "if (session_count < 2) {", "if (is_session_continuation_enabled()) {",
        "\"Skip temporary key for the next TDLib instance of bot \"",
        "\": the next instance continues the first main session\"",
        "metrics_->on_handover_key_step(BotMetrics::KeyStepResult::Skipped);",
        "return prepare_first_session_handover();", "\"xprepare_successor_key\""},
       "the key step isn't skipped with a line and the result skipped, when the next instance continues the main "
       "session #0"},
      {"void Client::prepare_restart(td::Promise<td::Unit> promise) {",
       {"is_hot_restart_ = false;", "is_first_session_handover_ = false;"},
       "a new restart keeps the handover of #0 of the previous one"},
      {"void Client::prepare_first_session_handover() {",
       {"is_first_session_handover_ = true;", "is_first_session_requested_ = false;", "is_first_session_idle_ = false;",
        "is_relay_clean_ = false;", "restart_deadline_ = td::Time::now() + parameters_->tdlib_restart_drain_timeout_;",
        "set_timeout_at(restart_deadline_);", "\"xfirst_main_session\"",
        "make_object<td_api::optionValueBoolean>(true)", "&Client::on_first_session_excluded",
        "\"failed to exclude the first main session: \""},
       "the preparation doesn't exclude the main session #0"},
      // the state Preparing, which cancels the restart at a close of the instance, is kept until restart()
      {"void Client::check_restart() {",
       {"if (restart_state_ == RestartState::Preparing) {",
        "if (is_first_session_handover_ && is_first_session_idle_ && is_relay_clean_) {", "cancel_timeout();",
        "return restart_promise_.set_value(td::Unit());", "if (td::Time::now() < restart_deadline_) {",
        "return prepare_hot_restart(-1);", "if (is_first_session_handover_) {",
        "return cancel_restart(RestartFailReason::DrainTimeout,",
        "\"the first main session didn't finish its queries in time\"",
        "\"the relay of updates didn't reach its clean point in time\"",
        "case RestartState::Pausing:", "long_poll_wakeup(true);"},
       "the preparation ends without the facts, that #0 is idle and the relay reached its clean point, or the long "
       "poll "
       "is woken before it"},
      {"void Client::restart(double drain_timeout,",
       {"if (is_first_session_handover_ && restart_state_ == RestartState::Preparing) {",
        "restart_state_ = RestartState::None;", "if (!can_restart()) {", "is_first_session_handover_ = false;",
        "reset_hot_restart_options(false);", "restart_state_ = RestartState::Pausing;", "&WebhookActor::pause",
        "check_restart();"},
       "the pause doesn't take the prepared state over, or doesn't reset it, when the bot can't be restarted"},
      {"bool Client::can_finish_restart_pause() const {",
       {"(!is_first_session_handover_ || (is_first_session_idle_ && is_relay_clean_));"},
       "the pause doesn't check the facts, that #0 is idle and the relay reached its clean point"},
      {"void Client::on_first_session_excluded(",
       {"if (restart_generation != restart_generation_ || restart_state_ != RestartState::Preparing) {", "return;",
        "is_first_session_requested_ = true;"},
       "the answer to xfirst_main_session isn't awaited"},
      {"void Client::on_update(object_ptr<td_api::Object> result) {",
       {"name == \"xfirst_main_session_idle\" && restart_state_ == RestartState::Preparing &&",
        "is_first_session_requested_", "->value_", "is_first_session_idle_ = true;", "check_restart();"},
       "xfirst_main_session_idle doesn't end the preparation, or ends it before the answer to xfirst_main_session"},
      {"void Client::on_restart_retired(",
       {"is_update_buffering_ = true;", "if (is_first_session_handover_) {", "return do_send_request(",
        "\"xrelease_first_main_session\"", "&Client::on_first_session_released",
        "\"failed to release the first main session: \"", "save_restart_database();"},
       "the cut doesn't wait for the answer to xrelease_first_main_session before the database is saved"},
      {"void Client::on_first_session_released(",
       {"restart_state_ != RestartState::Retiring", "return;", "save_restart_database();"},
       "the database isn't saved after the release of #0"},
      {"void Client::reset_hot_restart_options(bool need_reset_retirement) {",
       {"reset_option(\"xprepare_successor_key\");", "reset_option(\"xfirst_main_session\");"},
       "a cancel doesn't reset xfirst_main_session"},
      {"void Client::cancel_restart(",
       {"if (is_hot_restart_) {", "is_hot_restart_ = false;", "is_first_session_handover_ = false;",
        "reset_hot_restart_options("},
       "a cancel keeps the handover of #0"},
      {"void Client::on_update_authorization_state() {",
       {"set_handover_option(\"xfirst_main_session\", false);", "setTdlibParameters"},
       "xfirst_main_session isn't reset at every start before setTdlibParameters"},
      {"void Client::on_successor_failed() {",
       {"if (!is_first_session_handover_ || td_client_.empty() || closing_ || logging_out_) {", "return;",
        "\"Send queries to the first main session of the old TDLib instance of bot \"",
        "\"xfirst_main_session\", make_object<td_api::optionValueEmpty>()"},
       "the old instance doesn't get #0 back, when the new instance failed to start twice (4.8, row 7)"},
      // E1: the next instance saves its update state only after it was authorized, when no second attempt can come
      {"void Client::on_update_authorization_state() {",
       {"was_authorized_ = true;", "if (is_successor_) {", "\"xsuccessor_authorized\"",
        "make_object<td_api::optionValueBoolean>(true)", "if (is_predecessor_closed_ && is_successor_) {",
        "finish_successor_start();"},
       "the next instance doesn't report its authorization to TDLib (4.8, rows 5 and 6)"},
  };
  for (auto &call : calls) {
    auto source = get_function_source(client, call.function);
    CHECK_TEST(has_in_order(source, call.parts), "%s %s: %s", call.function, source.empty() ? "not found" : "changed",
               call.error);
  }
  // the double failure of the new instance gives #0 back to the old one (report RC2, 4.8, row 7)
  auto closed = get_function_source(manager, "void ClientManager::hangup_shared() {");
  CHECK_TEST(has_in_order(closed, {"\"Create the new TDLib instance of bot \"", "create_client_actor(id);",
                                   "count_failed_restart(info, RestartFailReason::SuccessorFailed);",
                                   "if (!close_flag_ && !info->is_client_authorized_) {",
                                   "send_closure(info->old_client_, &Client::on_successor_failed);"}),
             "ClientManager doesn't give #0 back to the old instance after the second failure of the new one");
  // the commit is reached only through the saved database, which follows the release
  auto retired = get_function_source(client, "void Client::on_restart_retired(");
  CHECK_TEST(retired.find("save_restart_database();") != std::string::npos &&
                 retired.find("save_restart_database();") == retired.rfind("save_restart_database();") &&
                 retired.find("make_object<td_api::setDatabaseEncryptionKey>()") == std::string::npos,
             "Client::on_restart_retired saves the database also before the release of #0");
}

// the guard of process_new_message_queue: a common-box message is queued as a message update at most once, while the
// first receipt of its identifier is remembered; the bit is stored in the 16-byte first receipt
void test_message_queued_bit() {
  auto same_receipt = [](const MessageGapDetector::MessageResult &r, Source source, td::int32 instance, double time) {
    return r.is_repeated && r.has_first_receipt && r.first_receipt.source == source &&
           r.first_receipt.instance == instance && r.first_receipt.time == time;
  };
  MessageGapDetector detector;
  CHECK_TEST(!detector.is_queued(1000), "queued before the first message");
  detector.set_queued(1000);  // no first receipts yet: nothing is remembered
  CHECK_TEST(!detector.is_queued(1000) && detector.get_first_receipt_memory() == 0, "set before the first message");
  detector.on_message(1000, INCOMING, 1.0, 1);  // the baseline is 999
  detector.on_message(1001, Source::NewOutgoing, 2.0, 1000);
  CHECK_TEST(!detector.is_queued(1000) && !detector.is_queued(1001), "received, but not queued");
  CHECK_TEST(!detector.is_queued(999) && !detector.is_queued(1002) && !detector.is_queued(0) && !detector.is_queued(-1),
             "unknown identifiers");
  detector.set_queued(1001);
  CHECK_TEST(detector.is_queued(1001) && !detector.is_queued(1000), "queued 1001");
  // the bit doesn't change the first receipt, also of an instance with a big number
  CHECK_TEST(same_receipt(detector.on_message(1001, INCOMING, 3.0, 2), Source::NewOutgoing, 1000, 2.0),
             "the first receipt of a queued message");
  CHECK_TEST(detector.is_queued(1001), "a repeat cleared the bit");
  detector.set_queued(1001);
  CHECK_TEST(detector.is_queued(1001), "set twice");
  // a message before the baseline or above the highest one is never queued
  detector.set_queued(999);
  detector.set_queued(1005);
  CHECK_TEST(!detector.is_queued(999) && !detector.is_queued(1005), "set outside of the received identifiers");
  CHECK_TEST(detector.get_first_receipt_memory() == 16384, "%zu bytes of first receipts",
             detector.get_first_receipt_memory());
  // a late message of an open range gets the bit too
  detector.on_message(1004, INCOMING, 4.0, 1);  // 1002-1003 are open
  detector.set_queued(1003);
  CHECK_TEST(!detector.is_queued(1003), "set for an open identifier");
  detector.on_message(1003, INCOMING, 5.0, 2);
  detector.set_queued(1003);
  CHECK_TEST(detector.is_queued(1003) && !detector.is_queued(1002), "a late message");

  // after 1024 newer identifiers the entry belongs to a newer identifier: the guard fails open
  MessageGapDetector window;
  for (td::int32 id = 1; id <= 1024; id++) {
    window.on_message(id, INCOMING, 1.0, 1);
    window.set_queued(id);
  }
  CHECK_TEST(window.is_queued(1) && window.is_queued(1024), "1024 queued identifiers");
  window.on_message(1025, INCOMING, 2.0, 1);
  CHECK_TEST(!window.is_queued(1) && window.is_queued(2) && !window.is_queued(1025), "the entry of 1 after 1025");
  window.set_queued(1);  // 1024 below the highest identifier: its entry is the one of 1025
  CHECK_TEST(!window.is_queued(1) && !window.is_queued(1025), "set for an identifier 1024 below the highest one");
  // an entry, which a newer identifier took, isn't queued for the old identifier, even if the newer one isn't received
  MessageGapDetector gap;
  gap.on_message(10, INCOMING, 1.0, 1);
  gap.set_queued(10);
  gap.on_message(10 + 1024 + 5, INCOMING, 2.0, 1);  // 11-1038 are open; the entry of 10 is still 10, but too old
  CHECK_TEST(!gap.is_queued(10), "an identifier, which is 1024 or more below the highest one");
  gap.on_message(1034, INCOMING, 3.0, 1);  // the entry of 10 now belongs to 1034
  gap.set_queued(1034);
  CHECK_TEST(gap.is_queued(1034) && !gap.is_queued(10), "an overwritten entry");
}

// the call order of process_new_message_queue with the real HandoverDedup and detector: the queued bit, dedup, which
// doesn't remember a copy with the bit, the guard, queue, set
struct QueueSimulation {
  HandoverDedup dedup;
  MessageGapDetector detector;
  td::int32 a = 0;  // the instances
  td::int32 b = 0;
  int queued = 0;
  int already_queued = 0;
  int deduplicated = 0;
  int queued_edits = 0;
  bool guard_first = false;      // a mutation: the guard before HandoverDedup
  bool remember_queued = false;  // a mutation of stage 4: HandoverDedup remembers a copy, which the guard skips

  QueueSimulation() {
    a = dedup.add_instance();
    b = dedup.add_instance();
  }

  // a message update; is_edit: an update of the type "edited_message", which the guard doesn't check
  void receive(td::int32 instance, td::int32 message_id, double now, td::int32 edit_date = 0, bool is_edit = false) {
    if (!is_edit) {
      detector.on_message(message_id, INCOMING, now, instance);
    }
    auto key = telegram_bot_api::get_message_dedup_key(123456789, static_cast<td::int64>(message_id) << 20, edit_date,
                                                       td_api::messageText::ID);
    bool is_already_queued = !is_edit && detector.is_queued(message_id);
    if (guard_first && is_already_queued) {
      already_queued++;
      return;
    }
    if (dedup.is_active() && dedup.is_duplicate(instance, key, now, !is_already_queued || remember_queued)) {
      deduplicated++;
      return;
    }
    if (!guard_first && is_already_queued) {
      already_queued++;
      return;
    }
    if (is_edit) {
      queued_edits++;
      return;
    }
    queued++;
    detector.set_queued(message_id);
  }
};

void test_queue_once_orders() {
  // orders of the copies of message 31 during the overlap of a hot handover; before the guard AA, AAB, ABA and BAA
  // queued it twice; HandoverDedup decides and counts as before
  struct Order {
    const char *name;
    const char *instances;
    int deduplicated;
  };
  const Order orders[] = {{"AA", "AA", 0},   {"AAB", "AAB", 1}, {"ABA", "ABA", 1},
                          {"BAA", "BAA", 1}, {"AB", "AB", 1},   {"BA", "BA", 1}};
  for (auto &order : orders) {
    for (bool guard_first : {false, true}) {
      QueueSimulation sim;
      sim.guard_first = guard_first;
      sim.receive(sim.a, 30, 0.5);  // the baseline
      sim.dedup.start();
      double now = 1.0;
      for (const char *c = order.instances; *c != '\0'; c++) {
        sim.receive(*c == 'A' ? sim.a : sim.b, 31, now);
        now += 0.01;
      }
      int copies = static_cast<int>(std::string(order.instances).size());
      if (!guard_first) {
        CHECK_TEST(sim.queued == 2 && sim.already_queued == copies - 1 - order.deduplicated &&
                       sim.deduplicated == order.deduplicated && sim.dedup.get_skipped_count() == order.deduplicated,
                   "%s: %d queued (with 30), %d already queued, %d deduplicated, %lld skipped by HandoverDedup",
                   order.name, sim.queued, sim.already_queued, sim.deduplicated,
                   static_cast<long long>(sim.dedup.get_skipped_count()));
      } else if (order.deduplicated != 0) {
        // the mutation changes the decisions and the counts of HandoverDedup
        CHECK_TEST(sim.dedup.get_skipped_count() != order.deduplicated, "%s: the guard before HandoverDedup",
                   order.name);
      }
    }
  }
  // the edit of a message, which the guard skipped in the other instance: A queued message 31, B received it from
  // getDifference after the user edited it, which the guard skipped, and A receives the edit as edited_message with
  // the same key; it must be queued (it was lost, when HandoverDedup remembered B's skipped copy)
  for (bool remember_queued : {false, true}) {
    QueueSimulation edit;
    edit.remember_queued = remember_queued;
    edit.receive(edit.a, 30, 0.5);  // the baseline
    edit.dedup.start();
    edit.receive(edit.a, 31, 1.0);
    edit.receive(edit.b, 31, 1.1, 1700000100);
    edit.receive(edit.a, 31, 1.2, 1700000100, true);
    if (!remember_queued) {
      CHECK_TEST(
          edit.queued == 2 && edit.already_queued == 1 && edit.queued_edits == 1 && edit.deduplicated == 0 &&
              edit.dedup.get_skipped_count() == 0,
          "the edit of a message, whose copy the guard skipped: %d queued, %d already, %d edits, %d deduplicated",
          edit.queued, edit.already_queued, edit.queued_edits, edit.deduplicated);
    } else {
      CHECK_TEST(edit.queued_edits == 0 && edit.deduplicated == 1, "the mutation loses the edit");
    }
  }
  // the edit from the other instance: B's copy of the edit is skipped as a copy of A's edit as before
  QueueSimulation edit2;
  edit2.receive(edit2.a, 30, 0.5);
  edit2.dedup.start();
  edit2.receive(edit2.a, 32, 1.0);
  edit2.receive(edit2.a, 32, 1.1, 1700000200, true);
  edit2.receive(edit2.b, 32, 1.2, 1700000200, true);
  edit2.receive(edit2.b, 32, 1.3);
  CHECK_TEST(edit2.queued == 2 && edit2.queued_edits == 1 && edit2.deduplicated == 2 && edit2.already_queued == 0,
             "an edit, which both instances receive: %d queued, %d edits, %d deduplicated, %d already", edit2.queued,
             edit2.queued_edits, edit2.deduplicated, edit2.already_queued);

  // without a hot handover: a repeat by the next instance of a cold restart, and two copies in one instance
  QueueSimulation cold;
  cold.receive(1, 40, 1.0);
  cold.receive(1, 41, 1.1);
  cold.receive(1, 41, 1.2);
  cold.receive(2, 40, 70.0);
  CHECK_TEST(cold.queued == 2 && cold.already_queued == 2 && cold.deduplicated == 0, "cold: %d queued, %d already",
             cold.queued, cold.already_queued);
  // a message, which wasn't queued the first time (allowed_updates, a failed push, a drop while closing), is queued by
  // its next copy
  QueueSimulation filtered;
  filtered.detector.on_message(50, INCOMING, 1.0, 1);  // received, not queued
  filtered.receive(1, 50, 2.0);
  CHECK_TEST(filtered.queued == 1 && filtered.already_queued == 0, "a copy of a message, which wasn't queued");
}

// the last queued queries and poll states, which HandoverDedup remembers for all instances of the bot
void test_query_ring() {
  using Kind = HandoverDedup::QueryKind;
  static_assert(HandoverDedup::QUERY_RING_SIZE == 4096 && HandoverDedup::MAX_POLL_STATES == 4096 &&
                    HandoverDedup::QUERY_KEEP_TIME == 120.0,
                "the values documented in RESTARTS.md");
  HandoverDedup dedup;
  CHECK_TEST(!dedup.is_query_queued(Kind::CallbackQuery, 1) && dedup.get_query_count() == 0, "an unknown query");
  dedup.on_query_queued(Kind::CallbackQuery, 1, 1.0);
  CHECK_TEST(dedup.is_query_queued(Kind::CallbackQuery, 1), "a queued query");
  // independent of the instance, of the overlap and of the deduplication of updates
  CHECK_TEST(!dedup.is_active() && dedup.size() == 0, "the ring doesn't activate HandoverDedup");
  // kinds are kept apart
  for (auto kind : {Kind::InlineCallbackQuery, Kind::BusinessCallbackQuery, Kind::InlineQuery, Kind::ShippingQuery,
                    Kind::PreCheckoutQuery, Kind::CustomQuery}) {
    CHECK_TEST(!dedup.is_query_queued(kind, 1), "kind %d", static_cast<int>(kind));
  }
  dedup.on_query_queued(Kind::ShippingQuery, 1, 2.0);
  dedup.on_query_queued(Kind::ShippingQuery, 1, 2.0);  // a repeat isn't added twice
  dedup.on_query_queued(Kind::CustomQuery, 0, 2.0);    // a zero identifier is a key too
  CHECK_TEST(dedup.is_query_queued(Kind::ShippingQuery, 1) && dedup.is_query_queued(Kind::CustomQuery, 0) &&
                 !dedup.is_query_queued(Kind::CallbackQuery, 0) && dedup.get_query_count() == 3,
             "%zu queries", dedup.get_query_count());
  // a query is forgotten QUERY_KEEP_TIME after it was queued, by the next query or by the periodic call
  dedup.on_query_queued(Kind::InlineQuery, 9, 1.0 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(dedup.is_query_queued(Kind::CallbackQuery, 1) && dedup.get_query_count() == 4, "%zu queries at 121 s",
             dedup.get_query_count());
  dedup.on_query_queued(Kind::InlineQuery, 10, 1.5 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(!dedup.is_query_queued(Kind::CallbackQuery, 1) && dedup.is_query_queued(Kind::ShippingQuery, 1) &&
                 dedup.get_query_count() == 4,
             "the query of 1 s after 121.5 s: %zu queries", dedup.get_query_count());
  dedup.forget_old_queries(2.5 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(!dedup.is_query_queued(Kind::ShippingQuery, 1) && dedup.is_query_queued(Kind::InlineQuery, 9) &&
                 dedup.get_query_count() == 2,
             "the queries of 2 s after 122.5 s: %zu queries", dedup.get_query_count());
  dedup.forget_old_queries(10.0 + 2 * HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(dedup.get_query_count() == 0 && !dedup.is_query_queued(Kind::InlineQuery, 10), "all forgotten");
  // the oldest query is forgotten, when the ring is full
  HandoverDedup ring;
  for (td::int64 id = 1; id <= static_cast<td::int64>(HandoverDedup::QUERY_RING_SIZE); id++) {
    ring.on_query_queued(Kind::CallbackQuery, id * 1000003, 1.0);
  }
  CHECK_TEST(ring.is_query_queued(Kind::CallbackQuery, 1000003) && ring.get_query_count() == 4096, "a full ring");
  ring.on_query_queued(Kind::InlineQuery, -5, 1.0);
  CHECK_TEST(!ring.is_query_queued(Kind::CallbackQuery, 1000003) &&
                 ring.is_query_queued(Kind::CallbackQuery, 2000006) && ring.is_query_queued(Kind::InlineQuery, -5) &&
                 ring.get_query_count() == 4096,
             "the oldest query after 4097 queries");
  for (td::int64 id = 1; id <= 5000; id++) {
    ring.on_query_queued(Kind::PreCheckoutQuery, id, 2.0);
  }
  CHECK_TEST(ring.get_query_count() == 4096 && !ring.is_query_queued(Kind::PreCheckoutQuery, 904) &&
                 ring.is_query_queued(Kind::PreCheckoutQuery, 905) &&
                 ring.is_query_queued(Kind::PreCheckoutQuery, 5000),
             "the last 4096 of 5000 queries");
  // the memory of a full ring is freed after QUERY_KEEP_TIME without queries
  ring.forget_old_queries(3.0 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(ring.get_query_count() == 0, "%zu queries after a quiet period", ring.get_query_count());

  // a poll: only the state of its last queued update is skipped, so a state, which comes back, is delivered
  using telegram_bot_api::get_poll_dedup_key;
  auto state1 = get_poll_dedup_key(7, false, 1, {1, 0});
  auto state0 = get_poll_dedup_key(7, false, 0, {0, 0});
  CHECK_TEST(!dedup.is_poll_state_queued(7, state1), "an unknown poll");
  dedup.on_poll_state_queued(7, state1, 300.0);
  CHECK_TEST(dedup.is_poll_state_queued(7, state1) && !dedup.is_poll_state_queued(7, state0) &&
                 !dedup.is_poll_state_queued(8, state1),
             "the state of the last update of the poll");
  dedup.on_poll_state_queued(7, state0, 301.0);  // a retracted vote
  CHECK_TEST(
      !dedup.is_poll_state_queued(7, state1) && dedup.is_poll_state_queued(7, state0) && dedup.get_poll_count() == 1,
      "the vote again after its retraction");
  // the state of a poll is forgotten QUERY_KEEP_TIME after its last queued update
  dedup.on_poll_state_queued(8, state1, 310.0);
  dedup.forget_old_queries(300.5 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(dedup.is_poll_state_queued(7, state0) && dedup.get_poll_count() == 2,
             "the poll 7 with an update of 301 s after 420.5 s: %zu polls", dedup.get_poll_count());
  dedup.forget_old_queries(301.5 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(
      !dedup.is_poll_state_queued(7, state0) && dedup.is_poll_state_queued(8, state1) && dedup.get_poll_count() == 1,
      "the poll 7 after 421.5 s: %zu polls", dedup.get_poll_count());
  HandoverDedup polls;
  for (td::int64 id = 1; id <= 5000; id++) {
    polls.on_poll_state_queued(id, "s", 1.0);
  }
  CHECK_TEST(polls.get_poll_count() == 4096 && !polls.is_poll_state_queued(904, "s") &&
                 polls.is_poll_state_queued(905, "s") && polls.is_poll_state_queued(5000, "s"),
             "%zu polls", polls.get_poll_count());
  // 4096 updates of one poll keep only that poll; its state is that of the last update
  for (int i = 0; i < 5000; i++) {
    polls.on_poll_state_queued(42, td::to_string(i), 2.0);
  }
  CHECK_TEST(
      polls.get_poll_count() == 1 && polls.is_poll_state_queued(42, "4999") && !polls.is_poll_state_queued(42, "0"),
      "%zu polls after 5000 updates of one poll", polls.get_poll_count());
  polls.forget_old_queries(3.0 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(polls.get_poll_count() == 0, "%zu polls after a quiet period", polls.get_poll_count());

  // the call order of Client::add_update_poll: a repeated state isn't remembered by HandoverDedup, so that the state,
  // when it comes back after another one, isn't skipped by the other instance
  for (bool remember_repeated : {false, true}) {
    HandoverDedup both;
    auto old_instance = both.add_instance();
    auto new_instance = both.add_instance();
    int delivered = 0;
    auto receive = [&](td::int32 instance, const std::string &state, double now) {
      bool is_state_queued = both.is_poll_state_queued(7, state);
      if (both.is_active() && both.is_duplicate(instance, state, now, !is_state_queued || remember_repeated)) {
        return;
      }
      if (is_state_queued) {
        return;
      }
      delivered++;
      both.on_poll_state_queued(7, state, now);
    };
    receive(old_instance, state0, 1.0);  // before the overlap
    both.start();
    receive(new_instance, state0, 2.0);  // B loads the poll: a repeated state
    receive(old_instance, state1, 3.0);  // a vote
    receive(new_instance, state1, 3.1);
    receive(old_instance, state0, 4.0);  // its retraction
    if (!remember_repeated) {
      CHECK_TEST(delivered == 3, "the retracted vote of a poll: %d updates delivered", delivered);
    } else {
      CHECK_TEST(delivered == 2, "the mutation loses the retraction");
    }
  }
}

// report RC2, I7: during a hot handover nothing is forgotten by time or by the size of the rings, so that a relay copy
// of a query, a poll state or a version, which the next instance handles after a long pause or after many other ones,
// is skipped; what was remembered then is kept QUERY_KEEP_TIME after the close of the old instance; the times are
// values given to the functions, so no check depends on elapsed time
void test_rings_pinned_during_handovers() {
  using Kind = HandoverDedup::QueryKind;
  const auto KEEP = HandoverDedup::QUERY_KEEP_TIME;
  const auto SIZE = static_cast<td::int64>(HandoverDedup::QUERY_RING_SIZE);
  HandoverDedup dedup;
  auto a = dedup.add_instance();
  auto b = dedup.add_instance();
  auto version = [](td::int64 i) {
    return telegram_bot_api::get_message_dedup_key(-1003, i, 0, 7);
  };
  dedup.on_version_queued(a, version(0), 1.0);  // queued before the start: pinned too
  dedup.start();
  for (td::int64 id = 1; id <= SIZE + 100; id++) {
    dedup.on_query_queued(Kind::CallbackQuery, id, 2.0);
    dedup.on_poll_state_queued(id, "s", 2.0);
    dedup.on_version_queued(a, version(id), 2.0);
  }
  dedup.forget_old_queries(10 * KEEP);
  CHECK_TEST(
      dedup.is_query_queued(Kind::CallbackQuery, 1) && dedup.get_query_count() == static_cast<size_t>(SIZE + 100),
      "a query of the pause after 10 periods and %zu queries", dedup.get_query_count());
  CHECK_TEST(dedup.is_poll_state_queued(1, "s") && dedup.get_poll_count() == static_cast<size_t>(SIZE + 100),
             "a poll state of the pause: %zu", dedup.get_poll_count());
  CHECK_TEST(dedup.skip_queued_version(b, version(0)) && dedup.skip_queued_version(b, version(1)),
             "the versions queued before and during the handover");
  // the old instance is closed: what was remembered is kept QUERY_KEEP_TIME after the close, also beyond the ring
  dedup.on_old_instance_closed(a, 20 * KEEP);
  dedup.on_query_queued(Kind::InlineQuery, 1, 20 * KEEP + 10.0);
  dedup.forget_old_queries(21 * KEEP - 1.0);
  CHECK_TEST(dedup.is_query_queued(Kind::CallbackQuery, 1) && dedup.is_poll_state_queued(1, "s") &&
                 dedup.skip_queued_version(b, version(2)),
             "kept until QUERY_KEEP_TIME after the close");
  dedup.forget_old_queries(21 * KEEP + 2.0);
  CHECK_TEST(!dedup.is_query_queued(Kind::CallbackQuery, 1) && dedup.is_query_queued(Kind::InlineQuery, 1) &&
                 dedup.get_query_count() == 1 && dedup.get_poll_count() == 0 && dedup.get_version_count() == 0,
             "forgotten after it: %zu queries, %zu polls, %zu versions", dedup.get_query_count(),
             dedup.get_poll_count(), dedup.get_version_count());
  // a cancel ends the handover without a next instance: the usual limits apply at once
  HandoverDedup cancelled;
  auto c = cancelled.add_instance();
  cancelled.start();
  cancelled.on_query_queued(Kind::CallbackQuery, 1, 1.0);
  cancelled.forget_old_queries(10 * KEEP);
  CHECK_TEST(cancelled.is_query_queued(Kind::CallbackQuery, 1), "pinned before the cancel");
  cancelled.cancel(c);
  cancelled.forget_old_queries(10 * KEEP);
  CHECK_TEST(!cancelled.is_query_queued(Kind::CallbackQuery, 1), "forgotten after the cancel");
}

// review finding E4: during a long handover the rings forget nothing, but at most HANDOVER_RING_LIMIT entries each are
// remembered; forgetting one more is a counted failure (and a logged one), never a silent eviction; without a handover
// the usual ring size applies, and a new handover counts from zero
void test_ring_safety_limit() {
  using Kind = HandoverDedup::QueryKind;
  const auto LIMIT = static_cast<td::int64>(HandoverDedup::HANDOVER_RING_LIMIT);
  const td::int64 OVER = 5;
  HandoverDedup dedup;
  auto a = dedup.add_instance();
  auto b = dedup.add_instance();
  auto version = [](td::int64 i) {
    return telegram_bot_api::get_message_dedup_key(-1004, i, 0, 7);
  };
  dedup.start();
  for (td::int64 id = 1; id <= LIMIT; id++) {
    dedup.on_query_queued(Kind::CallbackQuery, id, 2.0);
    dedup.on_poll_state_queued(id, "s", 2.0);
    dedup.on_version_queued(a, version(id), 2.0);
  }
  CHECK_TEST(dedup.get_ring_limit_forgotten_count() == 0 && dedup.get_query_count() == static_cast<size_t>(LIMIT) &&
                 dedup.get_poll_count() == static_cast<size_t>(LIMIT) &&
                 dedup.get_version_count() == static_cast<size_t>(LIMIT),
             "nothing is forgotten up to the limit: %d, %zu, %zu, %zu",
             static_cast<int>(dedup.get_ring_limit_forgotten_count()), dedup.get_query_count(), dedup.get_poll_count(),
             dedup.get_version_count());
  for (td::int64 id = LIMIT + 1; id <= LIMIT + OVER; id++) {
    dedup.on_query_queued(Kind::CallbackQuery, id, 3.0);
    dedup.on_poll_state_queued(id, "s", 3.0);
    dedup.on_version_queued(a, version(id), 3.0);
  }
  CHECK_TEST(dedup.get_query_count() == static_cast<size_t>(LIMIT) &&
                 dedup.get_poll_count() == static_cast<size_t>(LIMIT) &&
                 dedup.get_version_count() == static_cast<size_t>(LIMIT),
             "the memory is bounded by the limit: %zu, %zu, %zu", dedup.get_query_count(), dedup.get_poll_count(),
             dedup.get_version_count());
  CHECK_TEST(!dedup.is_query_queued(Kind::CallbackQuery, OVER) && dedup.is_query_queued(Kind::CallbackQuery, OVER + 1) &&
                 !dedup.is_poll_state_queued(OVER, "s") && dedup.is_poll_state_queued(OVER + 1, "s") &&
                 !dedup.skip_queued_version(b, version(OVER)) && dedup.skip_queued_version(b, version(OVER + 1)),
             "the oldest entries are forgotten first");
  CHECK_TEST(dedup.get_ring_limit_forgotten_count() == 3 * OVER, "every forgotten entry is counted: %d",
             static_cast<int>(dedup.get_ring_limit_forgotten_count()));
  // a version queued again by the other instance takes its key over and isn't counted
  dedup.on_version_queued(b, version(LIMIT), 3.0);
  CHECK_TEST(dedup.skip_queued_version(a, version(LIMIT)) && dedup.get_version_count() == static_cast<size_t>(LIMIT) &&
                 dedup.get_ring_limit_forgotten_count() == 3 * OVER,
             "a repeated version keeps its place");
  // the end of the handover: the usual limits apply QUERY_KEEP_TIME after it
  dedup.on_old_instance_closed(a, 10.0);
  dedup.forget_old_queries(11.0 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(dedup.get_query_count() == 0 && dedup.get_poll_count() == 0 && dedup.get_version_count() == 0,
             "all forgotten after the handover: %zu, %zu, %zu", dedup.get_query_count(), dedup.get_poll_count(),
             dedup.get_version_count());
  for (td::int64 id = 1; id <= static_cast<td::int64>(HandoverDedup::QUERY_RING_SIZE) + OVER; id++) {
    dedup.on_query_queued(Kind::InlineQuery, id, 200.0);
  }
  CHECK_TEST(dedup.get_query_count() == HandoverDedup::QUERY_RING_SIZE && dedup.get_ring_limit_forgotten_count() == 3 * OVER,
             "without a handover the ring size applies, and nothing is counted as a failure");
  dedup.start();
  CHECK_TEST(dedup.get_ring_limit_forgotten_count() == 0, "a new handover counts from zero");
}

// every update without a sequence passes the ring or the cross-instance keys; the retired instance is closed with its
// network disabled
// K4 of report RC2: a version of a message outside of the common box or of an edit is queued once by the instances of a
// bot, also if the old instance queued it before the start of a hot handover; an instance never skips its own versions
void test_queued_versions() {
  HandoverDedup dedup;
  auto a = dedup.add_instance();
  auto b = dedup.add_instance();
  auto post = telegram_bot_api::get_message_dedup_key(-1001, 5 << 20, 0, 7);
  auto edit1 = telegram_bot_api::get_message_dedup_key(-1001, 5 << 20, 1000, 7);
  auto edit2 = telegram_bot_api::get_message_dedup_key(-1001, 5 << 20, 1001, 7);
  CHECK_TEST(!dedup.skip_queued_version(b, post) && dedup.get_version_count() == 0, "an unknown version");
  // queued by A before the start of the handover: HandoverDedup doesn't remember it, the versions do
  dedup.on_version_queued(a, post, 1.0);
  dedup.on_version_queued(a, edit1, 1.0);
  CHECK_TEST(!dedup.is_active() && dedup.size() == 0 && dedup.get_version_count() == 2,
             "the versions are remembered always, without HandoverDedup::start");
  CHECK_TEST(!dedup.skip_queued_version(a, post) && !dedup.skip_queued_version(a, edit1),
             "an instance never skips a version, which it queued itself: a repeat of TDLib outside of handovers");
  auto skipped = dedup.get_skipped_count();
  CHECK_TEST(dedup.skip_queued_version(b, post) && dedup.skip_queued_version(b, edit1) &&
                 dedup.get_skipped_count() == skipped + 2,
             "the next instance skips the versions, which the old one queued, and counts them");
  CHECK_TEST(!dedup.skip_queued_version(b, edit2), "a newer version of the edit is new");
  dedup.on_version_queued(b, edit2, 2.0);
  CHECK_TEST(dedup.skip_queued_version(a, edit2), "and is skipped by the other instance after it was queued");
  // forgotten QUERY_KEEP_TIME after its queueing, like queries
  dedup.forget_old_queries(1.5 + HandoverDedup::QUERY_KEEP_TIME);
  CHECK_TEST(!dedup.skip_queued_version(b, post) && dedup.skip_queued_version(a, edit2) &&
                 dedup.get_version_count() == 1,
             "the versions of 1 s are forgotten after 121.5 s: %zu left", dedup.get_version_count());
  // at most QUERY_RING_SIZE versions
  for (std::size_t i = 0; i < HandoverDedup::QUERY_RING_SIZE + 10; i++) {
    dedup.on_version_queued(a, telegram_bot_api::get_message_dedup_key(-1002, static_cast<td::int64>(i), 0, 7), 3.0);
  }
  CHECK_TEST(dedup.get_version_count() == HandoverDedup::QUERY_RING_SIZE &&
                 !dedup.skip_queued_version(b, telegram_bot_api::get_message_dedup_key(-1002, 0, 0, 7)) &&
                 dedup.skip_queued_version(b, telegram_bot_api::get_message_dedup_key(-1002, 10, 0, 7)),
             "the oldest versions are forgotten beyond the ring: %zu", dedup.get_version_count());
}

void test_query_and_close_calls(const char *client_source_path) {
  auto client = read(client_source_path);
  struct Call {
    const char *function;
    std::vector<std::string> parts;
  };
  const Call calls[] = {
      {"void Client::add_new_inline_query(",
       {"UpdateType::InlineQuery, HandoverDedup::QueryKind::InlineQuery, inline_query_id,"}},
      {"void Client::add_new_chosen_inline_result(",
       {"if (is_duplicate_query(UpdateType::ChosenInlineResult, [&] {", "return PSTRING() << 'i' << sender_user_id",
        "return;", "add_update(UpdateType::ChosenInlineResult,"}},
      {"void Client::process_new_callback_query_queue(",
       {"add_query_update(UpdateType::CallbackQuery, HandoverDedup::QueryKind::CallbackQuery, query->id_,"}},
      {"void Client::process_new_business_callback_query_queue(",
       {"add_query_update(UpdateType::CallbackQuery, HandoverDedup::QueryKind::BusinessCallbackQuery, update->id_,"}},
      {"void Client::add_new_inline_callback_query(",
       {"add_query_update(UpdateType::CallbackQuery, HandoverDedup::QueryKind::InlineCallbackQuery, query->id_,"}},
      {"void Client::add_new_shipping_query(",
       {"add_query_update(UpdateType::ShippingQuery, HandoverDedup::QueryKind::ShippingQuery, query->id_,"}},
      {"void Client::add_new_pre_checkout_query(",
       {"add_query_update(UpdateType::PreCheckoutQuery, HandoverDedup::QueryKind::PreCheckoutQuery, query->id_,"}},
      {"void Client::add_update_stopped_message_generation(",
       {"if (is_duplicate_query(UpdateType::StopMessageDraft, [&] {", "return PSTRING() << 'd' << update->chat_id_",
        "return;", "add_update(UpdateType::StopMessageDraft,"}},
      {"void Client::add_new_custom_event(",
       {"if (is_duplicate_query(UpdateType::CustomEvent, [&] { return PSTRING() << 'e' << event->event_; })) {",
        "return;", "add_update(UpdateType::CustomEvent,"}},
      // the key is built only after need_deduplicate_update
      {"bool Client::is_duplicate_query(UpdateType update_type, F &&get_key) {",
       {"if (!need_deduplicate_update(update_type) ||",
        "!dedup_->is_duplicate(dedup_instance_id_, get_key(), td::Time::now())) {",
        "on_repeated_query(update_type, 0);"}},
      {"void Client::add_new_custom_query(",
       {"add_query_update(UpdateType::CustomQuery, HandoverDedup::QueryKind::CustomQuery, query->id_,"}},
      {"void Client::add_update_poll(",
       {"bool is_state_queued = dedup_->is_poll_state_queued(poll->id_, state);",
        "dedup_->is_duplicate(dedup_instance_id_, state, td::Time::now(), !is_state_queued)) {", "return;",
        "if (is_state_queued) {", "return on_repeated_query(UpdateType::Poll, 0);",
        "auto update_id = add_update(UpdateType::Poll,", "if (dedup_ != nullptr && update_id != 0) {",
        "dedup_->on_poll_state_queued(poll->id_, std::move(state), td::Time::now());"}},
      {"void Client::add_query_update(",
       {"if (dedup_ != nullptr && dedup_->is_query_queued(query_kind, query_id)) {",
        "return on_repeated_query(update_type, query_id);",
        "auto update_id = add_update(update_type, update, timeout, webhook_queue_id);",
        "if (dedup_ != nullptr && update_id != 0) {",
        "dedup_->on_query_queued(query_kind, query_id, td::Time::now());"}},
      {"void Client::on_repeated_query(",
       {"metrics_->on_repeated_query(static_cast<int32>(update_type));",
        "if (metrics_->allow_repeated_query_line(td::Time::now(), suppressed_count)) {", "Skip repeated ",
        "LOG(WARNING) << sb.as_cslice();"}},
      // the gate of the retired instance (report RC2, A5): the lifetime is a logged failure; the instance is closed with
      // network, when it gets no requests and has nothing to handle, and with session continuation after TDLib
      // answered xrelay_updates again: it holds no update from a result of its requests (K5)
      {"void Client::check_retired_close() {",
       {"if (is_request_target_) {", "return set_timeout_in(RESTART_CHECK_INTERVAL);",
        "if (now >= retired_time_ + get_test_hook(\"retired_lifetime_seconds\", RETIRED_INSTANCE_MAX_LIFETIME)) {",
        "return close_retired(now, \"because of the lifetime limit\");", "if (!can_close_for_restart()) {",
        "return set_timeout_in(RESTART_CHECK_INTERVAL);",
        "if (is_first_session_handover_ && !is_retired_relay_clean_) {", "if (!is_retired_relay_clean_requested_) {",
        "request_retired_relay_clean();", "return set_timeout_in(RESTART_CHECK_INTERVAL);",
        "close_retired(now, td::Slice());"}},
      // a new request for every check; after a double failure of the next instance TDLib takes over its copies
      {"void Client::request_retired_relay_clean() {",
       {"is_retired_relay_clean_requested_ = true;", "\"xrelay_updates\"",
        "make_object<td_api::optionValueBoolean>(!is_successor_failed_)", "++retired_relay_check_generation_",
        "&Client::on_retired_relay_clean", "retired_relay_clean_request_count_ = sent_request_count_;"}},
      // every request to TDLib is counted (review finding S4)
      {"void Client::do_send_request(",
       {"auto id = handlers_.create(std::move(handler));", "sent_request_count_++;",
        "send_closure(td_client_, &td::ClientActor::request, id, std::move(f));"}},
      // the answer counts only for the last request and only if the instance is still idle (K5)
      {"void Client::on_retired_relay_clean(",
       {"if (check_generation != retired_relay_check_generation_ || need_close_ || closing_ || logging_out_) {",
        "is_retired_relay_clean_requested_ = false;",
        // a broken journal of the relay keeps the instance until the next one is authorized (report RC2, 4.8 row 8)
        "if (error->code_ == 409) {", "Keep retired TDLib instance of bot ",
        "return set_timeout_in(RESTART_CHECK_INTERVAL);", "Failed to check the relay of updates of retired TDLib",
        "is_retired_relay_clean_ = true;",
        "send_closure_later(actor_id(this), &Client::on_retired_relay_clean_answered, check_generation);"}},
      // ... and only if no request was sent to TDLib after it: TDLib can answer before such a request finishes, and
      // the result can be handled before the answer (review finding S4)
      {"void Client::on_retired_relay_clean_answered(td::uint64 check_generation) {",
       {"if (check_generation != retired_relay_check_generation_ || need_close_ || closing_ || logging_out_) {",
        "if (sent_request_count_ != retired_relay_clean_request_count_ || !can_close_for_restart()) {",
        "return check_retired_close();", "is_retired_relay_clean_ = true;", "check_retired_close();"}},
      {"bool Client::is_session_continuation_enabled() const {",
       {"return parameters_->tdlib_restart_hot_handover_ && parameters_->tdlib_restart_session_continuation_ &&",
        "get_test_hook(\"disable_session_continuation\", 0) == 0;"}},
      {"void Client::close_retired(",
       {"Close retired TDLib instance of bot ", "need_close_ = true;", "make_object<td_api::close>()"}},
      {"void Client::on_update(object_ptr<td_api::Object> result) {",
       {"bool is_dropped = is_retired_ && is_dropped_by_retirement(*result);"}},
      // the preparation waits for the clean point of the relay; the cut goes on at the answer to network-off
      {"void Client::prepare_first_session_handover() {",
       {"is_relay_clean_ = false;", "\"xfirst_main_session\"",
        "get_test_hook(\"fail_relay_updates\", 0) > 0 ? td::string(256, 'x') : \"xrelay_updates\";",
        "make_object<td_api::setOption>(relay_option, make_object<td_api::optionValueBoolean>(true))",
        "&Client::on_relay_clean,", "\"failed to relay updates: \""}},
      {"bool Client::can_finish_restart_pause() const {",
       {"(!is_first_session_handover_ || (is_first_session_idle_ && is_relay_clean_));"}},
      {"void Client::on_relay_clean(",
       {"if (restart_generation != restart_generation_ || restart_state_ != RestartState::Preparing ||",
        "get_test_hook(\"ignore_relay_clean\", 0) > 0) {", "is_relay_clean_ = true;", "check_restart();"}},
      {"void Client::on_restart_network_disabled(td::uint64 restart_generation, bool is_ok) {",
       {"if (is_hot_restart_) {", "return start_hot_retirement();", "restart_state_ = RestartState::Offline;",
        "RESTART_OFFLINE_DELAY;"}},
      {"void Client::start_hot_retirement() {",
       {"restart_state_ = RestartState::Retiring;", "\"xkeep_temp_auth_keys\"", "\"xinvoke_without_updates\"",
        "&Client::on_restart_retired,"}},
      {"void Client::reset_hot_restart_options(bool need_reset_retirement) {",
       {"reset_option(\"xfirst_main_session\");", "reset_option(\"xrelay_updates\");"}},
      {"void Client::on_successor_failed() {",
       {"\"xfirst_main_session\", make_object<td_api::optionValueEmpty>()", "is_successor_failed_ = true;",
        "is_retired_relay_clean_ = false;", "request_retired_relay_clean();"}},
      // 4.8 row 7: without a relay the instance is closed offline, after the clean point
      {"void Client::check_retired_close() {",
       {"if (is_first_session_handover_ && !is_retired_relay_clean_) {",
        "if (is_successor_failed_ && !is_retired_offline_) {", "if (!is_retired_offline_requested_) {",
        "make_object<td_api::setNetworkType>(make_object<td_api::networkTypeNone>())", "&Client::on_retired_offline",
        "close_retired(now, td::Slice());"}},
      {"void Client::on_retired_offline(", {"is_retired_offline_ = true;", "check_retired_close();"}},
      // the next instance takes the copies of the relay at its start and finishes the handover after its
      // authorization, also if the old instance was closed before
      {"void Client::on_predecessor_closed() {",
       {"is_predecessor_closed_ = true;", "if (!was_authorized_) {", "on_last_successor_attempt();", "return;",
        "finish_successor_start();"}},
      // review finding E2: TDLib keeps the journal of the relay for a second attempt of a failed next instance, until
      // the server says that it creates none: the second attempt and a next instance without the old one are the last
      {"void Client::on_last_successor_attempt() {",
       {"if (!is_successor_ || is_last_successor_attempt_ || was_authorized_) {", "is_last_successor_attempt_ = true;",
        "if (authorization_state_ == nullptr || td_client_.empty() || closing_ || logging_out_) {",
        "\"xsuccessor_last_attempt\", make_object<td_api::optionValueBoolean>(true)"}},
      {"void Client::finish_successor_start() {",
       {"is_successor_ = false;", "\"xrelay_updates\", make_object<td_api::optionValueEmpty>()",
        "\"xsingle_main_session\", make_object<td_api::optionValueEmpty>()"}},
      // K4: the versions of other messages and of edits are queued once, whichever instance queued them first
      {"void Client::process_new_message_queue(int64 chat_id, int state) {",
       {"bool has_version = dedup_ != nullptr && common_box_message_id == 0;",
        "bool is_version_queued = has_version && dedup_->skip_queued_version(dedup_instance_id_, get_dedup_key());",
        "dedup_->is_duplicate(dedup_instance_id_, get_dedup_key(), td::Time::now(),",
        "!is_already_queued && !is_version_queued)) {", "if (is_version_queued) {", "continue;",
        "auto update_id = add_message_update(update_type, message_info, chat_id);",
        "if (has_version && update_id != 0) {",
        "dedup_->on_version_queued(dedup_instance_id_, std::move(dedup_key), td::Time::now());"}},
      {"void Client::on_closed() {",
       {"td_client_.reset();", "auto closing_drop_line = get_closing_drop_line();",
        "LOG(WARNING) << closing_drop_line;"}},
  };
  for (auto &call : calls) {
    auto source = get_function_source(client, call.function);
    CHECK_TEST(has_in_order(source, call.parts), "%s: %s", call.function, source.empty() ? "not found" : "changed");
  }
  // the options of hot handovers at every start: the continuation only with the flag and without the option against it
  CHECK_TEST(has_in_order(get_function_source(client, "void Client::on_update_authorization_state() {"),
                          {"set_handover_option(\"xsuccessor_key_ready\", false);",
                           "set_handover_option(\"xcontinue_main_sessions\", is_session_continuation_enabled());",
                           "set_handover_option(\"xsuccessor_last_attempt\", is_last_successor_attempt_);",
                           "if (is_session_continuation_enabled()) {",
                           "relay_id = make_object<td_api::optionValueInteger>(tqueue_id_);",
                           "make_object<td_api::setOption>(\"xupdate_relay_id\", std::move(relay_id))",
                           "setTdlibParameters"}),
             "xcontinue_main_sessions isn't set at every start before setTdlibParameters");
  // the queries and polls of old updates are forgotten every second for every bot, also without new updates
  std::string client_manager_path = client_source_path;
  client_manager_path.replace(client_manager_path.rfind("Client.cpp"), 10, "ClientManager.cpp");
  auto client_manager = read(client_manager_path);
  // review finding E2: the second attempt of the next instance is the last one
  CHECK_TEST(has_in_order(get_function_source(client_manager, "void ClientManager::create_client_actor(td::uint64 id) {"),
                          {"if (is_successor) {", "if (client_info->is_successor_recreated_) {",
                           "send_closure(client_info->client_, &Client::on_last_successor_attempt);"}),
             "the second attempt of the next instance isn't told that it is the last one");
  CHECK_TEST(has_in_order(get_function_source(client_manager, "void ClientManager::hangup_shared() {"),
                          {"if (!close_flag_ && !info->is_client_authorized_ && !info->is_successor_recreated_) {",
                           "info->is_successor_recreated_ = true;", "create_client_actor(id);"}),
             "the second attempt isn't created only once and only before the old instance was released");
  auto periodic = get_function_source(client_manager, "void ClientManager::run_periodic_tasks() {");
  CHECK_TEST(has_in_order(periodic, {"for (auto id : clients_.ids()) {", "if (client_info->dedup_ != nullptr) {",
                                     "client_info->dedup_->forget_old_queries(now);"}),
             "ClientManager::run_periodic_tasks doesn't forget old queries");
  // the closing branches count what they drop
  auto queue = get_function_source(client, "void Client::process_new_message_queue(int64 chat_id, int state) {");
  CHECK_TEST(has_in_order(queue, {"if (logging_out_ || closing_) {", "on_closing_message_drop(", "return;"}),
             "the closing branch of process_new_message_queue doesn't count dropped messages");
  CHECK_TEST(
      has_in_order(get_function_source(client, "void Client::process_new_callback_query_queue("),
                   {"Ignore callback query while closing", "closing_dropped_callback_query_count_ +=", "return;"}),
      "the closing branch of the callback query queue doesn't count dropped queries");
}

}  // namespace

// the data races of vanilla TDLib at the close of an instance, which ThreadSanitizer reports in the all-orders scenarios
// of continuation-test, are harmless because of these facts of the TDLib sources; a check fails, if an update of TDLib
// changes one of them, so that the races are assessed again (handover/README.md, "ThreadSanitizer")
void test_close_race_premises(const std::string &client_source_path) {
  auto root = client_source_path.substr(0, client_source_path.rfind("telegram-bot-api/Client.cpp"));
  auto td = read(root + "td/td/telegram/Td.cpp");
  auto watchdog = read(root + "td/td/telegram/net/TempAuthKeyWatchdog.h");
  auto dispatcher = read(root + "td/td/telegram/net/NetQueryDispatcher.cpp");
  auto auth_data = read(root + "td/td/telegram/net/AuthDataShared.cpp");
  auto session = read(root + "td/td/telegram/net/Session.h");
  auto actor_id = read(root + "td/tdactor/td/actor/impl/ActorId.h");
  auto object_pool = read(root + "td/tdutils/td/utils/ObjectPool.h");
  // (a) Td::clear resets the watchdog of Global, while a Session of the instance, which starts on a thread of the
  // network, reads it to register its key: the close flag is set before, and the watchdog sends no
  // auth.dropTempAuthKeys after it, so a registration, which is lost or reaches the watchdog, which is being closed,
  // changes nothing
  CHECK_TEST(has_in_order(get_function_source(td, "void Td::close_impl(bool destroy_flag) {"),
                          {"close_flag_ = 1;", "G()->set_close_flag();"}) &&
                 has_in_order(get_function_source(td, "void Td::clear() {"),
                              {"G()->net_query_dispatcher().stop();",
                               "G()->set_temp_auth_key_watchdog(ActorOwn<TempAuthKeyWatchdog>());"}),
             "Td sets the close flag and stops the dispatcher before it resets the watchdog");
  CHECK_TEST(has_in_order(watchdog, {"void timeout_expired() final {", "if (!G()->close_flag()) {",
                                     "send_drop_query(", "void send_drop_query(vector<int64> &&auth_key_ids) {",
                                     "telegram_api::auth_dropTempAuthKeys(", "bool drop_replaced_auth_keys() {",
                                     "G()->close_flag()", "return false;", "send_drop_query(",
                                     "void on_result(NetQueryPtr query) final {"}),
             "TempAuthKeyWatchdog sends auth.dropTempAuthKeys only before the close flag");
  // the identifier of an actor, which is read while it is reset, names the old actor or none: a message to an actor,
  // which no longer lives, is dropped by the generation of its slot, whose memory the pool frees only in its destructor
  CHECK_TEST(has_in_order(actor_id, {"ActorInfo *ActorId<ActorType>::get_actor_info() const {", "if (ptr_.is_alive()) {",
                                     "return nullptr;"}),
             "a message to an actor, which no longer lives, isn't dropped by the generation of its slot");
  auto pool_destructor = object_pool.find("~ObjectPool() {");
  auto pool_delete = object_pool.find(" delete ");
  CHECK_TEST(pool_destructor != std::string::npos && pool_delete != std::string::npos && pool_delete > pool_destructor &&
                 object_pool.find(" delete ", pool_delete + 1) == std::string::npos,
             "ObjectPool frees the memory of a slot before its destructor");
  // (b) Td::close_impl writes close_flag_, while Td::send_update reads it for the server time update of a Session: the
  // update is dropped only after close_flag_ is 5, which is set only after every Session released the reference of
  // AuthDataShared to Td, so every value, which the Session can read, gives the same result
  CHECK_TEST(has_in_order(get_function_source(td, "void Td::send_update(tl_object_ptr<td_api::Update> &&object) {"),
                          {"if (close_flag_ >= 5 && object_id != td_api::updateAuthorizationState::ID) {",
                           "callback_->on_result(0, std::move(object));"}),
             "Td::send_update compares close_flag_ not only with 5");
  auto on_closed = get_function_source(td, "void Td::on_closed() {");
  CHECK_TEST(has_in_order(on_closed, {"close_flag_ = 5;"}) &&
                 has_in_order(get_function_source(td, "void Td::dec_actor_refcnt() {"),
                              {"if (actor_refcnt_ == 0) {", "G()->set_option_manager(nullptr);", "close_flag_ = 4;",
                               "} else if (close_flag_ == 4) {", "on_closed();"}),
             "close_flag_ is 5 before the references to Td were released");
  CHECK_TEST(has_in_order(dispatcher, {"td_guard_ = create_shared_lambda_guard([actor = create_reference()] {});"}) &&
                 has_in_order(dispatcher, {"AuthDataShared::create(dc_id, std::move(public_rsa_key), td_guard_)"}) &&
                 has_in_order(auth_data, {"guard_(std::move(guard))"}) &&
                 has_in_order(session, {"std::shared_ptr<AuthDataShared> shared_auth_data_;"}),
             "a Session doesn't keep the reference to Td through AuthDataShared");
}

int main(int argc, char **argv) {
  if (argc != 2) {
    std::printf("Usage: %s <path to telegram-bot-api/Client.cpp>\n", argv[0]);
    return 2;
  }
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  test_retired_update_actions(argv[1]);
  test_close_race_premises(argv[1]);
  test_retired_drop_description();
  test_dedup();
  test_successor_methods();
  test_hooks();
  test_restart_errors();
  test_message_gaps_in_order();
  test_message_gaps_out_of_order();
  test_message_gaps_outgoing_unconfirmed();
  test_message_gaps_declared();
  test_message_gaps_phases();
  test_message_gaps_retired_drops();
  test_message_gap_repeats();
  test_message_gap_receipts();
  test_log_line_limiter();
  test_message_anomaly_lines();
  test_message_gaps_limits();
  test_message_gap_names_and_counts();
  test_message_gap_metrics_and_log_lines();
  test_message_gap_calls(argv[1]);
  test_dedup_calls(argv[1]);
  test_first_session_calls(argv[1]);
  test_message_queued_bit();
  test_queue_once_orders();
  test_query_ring();
  test_queued_versions();
  test_rings_pinned_during_handovers();
  test_ring_safety_limit();
  test_query_and_close_calls(argv[1]);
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

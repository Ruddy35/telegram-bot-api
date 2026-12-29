//
// Copyright Aliaksei Levin (levlam@telegram.org), Arseny Smirnov (arseny30@gmail.com) 2014-2026
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#pragma once

#include "telegram-bot-api/BotMetrics.h"
#include "telegram-bot-api/Handover.h"
#include "telegram-bot-api/Query.h"
#include "telegram-bot-api/Stats.h"
#include "telegram-bot-api/WebhookActor.h"

#include "td/telegram/ClientActor.h"
#include "td/telegram/td_api.h"

#include "td/net/HttpFile.h"

#include "td/actor/actor.h"
#include "td/actor/SignalSlot.h"

#include "td/utils/common.h"
#include "td/utils/Container.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/FlatHashSet.h"
#include "td/utils/HashTableUtils.h"
#include "td/utils/JsonBuilder.h"
#include "td/utils/Promise.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"
#include "td/utils/WaitFreeHashMap.h"

#include <array>
#include <functional>
#include <limits>
#include <memory>
#include <queue>

namespace telegram_bot_api {

struct ClientParameters;

namespace td_api = td::td_api;

class Client final : public WebhookActor::Callback {
 public:
  Client(td::ActorShared<> parent, const td::string &bot_token, bool is_test_dc, td::int64 tqueue_id,
         std::shared_ptr<const ClientParameters> parameters, td::ActorId<BotStatActor> stat_actor,
         std::shared_ptr<BotMetrics> metrics, double first_start_time, bool is_successor,
         std::shared_ptr<HandoverDedup> dedup);
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;
  Client(Client &&) = delete;
  Client &operator=(Client &&) = delete;
  ~Client();

  void send(PromisedQueryPtr query) final;

  // sends a query, which was delayed during a restart, skipping flood checks
  void send_delayed(PromisedQueryPtr query);

  void close();

  // Graceful restart of the TDLib instance to release all memory used by it. It is done in two phases, which can be
  // preceded by a preparation of a hot handover.
  // 0. prepare_restart, only with --tdlib-restart-hot-handover: the Client decides whether the bot will be handed over
  //    to a new TDLib instance and asks TDLib to prepare a temporary key for it; requests aren't delayed. The promise
  //    is resolved when the restart can continue with the phase 1, and fails only if the restart was cancelled.
  // 1. restart: the caller must stop sending getUpdates queries to the Client; the Client answers the active getUpdates
  //    query, pauses the webhook and waits until there are no active requests and no updates being sent to the webhook.
  //    The promise is resolved when the phase is finished.
  // 2. continue_restart: the caller must stop sending any queries to the Client; the Client waits until all active
  //    requests to TDLib are finished and all received updates are handled, then closes the TDLib instance and stops
  //    itself without failing any request. The promise is resolved right before the TDLib instance is closed. The
  //    caller must create a new Client for the bot after the Client is stopped.
  // Both phases must be finished in drain_timeout seconds, excluding the time to disable network in the second phase.
  // If a promise fails, then the restart was cancelled, and the Client continues to work as usual, unless it is being
  // closed or logged out.
  // In a hot handover the second phase doesn't wait for active requests: the promise is resolved when the database was
  // copied for the new instance, and the Client is retired: it answers new requests until
  // on_requests_routed_to_successor is called, finishes its active requests and closes the TDLib instance, while the
  // caller must create the new Client for the bot at once.
  void prepare_restart(td::Promise<td::Unit> promise);

  void restart(double drain_timeout, td::Promise<td::Unit> promise);

  void continue_restart(td::Promise<td::Unit> promise);

  // returns true if the bot was handed over to a new Client, and this Client only finishes its active requests
  bool is_retired() const {
    return is_retired_;
  }

  // the Client to which the bot was handed over; updates added by a retired Client wake it up
  void set_successor(td::ActorId<Client> successor);

  // the previous Client of the bot was stopped after a hot handover
  void on_predecessor_closed();

  // this next instance of a hot handover is the last attempt: if it fails, the server creates no other one, because it
  // is the second attempt or the old instance was closed (report RC2, 4.8 row 6; review finding E2)
  void on_last_successor_attempt();

  void on_successor_failed();

  // the promise is resolved when the TDLib instance is connected to Telegram for the first time or receives its first
  // update for the bot, which may be filtered out by allowed_updates, whichever happens first
  void wait_connected(td::Promise<td::Unit> promise);

  // the retired Client gets no new requests anymore, so it can be closed; see ClientManager::finish_restart
  void on_requests_routed_to_successor();

  // wakes up the long polling request or the webhook after an update was added to the update queue
  void wakeup_updates();

  // for stats
  ServerBotInfo get_bot_info() const;

  // returns true if the Client can be gracefully restarted now
  bool can_restart() const {
    return !td_client_.empty() && was_authorized_ && !closing_ && !logging_out_ && !need_close_ &&
           restart_state_ == RestartState::None && !webhook_set_query_ && !active_webhook_set_query_;
  }

  // the number of updates received from the TDLib instance; used as an estimation of its memory usage
  td::int64 get_tdlib_update_count() const {
    return tdlib_update_count_;
  }

  // for metrics
  static td::int32 get_method_stat_id(td::Slice method);

  static td::Slice get_method_stat_name(td::int32 method_id);

  static td::int32 get_update_type_count();

  static td::Slice get_update_type_stat_name(td::int32 update_type);

  // returns true for the types of updates without a sequence, which HandoverDedup removes, when an instance receives
  // them again; see BotMetrics::on_repeated_query
  static bool is_repeatable_update_type(td::int32 update_type);

  struct CacheStats {
    std::size_t message_count = 0;
    std::size_t user_count = 0;
    std::size_t group_count = 0;
    std::size_t supergroup_count = 0;
    std::size_t chat_count = 0;
    std::size_t community_count = 0;
    std::size_t business_connection_count = 0;
    std::size_t sticker_set_name_count = 0;
    std::size_t pending_update_chat_count = 0;  // chats with partially handled updates
    std::size_t active_download_count = 0;
    std::size_t pending_send_message_count = 0;
  };
  CacheStats get_cache_stats() const;

  // requests storage statistics and numbers of objects in memory from the TDLib instance and saves them to metrics
  void update_tdlib_statistics();

 private:
  using int32 = td::int32;
  using int64 = td::int64;

  template <class T>
  using object_ptr = td_api::object_ptr<T>;

  static constexpr bool USE_MESSAGE_DATABASE = false;

  static constexpr int32 GENERAL_FORUM_TOPIC_ID = 1;

  static constexpr int32 MAX_CERTIFICATE_FILE_SIZE = 3 << 20;
  static constexpr int32 MAX_DOWNLOAD_FILE_SIZE = 20 << 20;

  static constexpr int32 MAX_CONCURRENTLY_SENT_CHAT_MESSAGES = 310;  // some unreasonably big value

  static constexpr std::size_t MIN_PENDING_UPDATES_WARNING = 200;

  static constexpr int64 GREAT_MINDS_SET_ID = 1842540969984001;
  static constexpr td::Slice GREAT_MINDS_SET_NAME = "TelegramGreatMinds";

  static constexpr int32 MASK_POINTS_SIZE = 4;
  static constexpr td::Slice MASK_POINTS[MASK_POINTS_SIZE] = {"forehead", "eyes", "mouth", "chin"};

  static constexpr int32 MAX_LENGTH = 10000;  // max width or height
  static constexpr int32 MAX_DURATION = 24 * 60 * 60;

  static constexpr std::size_t MAX_STICKER_EMOJI_COUNT = 20;

  class JsonEmptyObject;
  class JsonFile;
  class JsonDatedFile;
  class JsonDatedFiles;
  class JsonCommunity;
  class JsonUser;
  class JsonUsers;
  class JsonReactionType;
  class JsonReactionCount;
  class JsonAcceptedGiftTypes;
  class JsonBotAccessSettings;
  class JsonBirthdate;
  class JsonBusinessStartPage;
  class JsonBusinessLocation;
  class JsonBusinessOpeningHoursInterval;
  class JsonBusinessOpeningHours;
  class JsonChatPermissions;
  class JsonChatPhotoInfo;
  class JsonChatLocation;
  class JsonChatInviteLink;
  class JsonChat;
  class JsonUserRating;
  class JsonMessageSender;
  class JsonMessageOrigin;
  class JsonExternalReplyInfo;
  class JsonTextQuote;
  class JsonLinkPreviewOptions;
  class JsonAnimation;
  class JsonAudio;
  class JsonAudios;
  class JsonDocument;
  class JsonLink;
  class JsonPhotoSize;
  class JsonPhoto;
  class JsonLivePhoto;
  class JsonChatPhoto;
  class JsonThumbnail;
  class JsonMaskPosition;
  class JsonSticker;
  class JsonStickers;
  class JsonVideoQuality;
  class JsonVideo;
  class JsonVideoNote;
  class JsonVoiceNote;
  class JsonPaidMedia;
  class JsonPaidMediaInfo;
  class JsonContact;
  class JsonDice;
  class JsonGame;
  class JsonInvoice;
  class JsonLiveLocation;
  class JsonLocation;
  class JsonVenue;
  class JsonPollMedia;
  class JsonPollOption;
  class JsonPoll;
  class JsonPollAnswer;
  class JsonPollOptionAdded;
  class JsonPollOptionDeleted;
  class JsonChecklistTask;
  class JsonChecklist;
  class JsonChecklistTasksDone;
  class JsonChecklistTasksAdded;
  class JsonSuggestedPostApprovalFailed;
  class JsonSuggestedPostApproved;
  class JsonSuggestedPostDeclined;
  class JsonSuggestedPostPaid;
  class JsonSuggestedPostRefunded;
  class JsonEntity;
  class JsonVectorEntities;
  class JsonRichMessageButton;
  class JsonRichText;
  class JsonRichBlock;
  class JsonRichBlocks;
  class JsonRichTableCell;
  class JsonRichTableRow;
  class JsonRichBlockCaption;
  class JsonRichBlockListItem;
  class JsonRichMessage;
  class JsonWebAppInfo;
  class JsonCopyTextButton;
  class JsonInlineKeyboardButton;
  class JsonInlineKeyboard;
  class JsonReplyMarkup;
  class JsonDirectMessagesTopic;
  class JsonSuggestedPostPrice;
  class JsonSuggestedPostInfo;
  class JsonMessage;
  class JsonMessages;
  class JsonInaccessibleMessage;
  class JsonMessageId;
  class JsonInlineQuery;
  class JsonChosenInlineResult;
  class JsonCallbackQuery;
  class JsonInlineCallbackQuery;
  class JsonShippingQuery;
  class JsonPreCheckoutQuery;
  class JsonPaidMediaPurchased;
  class JsonBotCommand;
  class JsonBotMenuButton;
  class JsonBotName;
  class JsonBotInfoDescription;
  class JsonBotInfoShortDescription;
  class JsonChatAdministratorRights;
  class JsonChatPhotos;
  class JsonChatMember;
  class JsonChatMembers;
  class JsonChatMemberUpdated;
  class JsonChatJoinRequest;
  class JsonChatBoostSource;
  class JsonChatBoost;
  class JsonChatBoostUpdated;
  class JsonChatBoostRemoved;
  class JsonChatBoosts;
  class JsonChatOwnerChanged;
  class JsonChatOwnerLeft;
  class JsonForumTopicCreated;
  class JsonForumTopicEdited;
  class JsonForumTopicInfo;
  class JsonGameHighScore;
  class JsonGift;
  class JsonGiftBackground;
  class JsonGifts;
  class JsonUniqueGiftModel;
  class JsonUniqueGiftSymbol;
  class JsonUniqueGiftBackdropColors;
  class JsonUniqueGiftBackdrop;
  class JsonUniqueGift;
  class JsonUniqueGiftColors;
  class JsonMessageReactionUpdated;
  class JsonMessageReactionCountUpdated;
  class JsonBusinessBotRights;
  class JsonBusinessConnection;
  class JsonBusinessMessagesDeleted;
  class JsonAddress;
  class JsonOrderInfo;
  class JsonStory;
  class JsonBackgroundFill;
  class JsonBackgroundType;
  class JsonChatBackground;
  class JsonSuccessfulPaymentBot;
  class JsonRefundedPayment;
  class JsonGiftMessage;
  class JsonRefundedUpgradedGiftMessage;
  class JsonUniqueGiftMessage;
  class JsonEncryptedPassportElement;
  class JsonEncryptedCredentials;
  class JsonPassportData;
  class JsonWebAppData;
  class JsonProximityAlertTriggered;
  class JsonVideoChatScheduled;
  class JsonVideoChatEnded;
  class JsonInviteVideoChatParticipants;
  class JsonChatSetMessageAutoDeleteTime;
  class JsonWriteAccessAllowed;
  class JsonUserShared;
  class JsonSharedUser;
  class JsonUsersShared;
  class JsonChatShared;
  class JsonManagedBotCreated;
  class JsonManagedBotUpdated;
  class JsonCommunityChatAdded;
  class JsonCommunityChatJoined;
  class JsonBotSubscriptionUpdated;
  class JsonMessageGenerationStopped;
  class JsonGiveawayCreated;
  class JsonGiveaway;
  class JsonGiveawayWinners;
  class JsonGiveawayCompleted;
  class JsonChatBoostAdded;
  class JsonPaidMessagePriceChanged;
  class JsonDirectMessagePriceChanged;
  class JsonStarAmount;
  class JsonReceivedGift;
  class JsonReceivedGifts;
  class JsonRevenueWithdrawalState;
  class JsonAffiliateInfo;
  class JsonStarTransactionType;
  class JsonStarTransaction;
  class JsonStarTransactions;
  class JsonUpdateTypes;
  class JsonWebhookInfo;
  class JsonStickerSet;
  class JsonInlineMessageId;
  class JsonPreparedInlineMessageId;
  class JsonPreparedKeyboardButton;
  class JsonCustomJson;

  class TdOnOkCallback;
  class TdOnRestartNetworkTypeCallback;
  class TdOnRestartStepCallback;
  class TdOnGetStorageStatisticsFastCallback;
  class TdOnGetMemoryObjectCountsCallback;
  class TdOnAuthorizationCallback;
  class TdOnInitCallback;
  class TdOnGetUserProfilePhotosCallback;
  class TdOnGetUserProfileAudiosCallback;
  class TdOnSendMessageCallback;
  class TdOnReturnBusinessMessageCallback;
  class TdOnSendMessageAlbumCallback;
  class TdOnSendBusinessMessageAlbumCallback;
  class TdOnForwardMessagesCallback;
  class TdOnDeleteFailedToSendMessageCallback;
  class TdOnEditMessageCallback;
  class TdOnEditInlineMessageCallback;
  class TdOnStopPollCallback;
  class TdOnStopBusinessPollCallback;
  class TdOnPostStoryCallback;
  class TdOnRepostStoryCallback;
  class TdOnGetStoryCallback;
  class TdOnOkQueryCallback;
  class TdOnGetReplyMessageCallback;
  class TdOnGetEditedMessageCallback;
  class TdOnGetCallbackQueryMessageCallback;
  class TdOnGetForumTopicInfoCallback;
  class TdOnGetMessagesCallback;
  class TdOnGetMenuButtonCallback;
  class TdOnGetMyCommandsCallback;
  class TdOnGetMyDefaultAdministratorRightsCallback;
  class TdOnGetMyNameCallback;
  class TdOnGetMyDescriptionCallback;
  class TdOnGetMyShortDescriptionCallback;
  class TdOnGetChatFullInfoCallback;
  class TdOnGetChatPinnedMessageCallback;
  class TdOnGetChatPinnedMessageToUnpinCallback;
  class TdOnGetGroupMembersCallback;
  class TdOnGetSupergroupMembersCallback;
  class TdOnGetSupergroupMemberCountCallback;
  class TdOnGetUserChatBoostsCallback;
  class TdOnGetGiftsCallback;
  class TdOnCreateInvoiceLinkCallback;
  class TdOnGetBotTokenCallback;
  class TdOnGetBotAccessSettingsCallback;
  class TdOnUpgradeGiftCallback;
  class TdOnGetStarAmountCallback;
  class TdOnGetReceivedGiftsCallback;
  class TdOnGetMyStarBalanceCallback;
  class TdOnGetStarTransactionsCallback;
  class TdOnReplacePrimaryChatInviteLinkCallback;
  class TdOnGetChatInviteLinkCallback;
  class TdOnGetGameHighScoresCallback;
  class TdOnAnswerWebAppQueryCallback;
  class TdOnAnswerGuestQueryCallback;
  class TdOnSavePreparedInlineMessageCallback;
  class TdOnSavePreparedKeyboardButtonCallback;
  class TdOnReturnFileCallback;
  class TdOnReturnStickerSetCallback;
  class TdOnGetStickerSetNameCallback;
  class TdOnGetStickersCallback;
  class TdOnDownloadFileCallback;
  class TdOnCancelDownloadFileCallback;
  class TdOnSendCustomRequestCallback;

  void on_get_reply_message(int64 chat_id, object_ptr<td_api::message> reply_to_message);

  void on_get_edited_message(object_ptr<td_api::message> edited_message);

  void on_get_callback_query_message(object_ptr<td_api::message> message, int64 user_id, int state);

  void get_sticker_set_names(td::vector<int64> sticker_set_ids, td::Promise<td::Unit> &&promise);

  void on_get_sticker_set_name(int64 set_id, const td::string &name);

  class TdQueryCallback {
   public:
    virtual void on_result(object_ptr<td_api::Object> result) = 0;
    TdQueryCallback() = default;
    TdQueryCallback(const TdQueryCallback &) = delete;
    TdQueryCallback &operator=(const TdQueryCallback &) = delete;
    TdQueryCallback(TdQueryCallback &&) = delete;
    TdQueryCallback &operator=(TdQueryCallback &&) = delete;
    virtual ~TdQueryCallback() = default;
  };

  struct InputReplyParameters {
    td::string reply_in_chat_id;
    int64 reply_to_message_id = 0;
    int32 reply_to_ephemeral_message_id = 0;
    bool allow_sending_without_reply = false;
    object_ptr<td_api::inputTextQuote> quote;
    int32 checklist_task_id = 0;
    td::string poll_option_id;
  };

  struct CheckedReplyParameters {
    int64 reply_in_chat_id = 0;
    int64 reply_to_message_id = 0;
    int32 reply_to_ephemeral_message_id = 0;
    object_ptr<td_api::inputTextQuote> quote;
    int32 checklist_task_id = 0;
    td::string poll_option_id;
  };

  struct EphemeralMessageParameters {
    int64 receiver_user_id = 0;
    int64 callback_query_id = 0;
    bool replace_callback_query_message = false;
  };

  struct UserInfo;
  struct ChatInfo;
  struct BotCommandScope;
  struct BotUserIds;

  enum class AccessRights { Read, ReadMembers, Edit, Write };

  template <class OnSuccess>
  class TdOnCheckUserCallback;
  template <class OnSuccess>
  class TdOnCheckUserNoFailCallback;
  template <class OnSuccess>
  class TdOnCheckChatCallback;
  template <class OnSuccess>
  class TdOnCheckChatNoFailCallback;
  template <class OnSuccess>
  class TdOnCheckMessageCallback;
  template <class OnSuccess>
  class TdOnCheckMessagesCallback;
  template <class OnSuccess>
  class TdOnCheckForumTopicCallback;
  template <class OnSuccess>
  class TdOnCheckBusinessConnectionCallback;
  template <class OnSuccess>
  class TdOnCheckRemoteFileIdCallback;
  template <class OnSuccess>
  class TdOnGetChatMemberCallback;

  template <class OnSuccess>
  class TdOnSearchStickerSetCallback;

  class TdOnResolveBotUsernameCallback;

  template <class OnSuccess>
  void check_user(int64 user_id, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_user_no_fail(int64 user_id, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  static void check_user_read_access(const UserInfo *user_info, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_chat_access(int64 chat_id, AccessRights access_rights, const ChatInfo *chat_info, PromisedQueryPtr query,
                         OnSuccess on_success) const;

  template <class OnSuccess>
  void check_chat(td::Slice chat_id_str, AccessRights access_rights, PromisedQueryPtr query, OnSuccess on_success,
                  bool allow_unknown_user = false);

  template <class OnSuccess>
  void check_chat_no_fail(td::Slice chat_id_str, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_message_topic(td::Slice chat_id_str, int32 forum_topic_id, int64 direct_messages_topic_id,
                           PromisedQueryPtr query, OnSuccess on_success, bool allow_unknown_user = false);

  static td::Result<int64> get_business_connection_chat_id(td::Slice chat_id_str);

  template <class OnSuccess>
  void check_business_connection(const td::string &business_connection_id, PromisedQueryPtr query,
                                 OnSuccess on_success);

  template <class OnSuccess>
  void check_business_connection_chat_id(const td::string &business_connection_id, const td::string &chat_id_str,
                                         PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_bot_command_scope(BotCommandScope &&scope, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_remote_file_id(td::string file_id, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_message(td::Slice chat_id_str, int64 message_id, bool allow_empty, AccessRights access_rights,
                     td::Slice message_type, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_messages(td::Slice chat_id_str, td::vector<int64> message_ids, bool allow_empty,
                      AccessRights access_rights, td::Slice message_type, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void check_reply_parameters(td::Slice chat_id_str, InputReplyParameters &&reply_parameters, int32 forum_topic_id,
                              int64 direct_messages_topic_id, PromisedQueryPtr query, OnSuccess on_success,
                              bool allow_unknown_user = false);

  template <class OnSuccess>
  void resolve_sticker_set(const td::string &sticker_set_name, PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void resolve_reply_markup_bot_usernames(object_ptr<td_api::ReplyMarkup> reply_markup, PromisedQueryPtr query,
                                          OnSuccess on_success);

  template <class OnSuccess>
  void resolve_inline_query_results_bot_usernames(td::vector<object_ptr<td_api::InputInlineQueryResult>> results,
                                                  PromisedQueryPtr query, OnSuccess on_success);

  template <class OnSuccess>
  void get_chat_member(int64 chat_id, int64 user_id, PromisedQueryPtr query, OnSuccess on_success);

  void send_request(object_ptr<td_api::Function> &&f, td::unique_ptr<TdQueryCallback> handler);

  void do_send_request(object_ptr<td_api::Function> &&f, td::unique_ptr<TdQueryCallback> handler);

  static object_ptr<td_api::Object> execute(object_ptr<td_api::Function> &&f);

  void on_update(object_ptr<td_api::Object> result);

  void on_result(td::uint64 id, object_ptr<td_api::Object> result);

  void on_tdlib_context(td::uint64 context);

  void on_update_authorization_state();

  void log_out(int32 error_code, td::Slice error_message);

  void on_closed();

  void finish_closing();

  void clear_tqueue();

  void do_send(PromisedQueryPtr query, bool check_flood_limits);

  bool is_restart_in_progress() const;

  bool can_finish_restart_pause() const;

  bool can_close_for_restart() const;

  void check_restart();

  void on_restart_network_disabled(td::uint64 restart_generation, bool is_ok);

  void on_webhook_paused(td::uint64 restart_generation, bool is_ok);

  void cancel_restart(RestartFailReason reason, td::Slice message);

  td::string get_bot_label() const;

  void on_start_option_set(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  void on_restart_session_count(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  void prepare_hot_restart(int64 session_count);

  // sends no new queries to the main session #0 and starts the relay of updates; the preparation ends, when #0 has no
  // queries in flight and the relay is clean
  void prepare_first_session_handover();

  void on_successor_key_requested(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  // error is the reason of a failed key step for the log
  void finish_restart_preparation(BotMetrics::KeyStepResult result, td::Slice error = td::Slice());

  void on_first_session_excluded(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  // the answer to xrelay_updates: the clean point of the relay of updates (td-patch 0008)
  void on_relay_clean(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  void start_hot_retirement();

  void on_restart_retired(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  void on_first_session_released(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  void save_restart_database();

  void on_restart_database_saved(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  void on_restart_database_copied(td::uint64 restart_generation, td::Result<td::int64> r_size);

  void reset_hot_restart_options(bool need_reset_retirement);

  void process_pending_updates();

  bool is_dropped_by_retirement(const td_api::Object &update) const;

  // a message of updateNewMessage, which the instance received again outside of the overlap of a hot handover: its
  // outcome is counted when it is handled and logged if its repeat was logged
  enum class RepeatMark : td::int8 { None, Counted, Logged };

  RepeatMark track_message_id(const td_api::Object &update, bool is_dropped);

  // returns the Bot API identifier of a server message of a private chat or a basic group, which are in the common
  // message box of the bot, or 0 for other messages
  int32 get_common_box_message_id(int64 chat_id, int64 message_id) const;

  void on_repeated_message_outcome(int64 message_id, RepeatMark repeat_mark, MessageGapDetector::RepeatOutcome outcome,
                                   td::Slice skip_reason, int64 update_id);

  // counts a repeated message of the type "message", which an instance of the bot queued before, and logs it, if it
  // had no repeat mark, because it was received during the overlap of a hot handover; see process_new_message_queue
  void on_already_queued_message(int32 message_id, RepeatMark repeat_mark);

  // a received message was dropped, because the TDLib instance is closing; see get_closing_drop_line
  void on_closing_message_drop(int32 message_id);

  // returns "Dropped <n> received messages <ids> and <m> callback queries while closing" or an empty string
  td::string get_closing_drop_line() const;

  void on_connected();

  // the gate of the old instance of a hot handover: it is closed, when it gets no requests, has nothing to handle and
  // TDLib holds no update, which wasn't copied to the next instance
  void check_retired_close();

  void request_retired_relay_clean();
  void on_retired_relay_clean_answered(td::uint64 check_generation);
  bool is_test_authorization_held() const;
  static int test_held_authorization_count_;  // all Clients run on the same scheduler
  void on_retired_offline(td::uint64 check_generation, object_ptr<td_api::Object> result);
  void on_retired_relay_clean(td::uint64 check_generation, object_ptr<td_api::Object> result);

  // the next instance of a hot handover uses all main sessions and stops its relay of updates; only after it was
  // authorized, so that it took the copies of the old instance first
  void finish_successor_start();

  // returns true if the next instance continues the main sessions of this one (xcontinue_main_sessions of td-patch 0008)
  bool is_session_continuation_enabled() const;

  // closes the old instance of a hot handover; reason is empty for an idle instance and names the failure otherwise
  void close_retired(double now, td::Slice reason);

  void on_successor_single_session_cleared(td::uint64 restart_generation, object_ptr<td_api::Object> result);

  bool allow_update_before_authorization(const td_api::Object *update) const;

  void update_shared_unix_time_difference();

  void on_update_file(object_ptr<td_api::file> file);

  static bool to_bool(td::MutableSlice value);

  static bool is_reply_in_same_topic(const object_ptr<td_api::MessageTopic> &reply_topic_id,
                                     const object_ptr<td_api::MessageTopic> &topic_id);

  template <class T>
  static td::Result<td::vector<T>> get_array(td::JsonValue &&values, td::Slice class_name,
                                             td::Result<T> (*func)(td::JsonValue &&value));

  template <class T>
  static td::Result<td::vector<object_ptr<T>>> get_array_generic(
      td::JsonValue &&values, td::Slice class_name,
      const std::function<td::Result<object_ptr<T>>(td::JsonValue &&value)> &func);

  static object_ptr<td_api::InputMessageReplyTo> get_input_message_reply_to(CheckedReplyParameters &&reply_parameters);

  static object_ptr<td_api::InputMessageReplyTo> get_input_message_reply_to_unchecked(
      InputReplyParameters &&reply_parameters);

  static td::Result<InputReplyParameters> get_reply_parameters(const Query *query);

  static td::Result<InputReplyParameters> get_reply_parameters(td::JsonValue &&value);

  static td::Result<EphemeralMessageParameters> get_ephemeral_message_parameters(const Query *query);

  static td::Result<EphemeralMessageParameters> get_ephemeral_message_parameters(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::ButtonStyle>> get_button_style(td::Result<td::string> r_style,
                                                                      bool for_rich_message);

  static td::Result<object_ptr<td_api::KeyboardButtonType>> get_keyboard_button_type(td::JsonObject &object);

  static td::Result<object_ptr<td_api::keyboardButton>> get_keyboard_button(td::JsonValue &&button);

  static td::Result<object_ptr<td_api::InlineKeyboardButtonType>> get_inline_keyboard_button_type(
      td::JsonObject &object, BotUserIds *bot_user_ids);

  static td::Result<object_ptr<td_api::inlineKeyboardButton>> get_inline_keyboard_button(td::JsonValue &&button,
                                                                                         BotUserIds &bot_user_ids);

  static td::Result<object_ptr<td_api::inlineButton>> get_inline_button(td::JsonValue &&button);

  static td::Result<object_ptr<td_api::ReplyMarkup>> get_reply_markup(const Query *query, BotUserIds &bot_user_ids);

  static td::Result<object_ptr<td_api::ReplyMarkup>> get_reply_markup(td::JsonValue &&value, BotUserIds &bot_user_ids);

  static td::Result<object_ptr<td_api::SuggestedPostPrice>> get_suggested_post_price(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::inputSuggestedPostInfo>> get_input_suggested_post_info(const Query *query);

  static td::Result<object_ptr<td_api::inputSuggestedPostInfo>> get_input_suggested_post_info(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::labeledPricePart>> get_labeled_price_part(td::JsonValue &&value);

  static td::Result<td::vector<object_ptr<td_api::labeledPricePart>>> get_labeled_price_parts(td::JsonValue &&value);

  static td::Result<int64> get_suggested_tip_amount(td::JsonValue &&value);

  static td::Result<td::vector<int64>> get_suggested_tip_amounts(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::shippingOption>> get_shipping_option(td::JsonValue &&option);

  static td::Result<td::vector<object_ptr<td_api::shippingOption>>> get_shipping_options(const Query *query);

  td::Result<object_ptr<td_api::InputMessageContent>> get_input_message_content(
      const Query *query, td::JsonObject &object, bool is_input_message_content_required) const;

  static object_ptr<td_api::ChatAction> get_chat_action(const Query *query);

  static td::string get_local_file_path(td::Slice file_uri);

  object_ptr<td_api::InputFile> get_input_file(const Query *query, td::Slice field_name, bool force_file = false) const;

  object_ptr<td_api::InputFile> get_input_file(const Query *query, td::Slice field_name, td::Slice file_id,
                                               bool force_file) const;

  object_ptr<td_api::inputThumbnail> get_input_thumbnail(const Query *query) const;

  td::Result<object_ptr<td_api::inputThumbnail>> get_input_thumbnail(const Query *query, const td::JsonObject &object,
                                                                     bool allow_legacy = false) const;

  static td::Result<object_ptr<td_api::inlineQueryResultsButton>> get_inline_query_results_button(
      td::JsonValue &&value);

  static td::Result<object_ptr<td_api::inlineQueryResultsButton>> get_inline_query_results_button(
      td::MutableSlice value);

  td::Result<object_ptr<td_api::InputInlineQueryResult>> get_inline_query_result(const Query *query,
                                                                                 BotUserIds &bot_user_ids) const;

  td::Result<object_ptr<td_api::InputInlineQueryResult>> get_inline_query_result(const Query *query,
                                                                                 td::JsonValue &&value,
                                                                                 BotUserIds &bot_user_ids) const;

  td::Result<td::vector<object_ptr<td_api::InputInlineQueryResult>>> get_inline_query_results(
      const Query *query, BotUserIds &bot_user_ids) const;

  struct BotCommandScope {
    object_ptr<td_api::BotCommandScope> scope_;
    td::string chat_id_;
    int64 user_id_ = 0;

    explicit BotCommandScope(object_ptr<td_api::BotCommandScope> scope, td::string chat_id = td::string(),
                             int64 user_id = 0)
        : scope_(std::move(scope)), chat_id_(std::move(chat_id)), user_id_(user_id) {
    }
  };

  static td::Result<BotCommandScope> get_bot_command_scope(const Query *query);

  static td::Result<BotCommandScope> get_bot_command_scope(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::botCommand>> get_bot_command(td::JsonValue &&value);

  static td::Result<td::vector<object_ptr<td_api::botCommand>>> get_bot_commands(const Query *query);

  static td::Result<object_ptr<td_api::botMenuButton>> get_bot_menu_button(const Query *query);

  static td::Result<object_ptr<td_api::botMenuButton>> get_bot_menu_button(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::chatAdministratorRights>> get_chat_administrator_rights(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::chatAdministratorRights>> get_chat_administrator_rights(const Query *query);

  static td::Result<object_ptr<td_api::maskPosition>> get_mask_position(const Query *query, td::Slice field_name);

  static td::Result<object_ptr<td_api::maskPosition>> get_mask_position(td::JsonValue &&value);

  static int32 mask_point_to_index(const object_ptr<td_api::MaskPoint> &mask_point);

  static object_ptr<td_api::MaskPoint> mask_index_to_point(int32 index);

  static td::Result<td::string> get_sticker_emojis(td::JsonValue &&value);

  static td::Result<td::string> get_sticker_emojis(td::MutableSlice emoji_list);

  static td::Result<object_ptr<td_api::StickerFormat>> get_sticker_format(td::Slice sticker_format);

  td::Result<object_ptr<td_api::newSticker>> get_legacy_new_sticker(const Query *query) const;

  td::Result<object_ptr<td_api::newSticker>> get_new_sticker(const Query *query) const;

  td::Result<object_ptr<td_api::newSticker>> get_new_sticker(const Query *query, td::JsonValue &&value,
                                                             td::Slice default_sticker_format) const;

  td::Result<td::vector<object_ptr<td_api::newSticker>>> get_new_stickers(const Query *query) const;

  static td::Result<object_ptr<td_api::InputFile>> get_sticker_input_file(const Query *query,
                                                                          td::Slice field_name = "sticker");

  static td::Result<td::string> get_passport_element_hash(td::Slice encoded_hash);

  static td::Result<object_ptr<td_api::InputPassportElementErrorSource>> get_passport_element_error_source(
      td::JsonObject &object);

  static td::Result<object_ptr<td_api::inputPassportElementError>> get_passport_element_error(td::JsonValue &&value);

  static td::Result<td::vector<object_ptr<td_api::inputPassportElementError>>> get_passport_element_errors(
      const Query *query);

  static td::JsonValue get_input_entities(const Query *query, td::Slice field_name);

  static td::Result<object_ptr<td_api::formattedText>> get_caption(const Query *query);

  static td::Result<object_ptr<td_api::TextEntityType>> get_text_entity_type(td::JsonObject &object);

  static td::Result<object_ptr<td_api::textEntity>> get_text_entity(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::formattedText>> get_formatted_text(td::string text, td::string parse_mode,
                                                                          td::JsonValue &&input_entities);

  static object_ptr<td_api::linkPreviewOptions> get_link_preview_options(bool disable_web_page_preview);

  static td::Result<object_ptr<td_api::linkPreviewOptions>> get_link_preview_options(const Query *query);

  static td::Result<object_ptr<td_api::linkPreviewOptions>> get_link_preview_options(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::inputMessageText>> get_input_message_text(const Query *query);

  static td::Result<object_ptr<td_api::inputMessageText>> get_input_message_text(
      td::string text, object_ptr<td_api::linkPreviewOptions> link_preview_options, td::string parse_mode,
      td::JsonValue &&input_entities);

  static td::Result<object_ptr<td_api::pageBlockCaption>> get_page_block_caption(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::pageBlockTableCell>> get_page_block_table_cell(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::RichText>> get_rich_text(td::JsonValue &&value);

  td::Result<td_api::object_ptr<td_api::inputPageBlockListItem>> get_input_page_block_list_item(
      const Query *query, td::JsonValue &&value) const;

  td::Result<object_ptr<td_api::InputPageBlock>> get_input_page_block(const Query *query, td::JsonValue &&value) const;

  td::Result<td::vector<object_ptr<td_api::InputPageBlock>>> get_input_page_blocks(const Query *query,
                                                                                   td::JsonValue &&value) const;

  td::Result<object_ptr<td_api::inputRichMessage>> get_input_rich_message(const Query *query) const;

  td::Result<object_ptr<td_api::inputRichMessage>> get_input_rich_message(const Query *query,
                                                                          td::JsonValue &&value) const;

  static td::Result<object_ptr<td_api::location>> get_location(const Query *query);

  static td::Result<object_ptr<td_api::location>> get_location(const td::JsonObject &object);

  static td::Result<object_ptr<td_api::venue>> get_venue(const td::JsonObject &object);

  static td::Result<object_ptr<td_api::chatPermissions>> get_chat_permissions(const Query *query, bool &allow_legacy,
                                                                              bool use_independent_chat_permissions);

  static td::Result<object_ptr<td_api::inputAnimation>> get_input_animation(
      const td::JsonObject &object, object_ptr<td_api::InputFile> &&input_file,
      object_ptr<td_api::inputThumbnail> &&input_thumbnail);

  static td::Result<object_ptr<td_api::inputAudio>> get_input_audio(
      const td::JsonObject &object, object_ptr<td_api::InputFile> &&input_file,
      object_ptr<td_api::inputThumbnail> &&input_thumbnail);

  td::Result<object_ptr<td_api::inputPhoto>> get_input_photo(const Query *query, const td::JsonObject &object,
                                                             object_ptr<td_api::InputFile> &&input_file,
                                                             bool is_live) const;

  td::Result<object_ptr<td_api::inputVideo>> get_input_video(
      const Query *query, const td::JsonObject &object, object_ptr<td_api::InputFile> &&input_file,
      object_ptr<td_api::inputThumbnail> &&input_thumbnail) const;

  static td::Result<object_ptr<td_api::inputVoiceNote>> get_input_voice_note(
      const td::JsonObject &object, object_ptr<td_api::InputFile> &&input_file);

  static td::Result<object_ptr<td_api::inputChecklistTask>> get_input_checklist_task(td::JsonValue &&input_task);

  td::Result<object_ptr<td_api::inputChecklist>> get_input_checklist(const Query *query,
                                                                     td::JsonValue &&input_checklist) const;

  td::Result<object_ptr<td_api::inputChecklist>> get_input_checklist(const Query *query, td::Slice field_name) const;

  td::Result<object_ptr<td_api::InputMessageContent>> get_input_media(const Query *query, td::JsonValue &&input_media,
                                                                      bool for_album) const;

  td::Result<object_ptr<td_api::InputMessageContent>> get_input_media(const Query *query, const td::JsonObject &object,
                                                                      const td::string &type,
                                                                      object_ptr<td_api::formattedText> &&caption,
                                                                      bool show_caption_above_media, bool has_spoiler,
                                                                      bool for_album, bool for_rich_message) const;

  td::Result<object_ptr<td_api::InputMessageContent>> get_input_media(const Query *query, td::Slice field_name) const;

  td::Result<object_ptr<td_api::InputPollMedia>> get_input_poll_media(const Query *query, td::JsonValue &&input_media,
                                                                      bool for_option) const;

  td::Result<object_ptr<td_api::InputPollMedia>> get_input_poll_media(const Query *query, td::Slice field_name) const;

  td::Result<object_ptr<td_api::inputRichMessageMedia>> get_input_rich_message_media(const Query *query,
                                                                                     td::JsonValue &&input_media) const;

  td::Result<td::vector<object_ptr<td_api::inputRichMessageMedia>>> get_input_rich_message_medias(
      const Query *query, td::JsonValue &&value) const;

  td::Result<td::vector<object_ptr<td_api::InputMessageContent>>> get_input_message_contents(
      const Query *query, td::Slice field_name) const;

  td::Result<object_ptr<td_api::inputPaidMedia>> get_input_paid_media(const Query *query,
                                                                      td::JsonValue &&input_media) const;

  td::Result<object_ptr<td_api::inputPaidMedia>> get_input_paid_media(const Query *query, td::Slice field_name) const;

  td::Result<td::vector<object_ptr<td_api::inputPaidMedia>>> get_paid_media(const Query *query,
                                                                            td::Slice field_name) const;

  td::Result<object_ptr<td_api::inputMessageInvoice>> get_input_message_invoice(const Query *query) const;

  static object_ptr<td_api::messageSendOptions> get_message_send_options(
      bool disable_notification, bool protect_content, bool allow_paid_broadcast, int64 effect_id,
      object_ptr<td_api::inputSuggestedPostInfo> &&input_suggested_post_info);

  td::Result<td::vector<object_ptr<td_api::inputPollOption>>> get_input_poll_options(const Query *query) const;

  static td::Result<object_ptr<td_api::ReactionType>> get_reaction_type(td::JsonValue &&value);

  static td::Result<td::vector<object_ptr<td_api::ReactionType>>> get_reaction_types(const Query *query);

  static td::Result<object_ptr<td_api::InputStoryAreaType>> get_input_story_area_type(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::inputStoryArea>> get_input_story_area(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::inputStoryAreas>> get_input_story_areas(const Query *query);

  td::Result<object_ptr<td_api::InputChatPhoto>> get_input_chat_photo(const Query *query, td::JsonValue &&value) const;

  td::Result<object_ptr<td_api::InputChatPhoto>> get_input_chat_photo(const Query *query) const;

  td::Result<object_ptr<td_api::InputStoryContent>> get_input_story_content(const Query *query,
                                                                            td::JsonValue &&value) const;

  td::Result<object_ptr<td_api::InputStoryContent>> get_input_story_content(const Query *query) const;

  static td::Result<object_ptr<td_api::acceptedGiftTypes>> get_accepted_gift_types(td::JsonValue &&value);

  static td::Result<object_ptr<td_api::acceptedGiftTypes>> get_accepted_gift_types(const Query *query);

  static int32 get_integer_arg(const Query *query, td::Slice field_name, int32 default_value,
                               int32 min_value = std::numeric_limits<int32>::min(),
                               int32 max_value = std::numeric_limits<int32>::max());

  static td::Result<td::MutableSlice> get_required_string_arg(const Query *query, td::Slice field_name);

  static int32 get_forum_topic_id(const Query *query, td::Slice field_name);

  static int64 get_message_id(const Query *query, td::Slice field_name = td::Slice("message_id"));

  static td::Result<td::vector<int64>> get_message_ids(const Query *query, size_t max_count,
                                                       td::Slice field_name = td::Slice("message_ids"));

  static td::Result<td::Slice> get_inline_message_id(const Query *query,
                                                     td::Slice field_name = td::Slice("inline_message_id"));

  static td::Result<int64> get_user_id(const Query *query, td::Slice field_name = td::Slice("user_id"));

  static td::Result<td::vector<int64>> get_user_ids(const Query *query, size_t max_count, td::Slice field_name);

  static td::Result<td::vector<td::string>> get_strings(const Query *query, size_t max_count, td::Slice field_name);

  void decrease_yet_unsent_message_count(int64 chat_id, int32 count);

  int64 extract_yet_unsent_message_query_id(int64 chat_id, int64 message_id);

  void on_message_send_succeeded(object_ptr<td_api::message> &&message, int64 old_message_id);

  void on_message_send_failed(int64 chat_id, int64 old_message_id, int64 new_message_id,
                              object_ptr<td_api::error> &&error);

  void on_story_send_succeeded(object_ptr<td_api::story> &&story, int64 old_story_id);

  void on_story_send_failed(int64 chat_id, int64 story_id, object_ptr<td_api::error> &&error);

  static bool init_methods();

  static bool is_local_method(td::Slice method);

  void on_cmd(PromisedQueryPtr query, bool force = false);

  td::Status process_get_me_query(PromisedQueryPtr &query);
  td::Status process_get_my_commands_query(PromisedQueryPtr &query);
  td::Status process_set_my_commands_query(PromisedQueryPtr &query);
  td::Status process_delete_my_commands_query(PromisedQueryPtr &query);
  td::Status process_get_my_default_administrator_rights_query(PromisedQueryPtr &query);
  td::Status process_set_my_default_administrator_rights_query(PromisedQueryPtr &query);
  td::Status process_get_my_name_query(PromisedQueryPtr &query);
  td::Status process_set_my_name_query(PromisedQueryPtr &query);
  td::Status process_set_my_profile_photo_query(PromisedQueryPtr &query);
  td::Status process_remove_my_profile_photo_query(PromisedQueryPtr &query);
  td::Status process_get_my_description_query(PromisedQueryPtr &query);
  td::Status process_set_my_description_query(PromisedQueryPtr &query);
  td::Status process_get_my_short_description_query(PromisedQueryPtr &query);
  td::Status process_set_my_short_description_query(PromisedQueryPtr &query);
  td::Status process_get_chat_menu_button_query(PromisedQueryPtr &query);
  td::Status process_set_chat_menu_button_query(PromisedQueryPtr &query);
  td::Status process_get_user_profile_photos_query(PromisedQueryPtr &query);
  td::Status process_get_user_profile_audios_query(PromisedQueryPtr &query);
  td::Status process_send_message_query(PromisedQueryPtr &query);
  td::Status process_send_rich_message_query(PromisedQueryPtr &query);
  td::Status process_send_animation_query(PromisedQueryPtr &query);
  td::Status process_send_audio_query(PromisedQueryPtr &query);
  td::Status process_send_dice_query(PromisedQueryPtr &query);
  td::Status process_send_document_query(PromisedQueryPtr &query);
  td::Status process_send_live_photo_query(PromisedQueryPtr &query);
  td::Status process_send_photo_query(PromisedQueryPtr &query);
  td::Status process_send_sticker_query(PromisedQueryPtr &query);
  td::Status process_send_video_query(PromisedQueryPtr &query);
  td::Status process_send_video_note_query(PromisedQueryPtr &query);
  td::Status process_send_voice_query(PromisedQueryPtr &query);
  td::Status process_send_paid_media_query(PromisedQueryPtr &query);
  td::Status process_send_game_query(PromisedQueryPtr &query);
  td::Status process_send_invoice_query(PromisedQueryPtr &query);
  td::Status process_send_location_query(PromisedQueryPtr &query);
  td::Status process_send_venue_query(PromisedQueryPtr &query);
  td::Status process_send_contact_query(PromisedQueryPtr &query);
  td::Status process_send_poll_query(PromisedQueryPtr &query);
  td::Status process_stop_poll_query(PromisedQueryPtr &query);
  td::Status process_send_checklist_query(PromisedQueryPtr &query);
  td::Status process_copy_message_query(PromisedQueryPtr &query);
  td::Status process_copy_messages_query(PromisedQueryPtr &query);
  td::Status process_forward_message_query(PromisedQueryPtr &query);
  td::Status process_forward_messages_query(PromisedQueryPtr &query);
  td::Status process_send_media_group_query(PromisedQueryPtr &query);
  td::Status process_send_chat_action_query(PromisedQueryPtr &query);
  td::Status process_send_message_draft_query(PromisedQueryPtr &query);
  td::Status process_send_rich_message_draft_query(PromisedQueryPtr &query);
  td::Status process_set_message_reaction_query(PromisedQueryPtr &query);
  td::Status process_edit_message_text_query(PromisedQueryPtr &query);
  td::Status process_edit_message_live_location_query(PromisedQueryPtr &query);
  td::Status process_edit_message_media_query(PromisedQueryPtr &query);
  td::Status process_edit_message_caption_query(PromisedQueryPtr &query);
  td::Status process_edit_message_checklist_query(PromisedQueryPtr &query);
  td::Status process_edit_message_reply_markup_query(PromisedQueryPtr &query);
  td::Status process_edit_ephemeral_message_text_query(PromisedQueryPtr &query);
  td::Status process_edit_ephemeral_message_media_query(PromisedQueryPtr &query);
  td::Status process_edit_ephemeral_message_caption_query(PromisedQueryPtr &query);
  td::Status process_edit_ephemeral_message_reply_markup_query(PromisedQueryPtr &query);
  td::Status process_delete_message_query(PromisedQueryPtr &query);
  td::Status process_delete_messages_query(PromisedQueryPtr &query);
  td::Status process_delete_ephemeral_message_query(PromisedQueryPtr &query);
  td::Status process_delete_message_reaction_query(PromisedQueryPtr &query);
  td::Status process_delete_all_message_reactions_query(PromisedQueryPtr &query);
  td::Status process_post_story_query(PromisedQueryPtr &query);
  td::Status process_repost_story_query(PromisedQueryPtr &query);
  td::Status process_edit_story_query(PromisedQueryPtr &query);
  td::Status process_delete_story_query(PromisedQueryPtr &query);
  td::Status process_create_invoice_link_query(PromisedQueryPtr &query);
  td::Status process_get_my_star_balance_query(PromisedQueryPtr &query);
  td::Status process_get_star_transactions_query(PromisedQueryPtr &query);
  td::Status process_refund_star_payment_query(PromisedQueryPtr &query);
  td::Status process_edit_user_star_subscription_query(PromisedQueryPtr &query);
  td::Status process_get_available_gifts_query(PromisedQueryPtr &query);
  td::Status process_send_gift_query(PromisedQueryPtr &query);
  td::Status process_gift_premium_subscription_query(PromisedQueryPtr &query);
  td::Status process_get_managed_bot_token_query(PromisedQueryPtr &query);
  td::Status process_replace_managed_bot_token_query(PromisedQueryPtr &query);
  td::Status process_get_managed_bot_access_settings_query(PromisedQueryPtr &query);
  td::Status process_set_managed_bot_access_settings_query(PromisedQueryPtr &query);
  td::Status process_verify_user_query(PromisedQueryPtr &query);
  td::Status process_verify_chat_query(PromisedQueryPtr &query);
  td::Status process_remove_user_verification_query(PromisedQueryPtr &query);
  td::Status process_remove_chat_verification_query(PromisedQueryPtr &query);
  td::Status process_set_game_score_query(PromisedQueryPtr &query);
  td::Status process_get_game_high_scores_query(PromisedQueryPtr &query);
  td::Status process_answer_web_app_query_query(PromisedQueryPtr &query);
  td::Status process_answer_guest_query_query(PromisedQueryPtr &query);
  td::Status process_answer_inline_query_query(PromisedQueryPtr &query);
  td::Status process_answer_chat_join_request_query_query(PromisedQueryPtr &query);
  td::Status process_send_chat_join_request_web_app_query(PromisedQueryPtr &query);
  td::Status process_save_prepared_inline_message_query(PromisedQueryPtr &query);
  td::Status process_save_prepared_keyboard_button_query(PromisedQueryPtr &query);
  td::Status process_answer_callback_query_query(PromisedQueryPtr &query);
  td::Status process_answer_shipping_query_query(PromisedQueryPtr &query);
  td::Status process_answer_pre_checkout_query_query(PromisedQueryPtr &query);
  td::Status process_export_chat_invite_link_query(PromisedQueryPtr &query);
  td::Status process_create_chat_invite_link_query(PromisedQueryPtr &query);
  td::Status process_create_chat_subscription_invite_link_query(PromisedQueryPtr &query);
  td::Status process_edit_chat_invite_link_query(PromisedQueryPtr &query);
  td::Status process_edit_chat_subscription_invite_link_query(PromisedQueryPtr &query);
  td::Status process_revoke_chat_invite_link_query(PromisedQueryPtr &query);
  td::Status process_get_business_connection_query(PromisedQueryPtr &query);
  td::Status process_read_business_message_query(PromisedQueryPtr &query);
  td::Status process_delete_business_messages_query(PromisedQueryPtr &query);
  td::Status process_set_business_account_name_query(PromisedQueryPtr &query);
  td::Status process_set_business_account_username_query(PromisedQueryPtr &query);
  td::Status process_set_business_account_bio_query(PromisedQueryPtr &query);
  td::Status process_set_business_account_profile_photo_query(PromisedQueryPtr &query);
  td::Status process_remove_business_account_profile_photo_query(PromisedQueryPtr &query);
  td::Status process_set_business_account_gift_settings_query(PromisedQueryPtr &query);
  td::Status process_get_business_account_star_balance_query(PromisedQueryPtr &query);
  td::Status process_transfer_business_account_stars_query(PromisedQueryPtr &query);
  td::Status process_get_business_account_gifts_query(PromisedQueryPtr &query);
  td::Status process_get_user_gifts_query(PromisedQueryPtr &query);
  td::Status process_get_chat_gifts_query(PromisedQueryPtr &query);
  td::Status process_convert_gift_to_stars_query(PromisedQueryPtr &query);
  td::Status process_upgrade_gift_query(PromisedQueryPtr &query);
  td::Status process_transfer_gift_query(PromisedQueryPtr &query);
  td::Status process_set_user_emoji_status_query(PromisedQueryPtr &query);
  td::Status process_get_chat_query(PromisedQueryPtr &query);
  td::Status process_get_user_personal_chat_messages_query(PromisedQueryPtr &query);
  td::Status process_set_chat_photo_query(PromisedQueryPtr &query);
  td::Status process_delete_chat_photo_query(PromisedQueryPtr &query);
  td::Status process_set_chat_title_query(PromisedQueryPtr &query);
  td::Status process_set_chat_permissions_query(PromisedQueryPtr &query);
  td::Status process_set_chat_description_query(PromisedQueryPtr &query);
  td::Status process_pin_chat_message_query(PromisedQueryPtr &query);
  td::Status process_unpin_chat_message_query(PromisedQueryPtr &query);
  td::Status process_unpin_all_chat_messages_query(PromisedQueryPtr &query);
  td::Status process_approve_suggested_post_query(PromisedQueryPtr &query);
  td::Status process_decline_suggested_post_query(PromisedQueryPtr &query);
  td::Status process_set_chat_sticker_set_query(PromisedQueryPtr &query);
  td::Status process_delete_chat_sticker_set_query(PromisedQueryPtr &query);
  td::Status process_get_forum_topic_icon_stickers_query(PromisedQueryPtr &query);
  td::Status process_create_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_edit_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_close_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_reopen_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_delete_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_unpin_all_forum_topic_messages_query(PromisedQueryPtr &query);
  td::Status process_edit_general_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_close_general_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_reopen_general_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_hide_general_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_unhide_general_forum_topic_query(PromisedQueryPtr &query);
  td::Status process_unpin_all_general_forum_topic_messages_query(PromisedQueryPtr &query);
  td::Status process_get_chat_member_query(PromisedQueryPtr &query);
  td::Status process_get_chat_administrators_query(PromisedQueryPtr &query);
  td::Status process_get_chat_member_count_query(PromisedQueryPtr &query);
  td::Status process_leave_chat_query(PromisedQueryPtr &query);
  td::Status process_promote_chat_member_query(PromisedQueryPtr &query);
  td::Status process_set_chat_administrator_custom_title_query(PromisedQueryPtr &query);
  td::Status process_set_chat_member_tag_query(PromisedQueryPtr &query);
  td::Status process_ban_chat_member_query(PromisedQueryPtr &query);
  td::Status process_restrict_chat_member_query(PromisedQueryPtr &query);
  td::Status process_unban_chat_member_query(PromisedQueryPtr &query);
  td::Status process_ban_chat_sender_chat_query(PromisedQueryPtr &query);
  td::Status process_unban_chat_sender_chat_query(PromisedQueryPtr &query);
  td::Status process_approve_chat_join_request_query(PromisedQueryPtr &query);
  td::Status process_decline_chat_join_request_query(PromisedQueryPtr &query);
  td::Status process_get_user_chat_boosts_query(PromisedQueryPtr &query);
  td::Status process_get_sticker_set_query(PromisedQueryPtr &query);
  td::Status process_get_custom_emoji_stickers_query(PromisedQueryPtr &query);
  td::Status process_upload_sticker_file_query(PromisedQueryPtr &query);
  td::Status process_create_new_sticker_set_query(PromisedQueryPtr &query);
  td::Status process_add_sticker_to_set_query(PromisedQueryPtr &query);
  td::Status process_replace_sticker_in_set_query(PromisedQueryPtr &query);
  td::Status process_set_sticker_set_title_query(PromisedQueryPtr &query);
  td::Status process_set_sticker_set_thumbnail_query(PromisedQueryPtr &query);
  td::Status process_set_custom_emoji_sticker_set_thumbnail_query(PromisedQueryPtr &query);
  td::Status process_delete_sticker_set_query(PromisedQueryPtr &query);
  td::Status process_set_sticker_position_in_set_query(PromisedQueryPtr &query);
  td::Status process_delete_sticker_from_set_query(PromisedQueryPtr &query);
  td::Status process_set_sticker_emoji_list_query(PromisedQueryPtr &query);
  td::Status process_set_sticker_keywords_query(PromisedQueryPtr &query);
  td::Status process_set_sticker_mask_position_query(PromisedQueryPtr &query);
  td::Status process_set_passport_data_errors_query(PromisedQueryPtr &query);
  td::Status process_send_custom_request_query(PromisedQueryPtr &query);
  td::Status process_answer_custom_query_query(PromisedQueryPtr &query);
  td::Status process_get_updates_query(PromisedQueryPtr &query);
  td::Status process_set_webhook_query(PromisedQueryPtr &query);
  td::Status process_get_webhook_info_query(PromisedQueryPtr &query);
  td::Status process_get_file_query(PromisedQueryPtr &query);

  void webhook_verified(td::string cached_ip_address) final;
  void webhook_success() final;
  void webhook_error(td::Status status) final;
  void webhook_closed(td::Status status) final;
  void hangup_shared() final;
  const td::HttpFile *get_webhook_certificate(const Query *query) const;
  int32 get_webhook_max_connections(const Query *query) const;
  static bool get_webhook_fix_ip_address(const Query *query);
  void do_set_webhook(PromisedQueryPtr query, bool was_deleted);
  void on_webhook_certificate_copied(td::Status status);
  void finish_set_webhook(PromisedQueryPtr query);
  void save_webhook() const;
  td::string get_webhook_certificate_path() const;

  void on_webhook_closed(td::Status status);

  void delete_last_send_message_time(int64 file_size, double max_delay);

  void do_send_message(object_ptr<td_api::InputMessageContent> input_message_content, PromisedQueryPtr query,
                       bool force = false);

  int64 get_send_message_query_id(PromisedQueryPtr query, bool is_multisend);

  void on_sent_message(object_ptr<td_api::message> &&message, int64 query_id);

  void on_sent_story(object_ptr<td_api::story> &&story, PromisedQueryPtr query);

  td::Status do_edit_ephemeral_message(object_ptr<td_api::InputMessageContent> input_message_content,
                                       PromisedQueryPtr &query);

  void do_get_file(object_ptr<td_api::file> file, PromisedQueryPtr query);

  bool is_file_being_downloaded(int32 file_id) const;
  void on_file_download(int32 file_id, td::Result<object_ptr<td_api::file>> r_file);

  void return_stickers(object_ptr<td_api::stickers> stickers, PromisedQueryPtr query);

  void return_gifts(td::vector<object_ptr<td_api::gift>> gifts, PromisedQueryPtr query);

  void return_received_gifts(object_ptr<td_api::receivedGifts> gifts, bool can_be_managed, PromisedQueryPtr query);

  void return_star_transactions(object_ptr<td_api::starTransactions> transactions, PromisedQueryPtr query);

  void return_chat_full_info(int64 chat_id, int64 pinned_message_id, PromisedQueryPtr query);

  void fix_reply_markup_bot_user_ids(object_ptr<td_api::ReplyMarkup> &reply_markup) const;
  void fix_inline_query_results_bot_user_ids(td::vector<object_ptr<td_api::InputInlineQueryResult>> &results) const;

  void resolve_bot_usernames(PromisedQueryPtr query, td::Promise<PromisedQueryPtr> on_success);
  void on_resolve_bot_username(const td::string &username, int64 user_id);

  void abort_long_poll(bool from_set_webhook);

  void fail_query_closing(PromisedQueryPtr &&query);

  void fail_query_flood_limit_exceeded(PromisedQueryPtr &&query);

  void fail_query_conflict(td::CSlice message, PromisedQueryPtr &&query);

  struct ClosingError {
    int code;
    int retry_after;
    td::CSlice message;
  };
  ClosingError get_closing_error();

  static int get_retry_after_time(td::Slice error_message);

  static void fail_query_with_error(PromisedQueryPtr query, int32 error_code, td::CSlice error_message,
                                    td::CSlice default_message = td::CSlice());

  static void fail_query_with_error(PromisedQueryPtr &&query, object_ptr<td_api::error> error,
                                    td::CSlice default_message = td::CSlice());

  static bool is_special_error_code(int32 error_code);

  class JsonUpdates;
  void do_get_updates(int32 offset, int32 limit, int32 timeout, PromisedQueryPtr query);

  void long_poll_wakeup(bool force_flag);

  void start_up() final;

  void raw_event(const td::Event::Raw &event) final;

  void loop() final;

  void timeout_expired() final;

  struct UserInfo {
    enum class Type { Regular, Deleted, Bot, Unknown };
    Type type = Type::Unknown;

    td::string first_name;
    td::string last_name;
    td::vector<td::string> active_usernames;
    td::string editable_username;
    td::string language_code;

    object_ptr<td_api::chatPhoto> photo;
    td::string bio;
    object_ptr<td_api::birthdate> birthdate;
    object_ptr<td_api::businessInfo> business_info;
    object_ptr<td_api::acceptedGiftTypes> accepted_gift_types;
    object_ptr<td_api::userRating> rating;
    object_ptr<td_api::audio> first_profile_audio;
    int64 personal_chat_id = 0;
    int64 paid_message_star_count = 0;
    int64 community_id = 0;

    bool have_access = false;
    bool can_join_groups = false;
    bool can_read_all_group_messages = false;
    bool can_connect_to_business = false;
    bool has_main_web_app = false;
    bool has_private_forwards = false;
    bool has_restricted_voice_and_video_messages = false;
    bool is_inline_bot = false;
    bool supports_guest_queries = false;
    bool is_premium = false;
    bool added_to_attachment_menu = false;
    bool has_topics = false;
    bool allows_users_to_create_topics = false;
    bool can_manage_bots = false;
    bool is_guard = false;
  };
  static void add_user(UserInfo *user_info, object_ptr<td_api::user> &&user);
  UserInfo *add_user_info(int64 user_id);
  const UserInfo *get_user_info(int64 user_id) const;

  struct GroupInfo {
    object_ptr<td_api::chatPhoto> photo;
    td::string description;
    td::string invite_link;
    int32 member_count = 0;
    bool left = false;
    bool kicked = false;
    bool is_active = false;
    int64 upgraded_to_supergroup_id = 0;
  };
  static void add_group(GroupInfo *group_info, object_ptr<td_api::basicGroup> &&group);
  GroupInfo *add_group_info(int64 group_id);
  const GroupInfo *get_group_info(int64 group_id) const;

  struct SupergroupInfo {
    td::vector<td::string> active_usernames;
    td::string editable_username;
    object_ptr<td_api::chatPhoto> photo;
    td::string description;
    td::string invite_link;
    int64 sticker_set_id = 0;
    int64 custom_emoji_sticker_set_id = 0;
    int32 date = 0;
    int32 slow_mode_delay = 0;
    int32 unrestrict_boost_count = 0;
    int64 linked_chat_id = 0;
    int64 direct_messages_chat_id = 0;
    int64 paid_message_star_count = 0;
    int64 guard_bot_user_id = 0;
    int64 community_id = 0;
    object_ptr<td_api::chatLocation> location;
    object_ptr<td_api::ChatMemberStatus> status;
    bool is_supergroup = false;
    bool is_forum = false;
    bool is_direct_messages = false;
    bool can_set_sticker_set = false;
    bool can_send_gift = false;
    bool is_all_history_available = false;
    bool has_location = false;
    bool join_to_send_messages = false;
    bool join_by_request = false;
    bool has_hidden_members = false;
    bool has_aggressive_anti_spam_enabled = false;
    bool has_paid_media_allowed = false;
  };
  static void add_supergroup(SupergroupInfo *supergroup_info, object_ptr<td_api::supergroup> &&supergroup);
  SupergroupInfo *add_supergroup_info(int64 supergroup_id);
  const SupergroupInfo *get_supergroup_info(int64 supergroup_id) const;

  struct ChatInfo {
    enum class Type { Private, Group, Supergroup, Unknown };
    Type type = Type::Unknown;
    td::string title;
    int32 message_auto_delete_time = 0;
    int64 emoji_status_custom_emoji_id = 0;
    int32 emoji_status_expiration_date = 0;
    int32 accent_color_id = -1;
    int32 profile_accent_color_id = -1;
    int64 background_custom_emoji_id = 0;
    int64 profile_background_custom_emoji_id = 0;
    object_ptr<td_api::upgradedGiftColors> upgraded_gift_colors;
    bool has_protected_content = false;
    int32 max_reaction_count = 0;
    object_ptr<td_api::chatAvailableReactionsSome> available_reactions;
    object_ptr<td_api::chatPhotoInfo> photo_info;
    object_ptr<td_api::chatPermissions> permissions;
    union {
      int64 user_id;
      int64 group_id;
      int64 supergroup_id;
    };
  };
  ChatInfo *add_chat(int64 chat_id);
  const ChatInfo *get_chat(int64 chat_id) const;

  struct CommunityInfo {
    td::string name;
  };
  static void add_community(CommunityInfo *community_info, object_ptr<td_api::community> &&community);
  CommunityInfo *add_community_info(int64 community_id);
  const CommunityInfo *get_community_info(int64 community_id) const;

  void set_chat_available_reactions(ChatInfo *chat_info,
                                    object_ptr<td_api::ChatAvailableReactions> &&available_reactions);

  enum class ChatType { Private, Group, Supergroup, Channel, Unknown };

  ChatType get_chat_type(int64 chat_id) const;

  td::string get_chat_description(int64 chat_id) const;

  struct MessageInfo {
    int64 id = 0;
    int64 sender_user_id = 0;
    int64 sender_chat_id = 0;
    int64 chat_id = 0;
    object_ptr<td_api::MessageSender> receiver_id;
    int32 date = 0;
    int32 edit_date = 0;
    int32 initial_send_date = 0;
    int32 sender_boost_count = 0;
    int32 ephemeral_message_id = 0;
    int64 paid_message_star_count = 0;
    int64 guest_query_id = 0;
    object_ptr<td_api::MessageOrigin> forward_origin;
    td::string author_signature;
    td::string sender_tag;
    td::unique_ptr<MessageInfo> business_reply_to_message;
    td::vector<td::unique_ptr<MessageInfo>> reference_messages;
    object_ptr<td_api::messageReplyToMessage> reply_to_message;
    object_ptr<td_api::messageReplyToStory> reply_to_story;
    object_ptr<td_api::MessageTopic> topic_id;
    int64 media_album_id = 0;
    int64 via_bot_user_id = 0;
    object_ptr<td_api::MessageSender> guest_bot_caller_id;
    object_ptr<td_api::MessageContent> content;
    object_ptr<td_api::suggestedPostInfo> suggested_post_info;
    object_ptr<td_api::ReplyMarkup> reply_markup;
    td::string business_connection_id;
    int64 sender_business_bot_user_id = 0;
    int64 effect_id = 0;

    bool can_be_saved = false;
    bool is_automatic_forward = false;
    bool is_from_offline = false;
    bool is_scheduled = false;
    bool is_paid_post = false;
    bool is_outgoing = false;
    bool is_self_destruct = false;
    bool is_imported = false;
    mutable bool is_content_changed = true;
  };

  struct BusinessConnection {
    td::string id_;
    int64 user_id_ = 0;
    int64 user_chat_id_ = 0;
    int32 date_ = 0;
    object_ptr<td_api::businessBotRights> rights_;
    bool is_enabled_ = false;
  };
  const BusinessConnection *add_business_connection(object_ptr<td_api::businessConnection> &&business_connection,
                                                    bool from_update);
  const BusinessConnection *get_business_connection(const td::string &connection_id) const;

  int64 get_same_chat_reply_to_message_id(const MessageInfo *message_info, bool only_explicit) const;

  static td::Slice get_sticker_type(const object_ptr<td_api::StickerType> &type);

  static td::Result<object_ptr<td_api::StickerType>> get_sticker_type(td::Slice type);

  static td::CSlice get_callback_data(const td_api::InlineKeyboardButtonType *type);

  static bool are_equal_suggested_post_prices(const td_api::SuggestedPostPrice *lhs,
                                              const td_api::SuggestedPostPrice *rhs);

  static void set_message_suggested_post_info(MessageInfo *message_info,
                                              object_ptr<td_api::suggestedPostInfo> &&suggested_post_info);

  static bool are_equal_inline_keyboard_buttons(const td_api::inlineKeyboardButton *lhs,
                                                const td_api::inlineKeyboardButton *rhs);

  static bool are_equal_inline_keyboards(const td_api::replyMarkupInlineKeyboard *lhs,
                                         const td_api::replyMarkupInlineKeyboard *rhs);

  static void set_message_reply_markup(MessageInfo *message_info, object_ptr<td_api::ReplyMarkup> &&reply_markup);

  static td::vector<int64> get_gift_sticker_set_ids(const object_ptr<td_api::gift> &gift);

  static td::vector<int64> get_upgraded_gift_sticker_set_ids(const object_ptr<td_api::upgradedGift> &gift);

  static td::vector<int64> get_sent_gift_sticker_set_ids(const object_ptr<td_api::SentGift> &gift);

  static td::vector<int64> get_message_content_sticker_set_ids(const object_ptr<td_api::MessageContent> &content);

  static td::vector<int64> get_poll_media_sticker_set_ids(const object_ptr<td_api::PollMedia> &media);

  static td::vector<int64> get_message_sticker_set_ids(const MessageInfo *message_info);

  td::string get_sticker_set_name(int64 sticker_set_id) const;

  int64 choose_added_member_id(const td_api::messageChatAddMembers *message_add_members) const;

  // skip_reason, if not null, is set to "outgoing" or "older than a day", if the message is skipped for that reason
  bool need_skip_update_message(int64 chat_id, const MessageInfo *message_info, bool is_edited,
                                td::Slice *skip_reason = nullptr) const;

  void json_store_file(td::JsonObjectScope &object, const td_api::file *file, bool with_path = false) const;

  void json_store_thumbnail(td::JsonObjectScope &object, const td_api::thumbnail *thumbnail) const;

  static void json_store_callback_query_payload(td::JsonObjectScope &object,
                                                const td_api::CallbackQueryPayload *payload);

  static void json_store_administrator_rights(td::JsonObjectScope &object,
                                              const td_api::chatAdministratorRights *rights, ChatType chat_type);

  static void json_store_permissions(td::JsonObjectScope &object, const td_api::chatPermissions *permissions);

  static void json_store_rarity(td::JsonObjectScope &object, const td_api::UpgradedGiftAttributeRarity *rarity);

  static void json_store_style(td::JsonObjectScope &object, const td_api::ButtonStyle *style, bool for_rich_message);

  static void json_store_inline_keyboard_button_type(td::JsonObjectScope &object,
                                                     const td_api::InlineKeyboardButtonType *button_type,
                                                     bool for_rich_message);

  static void json_store_horizontal_alignment(td::JsonObjectScope &object,
                                              const td_api::PageBlockHorizontalAlignment *alignment);

  void json_store_message_sender(td::JsonObjectScope &object, const object_ptr<td_api::MessageSender> &sender,
                                 td::Slice user_field_name, td::Slice chat_field_name,
                                 int64 backward_compatibility_user_id = 0) const;

  td::unique_ptr<MessageInfo> delete_message(int64 chat_id, int64 message_id, bool only_from_cache);

  void add_new_message(object_ptr<td_api::message> &&message, bool is_edited,
                       RepeatMark repeat_mark = RepeatMark::None);

  void process_new_message_queue(int64 chat_id, int state);

  void add_new_business_message(object_ptr<td_api::updateNewBusinessMessage> &&update);

  void add_business_message_edited(object_ptr<td_api::updateBusinessMessageEdited> &&update);

  void process_new_business_message_queue(const td::string &connection_id, int state);

  void add_new_guest_query(object_ptr<td_api::updateNewGuestQuery> &&update);

  void process_new_guest_query_queue(int64 chat_id, int state);

  struct MessageFullId {
    int64 chat_id;
    int64 message_id;

    MessageFullId() : chat_id(0), message_id(0) {
    }
    MessageFullId(int64 chat_id, int64 message_id) : chat_id(chat_id), message_id(message_id) {
    }

    bool operator==(const MessageFullId &other) const {
      return chat_id == other.chat_id && message_id == other.message_id;
    }
  };

  struct MessageFullIdHash {
    td::uint32 operator()(MessageFullId message_full_id) const {
      return td::Hash<int64>()(message_full_id.chat_id) * 2023654985u + td::Hash<int64>()(message_full_id.message_id);
    }
  };

  const MessageInfo *add_message(object_ptr<td_api::message> &&message, bool force_update_content = false);

  const MessageInfo *add_message(td::unique_ptr<MessageInfo> &&new_message_info, bool force_update_content);

  td::unique_ptr<MessageInfo> create_message(object_ptr<td_api::message> message);

  const MessageInfo *get_message(int64 chat_id, int64 message_id, bool force_cache) const;

  MessageInfo *get_message_editable(int64 chat_id, int64 message_id);

  td::unique_ptr<MessageInfo> create_business_message(td::string business_connection_id,
                                                      object_ptr<td_api::businessMessage> &&message);

  void update_message_content(int64 chat_id, int64 message_id, object_ptr<td_api::MessageContent> &&content);

  void on_update_message_suggested_post_info(int64 chat_id, int64 message_id,
                                             object_ptr<td_api::suggestedPostInfo> &&suggested_post_info);

  void on_update_message_edited(int64 chat_id, int64 message_id, int32 edit_date,
                                object_ptr<td_api::ReplyMarkup> &&reply_markup);

  int32 get_unix_time() const;

  int64 get_implicit_reply_to_message_id(int64 chat_id, int64 message_id,
                                         const object_ptr<td_api::MessageTopic> &topic_id) const;

  const MessageInfo *get_reply_to_message_info(const MessageInfo *message_info, int64 message_id) const;

  static int32 get_forum_topic_id(const object_ptr<td_api::MessageTopic> &topic_id);

  static int64 as_tdlib_message_id(int32 message_id);

  static int32 as_client_message_id(int64 message_id);

  static int32 as_client_message_id_unchecked(int64 message_id);

  static int64 get_supergroup_chat_id(int64 supergroup_id);

  static int64 get_basic_group_chat_id(int64 basic_group_id);

  static int64 get_status_custom_emoji_id(const object_ptr<td_api::emojiStatus> &emoji_status);

  static bool is_topic_message(const object_ptr<td_api::MessageTopic> &topic);

  void add_update_poll(object_ptr<td_api::updatePoll> &&update);

  void add_update_poll_answer(object_ptr<td_api::updatePollAnswer> &&update);

  void add_new_inline_query(int64 inline_query_id, int64 sender_user_id, object_ptr<td_api::location> location,
                            object_ptr<td_api::ChatType> chat_type, const td::string &query, const td::string &offset);

  void add_new_chosen_inline_result(int64 sender_user_id, object_ptr<td_api::location> location,
                                    const td::string &query, const td::string &result_id,
                                    const td::string &inline_message_id);

  void add_new_callback_query(object_ptr<td_api::updateNewCallbackQuery> &&query);

  void process_new_callback_query_queue(int64 user_id, int state);

  void add_new_business_callback_query(object_ptr<td_api::updateNewBusinessCallbackQuery> &&query);

  void process_new_business_callback_query_queue(int64 user_id, int state);

  void add_new_inline_callback_query(object_ptr<td_api::updateNewInlineCallbackQuery> &&query);

  void add_new_shipping_query(object_ptr<td_api::updateNewShippingQuery> &&query);

  void add_new_pre_checkout_query(object_ptr<td_api::updateNewPreCheckoutQuery> &&query);

  void add_update_purchased_paid_media(object_ptr<td_api::updatePaidMediaPurchased> &&query);

  void add_update_managed_bot(object_ptr<td_api::updateManagedBot> &&query);

  void add_update_subscription(object_ptr<td_api::updateUserSubscription> &&query);

  void add_update_stopped_message_generation(object_ptr<td_api::updateStopMessageDraft> &&query);

  void add_new_custom_event(object_ptr<td_api::updateNewCustomEvent> &&event);

  void add_new_custom_query(object_ptr<td_api::updateNewCustomQuery> &&query);

  void add_update_chat_member(object_ptr<td_api::updateChatMember> &&update);

  void add_update_chat_join_request(object_ptr<td_api::updateNewChatJoinRequest> &&update);

  void add_update_chat_boost(object_ptr<td_api::updateChatBoost> &&update);

  void add_update_message_reaction(object_ptr<td_api::updateMessageReaction> &&update);

  void add_update_message_reaction_count(object_ptr<td_api::updateMessageReactions> &&update);

  void add_update_business_connection(object_ptr<td_api::updateBusinessConnection> &&update);

  void add_update_business_messages_deleted(object_ptr<td_api::updateBusinessMessagesDeleted> &&update);

  // append only before Size
  enum class UpdateType : int32 {
    Message,
    EditedMessage,
    ChannelPost,
    EditedChannelPost,
    InlineQuery,
    ChosenInlineResult,
    CallbackQuery,
    CustomEvent,
    CustomQuery,
    ShippingQuery,
    PreCheckoutQuery,
    Poll,
    PollAnswer,
    MyChatMember,
    ChatMember,
    ChatJoinRequest,
    ChatBoostUpdated,
    ChatBoostRemoved,
    MessageReaction,
    MessageReactionCount,
    BusinessConnection,
    BusinessMessage,
    EditedBusinessMessage,
    BusinessMessagesDeleted,
    PurchasedPaidMedia,
    ManagedBot,
    GuestMessage,
    Subscription,
    StopMessageDraft,
    Size
  };

  static td::Slice get_update_type_name(UpdateType update_type);

  static td::uint64 get_allowed_update_types(td::MutableSlice allowed_updates, bool is_internal);

  bool update_allowed_update_types(const Query *query);

  // add_update, add_update_impl and add_message_update return the identifier of the added update, or 0
  template <class T>
  int64 add_update(UpdateType update_type, const T &update, int32 timeout, int64 webhook_queue_id);

  int64 add_update_impl(UpdateType update_type, const td::VirtuallyJsonable &update, int32 timeout,
                        int64 webhook_queue_id);

  int64 add_message_update(UpdateType update_type, const MessageInfo *message_info, int64 webhook_queue_id);

  bool need_deduplicate_update(UpdateType update_type) const;

  // adds the update of a query unless an instance of the bot queued it before (HandoverDedup::is_query_queued)
  template <class T>
  void add_query_update(UpdateType update_type, HandoverDedup::QueryKind query_kind, int64 query_id, const T &update,
                        int32 timeout, int64 webhook_queue_id);

  // returns true if the other instance of a hot handover delivered the update with the key, which get_key returns; then
  // it is counted as a repeated query
  template <class F>
  bool is_duplicate_query(UpdateType update_type, F &&get_key);

  // counts and logs an update without a sequence, which was skipped as repeated; query_id is 0 if it has none
  void on_repeated_query(UpdateType update_type, int64 query_id);

  std::size_t get_pending_update_count() const;

  void update_last_synchronization_error_date();

  static bool is_chat_member(const object_ptr<td_api::ChatMemberStatus> &status);

  static td::string get_chat_member_status(const object_ptr<td_api::ChatMemberStatus> &status);

  static td::string get_date_time_format(const object_ptr<td_api::DateTimeFormattingType> &formatting_type);

  static td::Result<object_ptr<td_api::DateTimeFormattingType>> get_date_time_formatting_type(td::Slice format);

  static td::string get_passport_element_type(int32 id);

  static object_ptr<td_api::PassportElementType> get_passport_element_type(td::Slice type);

  bool have_message_access(int64 chat_id) const;

  // by default ChatMember, MessageReaction, and MessageReactionCount updates are disabled
  static constexpr td::uint64 DEFAULT_ALLOWED_UPDATE_TYPES =
      (static_cast<td::uint64>(1) << static_cast<int32>(UpdateType::Size)) - 1 -
      (static_cast<td::uint64>(1) << static_cast<int32>(UpdateType::ChatMember)) -
      (static_cast<td::uint64>(1) << static_cast<int32>(UpdateType::MessageReaction)) -
      (static_cast<td::uint64>(1) << static_cast<int32>(UpdateType::MessageReactionCount));

  object_ptr<td_api::AuthorizationState> authorization_state_;
  bool was_authorized_ = false;
  bool closing_ = false;
  bool logging_out_ = false;
  bool is_api_id_invalid_ = false;
  bool need_close_ = false;
  bool clear_tqueue_ = false;

  // graceful restart of the TDLib instance
  //  Preparing: a hot handover is being prepared; requests aren't delayed; if the main session #0 is handed over, it gets
  //    no new queries, and the state is kept, after it finished its queries and the relay is clean, until restart();
  //  Pausing: getUpdates is answered, the webhook is being paused, active requests are being finished;
  //  Paused: waiting for continue_restart;
  //  Draining: active requests to TDLib are being finished and received updates are being handled;
  //  GoingOffline: waiting for an answer to setNetworkType(networkTypeNone);
  //  Offline: waiting RESTART_OFFLINE_DELAY for updates, which could have been received before the network was disabled;
  //  Retiring: the TDLib instance stops changing the update state, and the database is copied for the new instance;
  //  Closing: the TDLib instance is being closed, or it is retired after a hot handover.
  enum class RestartState : td::int8 {
    None,
    Preparing,
    Pausing,
    Paused,
    Draining,
    GoingOffline,
    Offline,
    Retiring,
    Closing
  };
  RestartState restart_state_ = RestartState::None;
  td::Promise<td::Unit> restart_promise_;
  td::uint64 restart_generation_ = 0;  // changed when a restart is started or cancelled
  td::uint64 restart_webhook_generation_ = 0;
  double restart_deadline_ = 0.0;  // the restart is cancelled if it isn't ready to close the instance at the time
  double restart_offline_check_time_ = 0.0;  // GoingOffline: deadline for the answer; Offline: end of the delay
  bool is_webhook_paused_ = false;
  RestartFailReason restart_fail_reason_ = RestartFailReason::Other;  // the reason of the last cancel of a restart
  static constexpr double RESTART_CHECK_INTERVAL = 0.05;
  static constexpr double RESTART_OFFLINE_DELAY = 0.5;
  static constexpr double RESTART_NETWORK_TIMEOUT = 5.0;

  // hot handover; see RESTARTS.md, "Hot handover"
  bool is_successor_ = false;          // the bot was handed over to this Client, and the previous one is still open
  bool has_hot_option_error_ = false;  // an option of hot handovers wasn't set at start
  bool is_hot_restart_ = false;        // the current restart is a hot handover
  bool is_successor_key_requested_ = false;  // TDLib prepares the temporary key for the next instance
  // the next instance continues the main session #0 of this one, which is released at the cut (td-patch 0008)
  bool is_first_session_handover_ = false;
  bool is_first_session_requested_ = false;  // xfirst_main_session was answered, so xfirst_main_session_idle counts
  bool is_first_session_idle_ = false;       // the session #0 has no queries in flight and gets no new ones
  bool is_relay_clean_ = false;  // xrelay_updates was answered: the instance handled every push, which wasn't copied
  bool is_predecessor_closed_ = false;  // the old instance was closed before this one was authorized
  bool is_last_successor_attempt_ = false;  // no other next instance is created, if this one fails
  // the updates received after the cut, which the commit gives to the next instance, are kept until it
  bool is_update_buffering_ = false;
  bool is_copying_ = false;                  // the database is being copied
  bool is_copy_retried_ = false;
  bool is_retired_ = false;            // the bot was handed over to the next Client
  td::string deferred_cancel_reason_;  // a cancel requested while the database is being copied
  RestartFailReason deferred_cancel_fail_reason_ = RestartFailReason::Other;
  double restart_start_time_ = 0.0;
  double restart_cut_start_time_ = 0.0;
  double retired_time_ = 0.0;
  td::FlatHashMap<td::int32, td::int64> retired_dropped_update_counts_;  // by the identifier of the TDLib update
  td::int64 retired_forwarded_update_count_ = 0;
  // the gate of the old instance (check_retired_close): with session continuation it closes the instance only after
  // TDLib answered xrelay_updates again, when the instance got no requests and had nothing to handle: then TDLib holds
  // no update from a result of its requests, which no push carried, so the relay has no copy of it (report RC2, K5)
  bool is_retired_relay_clean_requested_ = false;
  bool is_retired_relay_clean_ = false;
  // TDLib answered, that the journal of the relay didn't keep some copies, and the next instance isn't authorized: the
  // gate waits (report RC2, 4.8 row 8)
  bool is_retired_relay_journal_broken_ = false;
  // the number of the last request of the gate, whose answer counts; after the next instance failed twice the gate asks
  // TDLib to take over the copies, which the next instance published (report RC2, 4.8 row 7)
  td::uint64 retired_relay_check_generation_ = 0;
  // the number of requests sent to TDLib, when the last request of the gate was sent: its answer counts only if no
  // request was sent after it, because TDLib can answer it before such a request finishes and holds an update from its
  // result (report RC2, K5; review finding S4)
  td::uint64 retired_relay_clean_request_count_ = 0;
  bool is_successor_failed_ = false;
  // after the next instance failed twice, the instance disables its network before its close, because nothing copies
  // the pushes, which it would receive after its close started
  bool is_retired_offline_requested_ = false;
  bool is_retired_offline_ = false;
  // received messages and callback queries dropped, because the instance was closing; see get_closing_drop_line
  td::int64 closing_dropped_message_count_ = 0;
  std::array<int32, 5> closing_dropped_message_ids_{};  // the first ones
  td::int64 closing_dropped_callback_query_count_ = 0;
  std::shared_ptr<HandoverDedup> dedup_;  // nullptr without --tdlib-restart-hot-handover
  td::int32 dedup_instance_id_ = 0;
  td::ActorId<Client> successor_;
  bool is_request_target_ = false;  // the retired Client still gets new requests of the bot
  bool was_connected_ = false;      // the TDLib instance was connected to Telegram or received an update for the bot
  td::Promise<td::Unit> connected_promise_;

  td::int64 tdlib_update_count_ = 0;

  td::FlatHashSet<int32> cached_download_file_ids_;  // for metrics
  bool is_storage_statistics_request_active_ = false;
  bool is_memory_object_counts_request_active_ = false;
  static td::FlatHashMap<td::string, td::int32> method_stat_ids_;
  static td::vector<td::string> method_stat_names_;

  td::ActorShared<> parent_;
  td::string bot_token_;
  td::string bot_token_with_dc_;
  td::string bot_token_id_;
  td::int32 instance_number_ = 0;  // of the TDLib instance of the bot, BotMetrics::add_instance; 0 before start_up
  bool is_test_dc_;
  int64 tqueue_id_;
  double start_time_ = 0;
  double first_start_time_ = 0;  // start time of the first Client for the bot before graceful restarts

  int64 my_id_ = -1;
  int32 authorization_date_ = -1;
  double next_authorization_time_ = 0;

  int32 prev_retry_after = 0;
  td::string retry_after_error_message;

  int64 group_anonymous_bot_user_id_ = 0;
  int64 channel_bot_user_id_ = 0;
  int64 service_notifications_user_id_ = 0;

  static td::FlatHashMap<td::string, td::Status (Client::*)(PromisedQueryPtr &query)> methods_;

  td::WaitFreeHashMap<MessageFullId, td::unique_ptr<MessageInfo>, MessageFullIdHash> messages_;
  td::WaitFreeHashMap<int64, td::unique_ptr<UserInfo>> users_;
  td::WaitFreeHashMap<int64, td::unique_ptr<GroupInfo>> groups_;
  td::WaitFreeHashMap<int64, td::unique_ptr<SupergroupInfo>> supergroups_;
  td::WaitFreeHashMap<int64, td::unique_ptr<ChatInfo>> chats_;
  td::WaitFreeHashMap<int64, td::unique_ptr<CommunityInfo>> communities_;
  td::WaitFreeHashMap<td::string, td::unique_ptr<BusinessConnection>> business_connections_;

  td::FlatHashMap<int32, td::vector<PromisedQueryPtr>> file_download_listeners_;
  td::FlatHashSet<int32> download_started_file_ids_;

  struct YetUnsentMessage {
    int64 send_message_query_id = 0;
    bool is_common_box = false;  // a message of a private chat or a basic group, see on_outgoing_common_box_message
  };
  td::FlatHashMap<MessageFullId, YetUnsentMessage, MessageFullIdHash> yet_unsent_messages_;

  td::FlatHashMap<int64, int32> yet_unsent_message_count_;  // chat_id -> count

  struct YetUnsentStory {
    PromisedQueryPtr query;
  };
  td::FlatHashMap<MessageFullId, YetUnsentStory, MessageFullIdHash> yet_unsent_stories_;

  struct PendingSendMessageQuery {
    PromisedQueryPtr query;
    bool is_multisend = false;
    int32 total_message_count = 0;
    int32 awaited_message_count = 0;
    td::vector<td::string> messages;
    object_ptr<td_api::error> error;
  };
  td::FlatHashMap<int64, td::unique_ptr<PendingSendMessageQuery>>
      pending_send_message_queries_;  // query_id -> PendingSendMessageQuery
  int64 current_send_message_query_id_ = 1;

  struct NewMessage {
    td::unique_ptr<MessageInfo> message_info_;
    bool is_edited_ = false;
    RepeatMark repeat_mark_ = RepeatMark::None;

    NewMessage(td::unique_ptr<MessageInfo> &&message_info, bool is_edited, RepeatMark repeat_mark)
        : message_info_(std::move(message_info)), is_edited_(is_edited), repeat_mark_(repeat_mark) {
    }
  };
  struct NewMessageQueue {
    std::queue<NewMessage> queue_;
    bool has_active_request_ = false;
  };
  td::FlatHashMap<int64, NewMessageQueue> new_message_queues_;  // chat_id -> queue

  struct NewBusinessMessage {
    td::unique_ptr<MessageInfo> message_info_;
    bool is_edited_ = false;

    NewBusinessMessage(td::unique_ptr<MessageInfo> &&message_info, bool is_edited)
        : message_info_(std::move(message_info)), is_edited_(is_edited) {
    }
  };
  struct NewBusinessMessageQueue {
    std::queue<NewBusinessMessage> queue_;
    bool has_active_request_ = false;
  };
  td::FlatHashMap<td::string, NewBusinessMessageQueue> new_business_message_queues_;  // connection_id -> queue

  struct NewGuestQuery {
    td::unique_ptr<MessageInfo> message_info_;

    explicit NewGuestQuery(td::unique_ptr<MessageInfo> &&message_info) : message_info_(std::move(message_info)) {
    }
  };
  struct NewGuestQueryQueue {
    std::queue<NewGuestQuery> queue_;
    bool has_active_request_ = false;
  };
  td::FlatHashMap<int64, NewGuestQueryQueue> new_guest_query_queues_;  // chat_id -> queue

  struct NewCallbackQueryQueue {
    std::queue<object_ptr<td_api::updateNewCallbackQuery>> queue_;
    bool has_active_request_ = false;
  };
  td::FlatHashMap<int64, NewCallbackQueryQueue> new_callback_query_queues_;  // sender_user_id -> queue

  struct NewBusinessCallbackQuery {
    object_ptr<td_api::updateNewBusinessCallbackQuery> update_;
    td::unique_ptr<MessageInfo> message_info_;
  };
  struct NewBusinessCallbackQueryQueue {
    std::queue<NewBusinessCallbackQuery> queue_;
    bool has_active_request_ = false;
  };
  td::FlatHashMap<int64, NewBusinessCallbackQueryQueue> new_business_callback_query_queues_;  // sender_user_id -> queue

  td::WaitFreeHashMap<int64, td::string> sticker_set_names_;

  td::WaitFreeHashMap<int64, double> last_send_message_time_;
  td::int32 delayed_upload_query_count_ = 0;  // queries with files, which wait in DoSendMessageSleepActor

  struct BotUserIds {
    int64 cur_temp_bot_user_id_ = 1;
    td::FlatHashMap<td::string, int64> bot_user_ids_;
    td::FlatHashSet<td::string> unresolved_bot_usernames_;
  };
  BotUserIds bot_user_ids_;

  struct PendingBotResolveQuery {
    std::size_t pending_resolve_count = 0;
    PromisedQueryPtr query;
    td::Promise<PromisedQueryPtr> on_success;
  };
  td::FlatHashMap<int64, PendingBotResolveQuery> pending_bot_resolve_queries_;
  int64 current_bot_resolve_query_id_ = 1;

  td::FlatHashMap<td::string, td::vector<int64>> awaiting_bot_resolve_queries_;
  td::FlatHashMap<int64, int64> temp_to_real_bot_user_id_;

  td::string dir_;
  td::string database_dir_;  // dir_, or dir_ + "1/" if the file dir_ + "db" contains '1' after a hot handover
  td::string files_dir_;
  td::ActorOwn<td::ClientActor> td_client_;
  td::ActorContext context_;
  std::queue<PromisedQueryPtr> cmd_queue_;
  td::vector<object_ptr<td_api::Object>> pending_updates_;
  td::Container<td::unique_ptr<TdQueryCallback>> handlers_;
  td::uint64 sent_request_count_ = 0;  // the number of requests sent to TDLib

  static constexpr int32 LONG_POLL_MAX_TIMEOUT = 50;
  static constexpr double LONG_POLL_MAX_DELAY = 0.002;
  static constexpr double LONG_POLL_WAIT_AFTER = 0.001;
  int32 long_poll_limit_ = 0;
  int32 long_poll_offset_ = 0;
  bool long_poll_was_wakeup_ = false;
  double long_poll_hard_timeout_ = 0;
  td::Slot long_poll_slot_;
  PromisedQueryPtr long_poll_query_;

  static constexpr int32 BOT_UPDATES_WARNING_DELAY = 30;
  double next_bot_updates_warning_time_ = 0;
  bool was_bot_updates_warning_ = false;

  td::uint64 allowed_update_types_ = DEFAULT_ALLOWED_UPDATE_TYPES;

  bool has_webhook_certificate_ = false;
  enum class WebhookQueryType { Cancel, Verify };
  WebhookQueryType webhook_query_type_ = WebhookQueryType::Cancel;
  td::ActorOwn<WebhookActor> webhook_id_;
  PromisedQueryPtr webhook_set_query_;
  PromisedQueryPtr active_webhook_set_query_;
  td::string webhook_url_;
  double webhook_set_time_ = 0;
  int32 webhook_max_connections_ = 0;
  td::string webhook_ip_address_;
  bool webhook_fix_ip_address_ = false;
  td::string webhook_secret_token_;
  int32 last_webhook_error_date_ = 0;
  td::Status last_webhook_error_;
  double next_allowed_set_webhook_time_ = 0;
  double next_set_webhook_logging_time_ = 0;
  double next_webhook_is_not_modified_warning_time_ = 0;
  std::size_t last_pending_update_count_ = MIN_PENDING_UPDATES_WARNING;

  double local_unix_time_difference_ = 0;  // Unix time - now()

  double disconnection_time_ = 0;         // the time when Connection state changed from "Ready", or 0 if it is "Ready"
  double last_update_creation_time_ = 0;  // the time when the last update was added
  int32 last_synchronization_error_date_ = 0;  // the date of the last connection error

  int32 previous_get_updates_offset_ = -1;
  double previous_get_updates_start_time_ = 0;
  double previous_get_updates_finish_time_ = 0;
  double next_get_updates_conflict_time_ = 0;

  int32 log_in_date_ = 0;

  int32 flood_limited_query_count_ = 0;
  double next_flood_limit_warning_time_ = 0;

  td::uint64 webhook_generation_ = 1;

  UpdateType delayed_update_type_ = UpdateType::Size;
  int64 delayed_chat_id_ = 0;
  int32 delayed_min_date_ = 0;
  int32 delayed_max_date_ = 0;
  int32 delayed_max_time_ = 0;
  size_t delayed_update_count_ = 0;

  std::shared_ptr<BotMetrics> metrics_;
  td::vector<td::uint64> cpu_contexts_;  // actor contexts registered for CPU time accounting

  std::shared_ptr<const ClientParameters> parameters_;

  td::ActorId<BotStatActor> stat_actor_;
};

}  // namespace telegram_bot_api

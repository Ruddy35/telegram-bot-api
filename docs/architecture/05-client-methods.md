## 5. Client API methods: argument parsing and sending

### Purpose and scope

This section is the working reference for the ~190 Bot API methods implemented in `Client`: how arguments become TDLib
objects, which shared checks resolve chats/users/messages, how a "send" request waits for the real message, how the
183 `process_*_query` functions are organized, and exactly what to touch to add or change a method.

Covered (all in telegram-bot-api/Client.cpp at cbd8511 unless noted):

* the parser family `get_*` (~L10446-L14028): generic helpers (`to_bool`, `get_array`, `get_array_generic`, scalar
  getters), reply markup and buttons, reply/ephemeral/suggested-post parameters, text and entities, link previews,
  rich messages, input files and InputMedia, polls, stickers, invoices, bot commands/scopes, permissions, stories,
  reactions, passport errors, inline query results;
* the continuation-style checks `check_*`/`resolve_*` (~L9132-L9720) as used by method handlers;
* the send path: `do_send_message` (~L17762), `get_send_message_query_id`, `on_sent_message`, `pending_send_message_queries_`,
  `on_message_send_succeeded/failed` (~L14029-L14139), albums, forwards/copies, stories;
* the 183 `process_*_query` functions (~L14211-L17444), their categories and the recurring implementation patterns;
* metric method ids (fork) as seen from a method author.

Not repeated here (see the linked sections): the `Query` object, `answer_query`/`fail_query`, `PromisedQueryPtr`
semantics, the full `process_*` return contract, `fail_query_with_error` mapping table, `send_request`/`handlers_`,
upload throttling in `on_cmd`, `get_input_file` grammar and temp-file lifetime (section 3,
[03-query.md](03-query.md) 3.4-3.7); the `TdOn*Callback` mechanics, caches, `init_methods` wiring and lifecycle
(section 4, [04-client-core.md](04-client-core.md)); `Json*` serializers of answers (later sections); metric names
(METRICS.md).

Facts marked "(probe)" were confirmed against a Release build of cbd8511 with a fake-authorized offline bot
created by `restart-test-fake-auth` (the harness of test/restart/restart_test.py).

### Files and key types (table: file | types/functions | role)

| File | Types / functions | Role |
|---|---|---|
| telegram-bot-api/Client.h ~L125-L145 | `MAX_CONCURRENTLY_SENT_CHAT_MESSAGES` (310), `MAX_LENGTH` (10000), `MAX_DURATION` (86400), `MAX_STICKER_EMOJI_COUNT` (20), `MAX_DOWNLOAD_FILE_SIZE` (20 MiB), `GENERAL_FORUM_TOPIC_ID` (1) | Limits used by parsers and the send path |
| Client.h ~L335-L397, ~L452-L476 | forward declarations of `TdOn*Callback` (plain) and `TdOnCheck*Callback<OnSuccess>` (templates) | Every TDLib continuation class must be declared here |
| Client.h ~L409-L450 | `TdQueryCallback`, `InputReplyParameters`, `CheckedReplyParameters`, `EphemeralMessageParameters`, `enum class AccessRights {Read, ReadMembers, Edit, Write}` | Parsed-but-unchecked vs checked reply data; access level for `check_chat` |
| Client.h ~L478-L560 | `template <class OnSuccess> check_user / check_user_no_fail / check_chat / check_chat_access / check_chat_no_fail / check_message_topic / check_business_connection(_chat_id) / check_bot_command_scope / check_remote_file_id / check_message(s) / check_reply_parameters / resolve_sticker_set / resolve_reply_markup_bot_usernames / resolve_inline_query_results_bot_usernames / get_chat_member` | Continuation-style validation helpers |
| Client.h ~L589-L910 | static/const `get_*` parsers, `get_integer_arg`, `get_required_string_arg`, `get_message_id(s)`, `get_user_id(s)`, `get_strings`, `get_forum_topic_id`, `get_inline_message_id` | Argument parsing declarations (defaults: `message_id`, `message_ids`, `user_id`, `inline_message_id`) |
| Client.h ~L931-L1113 | 183 `td::Status process_*_query(PromisedQueryPtr &query)` | One handler per method (5 more names are aliases) |
| Client.h ~L1133-L1145 | `do_send_message(content, query, bool force = false)` (`force` unused), `get_send_message_query_id`, `on_sent_message`, `on_sent_story`, `do_edit_ephemeral_message` | Shared send machinery |
| Client.h ~L1693-L1751, ~L1811-L1830 | static `method_stat_ids_`, `method_stat_names_`, `methods_`; `YetUnsentMessage`, `yet_unsent_messages_`, `yet_unsent_message_count_`, `YetUnsentStory`, `yet_unsent_stories_`, `PendingSendMessageQuery`, `pending_send_message_queries_`, `current_send_message_query_id_`; `last_send_message_time_`; `BotUserIds bot_user_ids_`, `pending_bot_resolve_queries_`, `awaiting_bot_resolve_queries_`, `temp_to_real_bot_user_id_` | State of this subsystem |
| Client.cpp ~L228-L433 | `init_methods` (188 `methods_.emplace` + fork metric ids) | Method table |
| Client.cpp ~L6952-L7127 | `TdOnSendMessageCallback`, `TdOnReturnBusinessMessageCallback`, `TdOnSendMessageAlbumCallback`, `TdOnSendBusinessMessageAlbumCallback`, `TdOnForwardMessagesCallback`, `TdOnDeleteFailedToSendMessageCallback` | Results of send requests |
| Client.cpp ~L7297 | `TdOnOkQueryCallback` (answers `true`; used at 107 call sites) | Generic "Ok -> true" continuation |
| Client.cpp ~L9132-L9735 | `check_*`, `resolve_*`, `get_chat_member`, `send_request`, `do_send_request`, `execute` | Shared checks and the TDLib bridge |
| Client.cpp ~L10446-L14028 | parsers (see 5.3) | Argument parsing |
| Client.cpp ~L14029-L14139 | `decrease_yet_unsent_message_count`, `extract_yet_unsent_message_query_id`, `on_message_send_succeeded`, `on_message_send_failed`, `on_story_send_succeeded/failed` | Completion of pending sends |
| Client.cpp ~L14211-L17444 | `process_*_query` | Method handlers |
| Client.cpp ~L17445-L17512 | `do_get_file`, `on_file_download`, `return_stickers/gifts/received_gifts/star_transactions/chat_full_info` | getFile tail; "preload then answer" tails |
| Client.cpp ~L17762-L17910 | `do_send_message`, `get_send_message_query_id`, `on_sent_message`, `on_sent_story`, `do_edit_ephemeral_message` | Send machinery |
| td/tdutils/td/utils/JsonBuilder.{h,cpp} | `json_decode(MutableSlice)` (in place, max depth 100), `JsonObject::get_optional_*_field/get_required_*_field/extract_*_field/has_field/field_count` | JSON argument decoding |
| td/tdnet/td/net/HttpReader.cpp | `HttpReader::parse_json_parameters` | `application/json` bodies: nested values become raw JSON text args |
| telegram-bot-api/BotMetrics.{h,cpp} (fork) | `on_input_file`, `on_download_finished`, per-method `methods_` map keyed by metric id | Metrics hooks called from parsers and getFile |

### How it works (step-by-step data/control flow)

#### 5.1 From dispatch to a handler

`Client::on_cmd` (~L14140) looks up `methods_[query->method()]` (method names are lower-cased in `Query::Query`, so
`SENDMESSAGE` works, probe) and calls `(this->*handler)(query)`. A non-OK `td::Status` is turned into an error answer
by `fail_query_with_error(query, code, message)`; see section 3.4 for the exact contract. Before dispatch `on_cmd`
clears `bot_user_ids_.unresolved_bot_usernames_` (see 5.6).

#### 5.2 Argument model

All arguments are strings: `query->arg(name)` returns a `td::MutableSlice` into the query buffer (empty if absent;
linear search, first occurrence wins), `query->has_arg(name)` distinguishes "absent" from "empty", `query->file(name)`
returns an uploaded `td::HttpFile`. URL-encoded, multipart and JSON bodies are normalized before `Client` sees them; for
JSON bodies `HttpReader::parse_json_parameters` stores string values decoded and every other value (number, bool,
object, array, `null`) as its raw JSON text, so `"reply_markup": {...}` arrives as the text `{...}` and `true` as
`true`.

Scalar conventions (static helpers ~L13862-L14028 and `to_bool` ~L10446):

| Helper | Semantics | Failure |
|---|---|---|
| `to_bool(arg)` | lower-cases the argument **in place** (mutates the query buffer), trims; `true`/`yes`/`1` -> true, anything else false | never fails |
| `get_integer_arg(q, name, default, min, max)` | empty -> default; else `td::to_integer<int32>` (leading digits only, garbage -> 0, overflow wraps), then `clamp(min, max)` | never fails, silently clamps |
| `td::to_integer<int64>(arg)` (used directly for ids like `message_effect_id`, `direct_messages_topic_id`, `inline_query_id`) | same lenient parsing | never fails |
| `get_required_string_arg(q, name)` | non-empty slice | 400 `Parameter "<name>" is required` |
| `get_message_id(q, name="message_id")` | int32, `< 0` -> 0, else `as_tdlib_message_id(id) = id << 20` | never fails; 0 means "none" |
| `get_message_ids(q, max, name="message_ids")` | JSON array of numbers or numeric strings, each parsed strictly (`to_integer_safe<int32>`, unlike top-level ints) and `> 0`, size `<= max` | 400 `Message identifiers are not specified`, `Can't parse message_ids JSON object`, `Too many message identifiers specified`, `Invalid message identifier specified` (all probe), ... |
| `get_user_id(q, name="user_id")` | `to_integer<int64>`, must be `> 0` | 400 `Invalid <name> specified` (probe: `invalid user_id specified`) |
| `get_user_ids(q, max, name)`, `get_strings(q, max, name)` | JSON array, size limit, element type checks | 400 with specific text |
| `get_forum_topic_id(q, name)` | int32, negative -> 0 | never fails |
| `get_inline_message_id(q)` | non-empty | 400 `Message identifier is not specified` |

Object-valued arguments are JSON text decoded with `json_decode(query->arg(name))`. The canonical two-level shape,
repeated ~40 times:

```
td::Result<object_ptr<T>> Client::get_x(const Query *query) {      // level 1: argument -> JsonValue
  auto s = query->arg("x");  if (s.empty()) return nullptr | default | Status::Error(400, "...");
  LOG(INFO) << "Parsing JSON object: " << s;
  auto r_value = json_decode(s);                                     // decodes IN PLACE (escapes shrink the buffer)
  if (r_value.is_error()) return td::Status::Error(400, "Can't parse x JSON object");
  auto r = get_x(r_value.move_as_ok());                              // level 2: JsonValue -> td_api object
  if (r.is_error()) return td::Status::Error(400, PSLICE() << "Can't parse X: " << r.error().message());
  return r.move_as_ok();       // NOTE: only ~12 level-1 parsers wrap like this; many just `return get_x(...)`
}
```

The re-wrapping step is **not** universal: `grep 'Can.t parse [A-Za-z ]*: " << r_'` finds only 12 places
(`get_input_media(query, field)`, `get_bot_command_scope(query)`, `get_bot_menu_button(query)`,
`get_chat_administrator_rights(query)`, `get_mask_position(query)`, `get_sticker_emojis(MutableSlice)`,
`get_new_sticker(query)`, `get_input_checklist(query)`, `get_input_paid_media(query, ...)`, the prices inside
`get_shipping_option`, the entity loop of `get_formatted_text`, and the handler
`process_save_prepared_keyboard_button_query`). Others (`get_reply_markup`,
`get_link_preview_options`, `get_reply_parameters`, `get_input_rich_message`, `get_inline_query_result(s)`,
`get_input_message_contents`, ...) return the level-2 error as is, e.g. (probe) `Bad Request: field "keyboard" must be
of type Array` for `reply_markup={"keyboard":5}`.

Level-2 functions take `td::JsonValue &&` / `td::JsonObject &`, check `value.type()`, read fields with
`get_required_string_field`, `get_optional_int_field`, `extract_optional_field(name, Type::Object)`, ... and recurse.
JSON field typing is stricter than top-level args: `get_optional_bool_field` accepts only JSON booleans
(`"true"` -> `Field "x" must be of type Boolean`), while `get_optional_int_field`/`long_field` accept numbers and numeric
strings and `get_optional_string_field` accepts strings and numbers (JsonBuilder.cpp). Arrays go through
`get_array(values, "ClassName", func)` (function pointer) or `get_array_generic<T>(values, "ClassName",
std::function)` (~L10452): `null` -> empty vector, non-array -> `Expected an Array of ClassName`, element error ->
`Can't parse ClassName: <inner message>`.

#### 5.3 Catalogue of parsers (by domain)

| Domain | Functions (~line at cbd8511) | Notes |
|---|---|---|
| Reply markup | `get_reply_markup(query, bot_user_ids)` ~L10899 -> `get_reply_markup(JsonValue, ...)` ~L10916; `get_keyboard_button` ~L10742, `get_keyboard_button_type` ~L10643 (request_contact/location/poll/users/chat/managed_bot, web_app), `get_inline_keyboard_button` ~L10759, `get_inline_keyboard_button_type` ~L10785 (url, callback_data, callback_game, pay, switch_inline_*, login_url, web_app, copy_text, disabled), `get_inline_button` ~L10773 (rich messages), `get_button_style` ~L10621 | Result is one of `replyMarkupShowKeyboard/InlineKeyboard/RemoveKeyboard/ForceReply` or nullptr; `selective`/`personal_keyboard` -> `is_personal`; inline buttons without a type -> `Text buttons are not allowed in the inline keyboard` (probe) |
| Reply/ephemeral/suggested post | `get_reply_parameters` ~L10525/L10548 (legacy `reply_to_message_id` + `allow_sending_without_reply` when `reply_parameters` is absent), `get_input_message_reply_to(CheckedReplyParameters)` ~L10497, `get_input_message_reply_to_unchecked` ~L10515 (business), `get_ephemeral_message_parameters` ~L10579 (legacy flat args or JSON), `get_suggested_post_price` ~L10975 (XTR stars; TON in nanograms, must be divisible by 1e7), `get_input_suggested_post_info` ~L10996 | `InputReplyParameters` keeps `chat_id` as a string; it becomes `CheckedReplyParameters` only after `check_reply_parameters` |
| Send options | `get_message_send_options(disable_notification, protect_content, allow_paid_broadcast, effect_id, suggested_post_info)` ~L11343 | Builds `td_api::messageSendOptions`; other fields fixed (no scheduling, `sending_id` 0) |
| Text | `get_formatted_text(text, parse_mode, JsonValue entities)` ~L12360, `get_text_entity(_type)` ~L12277/L12343, `get_input_entities(query, field)` ~L12258, `get_caption` ~L12272 (`caption`, `parse_mode`, `caption_entities`), `get_input_message_text` ~L12444/L12450, `get_link_preview_options` ~L12406-L12443 | Text > 32768 bytes -> `Text is too long` (probe); `parse_mode` markdown/markdownv2/html is parsed synchronously by `Client::execute(td_api::parseTextEntities)` (static TDLib execute on the client thread) and then `entities` are ignored; unsupported mode -> `Unsupported parse_mode` (probe); entity types mention/hashtag/cashtag/bot_command/url/email/phone_number/bank_card_number are dropped (TDLib re-detects); `entities` text that is not decodable JSON is silently ignored (probe: request proceeded), a bad element of a valid array is not |
| Rich messages | `get_rich_text` ~L12516 (recursive: string/array/object), `get_page_block_caption`, `get_page_block_table_cell`, `get_input_page_block` ~L12672, `get_input_page_block_list_item`, `get_input_page_blocks`, `get_input_rich_message` ~L12851/L12867 (`blocks` or `markdown`/`html` + `media`), `get_input_rich_message_media(s)` ~L13380 | Nesting is bounded only by `json_decode` max depth 100 |
| Input files and media | `get_input_file` ~L11153/L11173 (section 3.7), `get_input_thumbnail` ~L11209 (`thumbnail` then legacy `thumb`, files only), `get_input_media(query, field)` ~L13272 -> `get_input_media(JsonValue, for_album)` ~L13199 -> `get_input_media(object, type, caption, ..., for_album, for_rich_message)` ~L13220; `get_input_animation/audio/photo/video/voice_note` ~L13080-L13144; `get_input_message_contents(query, "media")` ~L13402 (albums); `get_input_paid_media(s)`/`get_paid_media` ~L13418-L13498 | Width/height clamped to `[0, MAX_LENGTH]`, durations to `[0, MAX_DURATION]`; `animation` rejected in albums, `voice_note` only in rich messages; album documents force `disable_content_type_detection` |
| Message content (inline results) | `get_input_message_content(query, object, required)` ~L11247 | Discriminated by present fields: `rich_message`, `message_text`, `latitude`+`longitude` (+`title`+`address` = venue, `live_period` = live location), `phone_number`, `payload` (invoice) |
| Inline query results | `get_inline_query_results(query, bot_user_ids)` ~L11399, `get_inline_query_result(query, bot_user_ids)` ~L11418 (`result` for web-app answers), `get_inline_query_result(query, JsonValue, ...)` ~L11435 (dispatch on `type`: article, audio, contact, document, game, gif, location, mpeg4_gif, photo, sticker, venue, video, voice), `get_inline_query_results_button` ~L11351/L11378 | Legacy `message_text` at result level is still accepted |
| Polls, checklists, locations | `get_input_poll_options` ~L13578 (strings or objects with `text`, `text_parse_mode`, `text_entities`, `media`), `get_input_poll_media` ~L13290/L13358, `get_input_checklist(_task)` ~L13145-L13198, `get_location(query)` ~L12893 (flat args), `get_location(object)`/`get_venue(object)` ~L12908/L12915 | `sendPoll` itself (~L14659) parses `type`, `correct_option_ids` (JSON array) or legacy `correct_option_id`, `country_codes` (`get_strings`, max 12) |
| Invoices and payments | `get_input_message_invoice(query)` ~L13500, `get_labeled_price_part(s)` ~L11030, `get_suggested_tip_amount(s)` ~L11051, `get_shipping_option(s)` ~L11071 | `payload` must be UTF-8 |
| Commands, menu, rights | `get_bot_command_scope(query)` ~L11749 -> `BotCommandScope{scope_, chat_id_ string, user_id_}` (chat ids resolved later by `check_bot_command_scope`), `get_bot_commands` ~L11783, `get_bot_menu_button` ~L11798/L11823 (`commands` -> nullptr), `get_chat_administrator_rights` ~L11843/L11875 | |
| Permissions | `get_chat_permissions(query, bool &allow_legacy, use_independent_chat_permissions)` ~L12941 | JSON `permissions` or legacy flat booleans; implied rights unless `use_independent_chat_permissions` |
| Stickers | `get_sticker_emojis` ~L11979/L12004, `get_sticker_format` ~L12019 (`static`/`animated`/`video`/`auto`=nullptr), `get_new_sticker(query, JsonValue, default_format)` ~L12035, `get_new_sticker(query)` ~L12075, `get_legacy_new_sticker` ~L12095 (`png_sticker`/`tgs_sticker`/`webm_sticker`), `get_new_stickers` ~L12127, `get_sticker_input_file` ~L12150 (remote id only), `get_mask_position` ~L11896/L11958 | |
| Stories, chat photos, gifts | `get_input_story_area(s)` ~L13647-L13736, `get_input_story_content` ~L13781/L13812 (files only), `get_input_chat_photo` ~L13737/L13765 (files only), `get_accepted_gift_types` ~L13828/L13846 | `force_file = true` everywhere a file id/URL is not acceptable |
| Misc | `get_chat_action` ~L11111 (returns nullptr for unknown actions), `get_reaction_type(s)` ~L13613/L13632, `get_passport_element_error(s)` ~L12166-L12257 | |

#### 5.4 Error conventions of parsers

* Inner level-2 errors may have code 0 (`td::Status::Error("media not found")`). They get code 400 and a
  `Can't parse <Class>: ` prefix only where something re-wraps them: the level-1 parser (about 12 do, see 5.2) or
  `get_array`/`get_array_generic` for array elements. Otherwise the inner error reaches the handler unchanged; a
  code-0 error that reaches `fail_query_with_error` still becomes 400, but with a LOG(ERROR). So give every new level-2
  error code 400. `fail_query_with_error` then adds `Bad Request: ` and lower-cases the first letter (section 3.5), e.g.
  (probe): `Bad Request: can't parse InputMedia: type "animation" can't be used in sendMediaGroup` (array element),
  `Bad Request: can't parse InputMedia: media not found` (`editMessageMedia`, level-1 wrap), `Bad Request: expected an
  Array of InputMedia`, `Bad Request: can't parse BotCommand: Can't find field "description"`, `Bad Request: can't parse
  BotCommandScope: Unsupported type specified`, `Bad Request: field "is_disabled" must be of type Boolean`
  (`link_preview_options`, not wrapped).
* A few parsers return messages that already start with `Bad Request: ` (`get_location`, `get_legacy_new_sticker`);
  they are passed through unchanged (probe: `Bad Request: latitude is empty`).
* Optional arguments return `nullptr` (no object) when empty; required ones use `get_required_string_arg` or their own
  `... isn't specified` text. Absence of a file is a separate check in the handler (`There is no document in the
  request`, probe).

#### 5.5 Common checks (continuation helpers, ~L9132-L9720)

All helpers take the query **by value** plus an `on_success` functor and either call it synchronously (cache hit) or
park both in a `TdOnCheck*Callback<OnSuccess>` and `send_request` a TDLib function; on failure they answer the query
themselves and never call `on_success`. Calls nest; a handler typically ends with one call chain.

| Helper | TDLib requests (only on cache miss) | `on_success` signature | Failure examples |
|---|---|---|---|
| `check_user(user_id, q, f)` / `check_user_no_fail` | `getUser` | `f(PromisedQueryPtr)` | `user not found` (`_no_fail`: proceeds anyway, even on a TDLib error) |
| `check_chat(chat_id_str, AccessRights, q, f, allow_unknown_user=false)` | `searchPublicChat` for `@name`, else `getChat` | `f(int64 chat_id, q)` | `chat_id is empty` (probe), `chat not found`; then `check_chat_access`. `@name` resolves only to supergroups/channels and to private chats **of bots**, anything else -> `chat not found`. Numeric ids use lenient `td::to_integer<int64>` (garbage -> 0 -> `getChat(0)`). A cached private chat whose user has `!have_access` is treated as uncached |
| `check_chat_access` (sync) | - | same | 403 `bot was kicked from the supergroup chat`, `bot is not a member of the channel chat`, `user is deactivated`, `the group chat was deleted`, 400 `private chat not found`, `group chat was upgraded to a supergroup chat` + `migrate_to_chat_id`, ... |
| `check_chat_no_fail` | `getChat` | `f(int64, q)` (also on TDLib error) | `sender_chat_id is empty` / `sender_chat_id is not a valid Integer` (argument name is hard-coded in the texts) |
| `check_message_topic(chat, forum_topic_id, dm_topic_id, q, f, allow_unknown_user)` | `check_chat(Write)` + `getForumTopic` (+ `getMessage` of the topic's top message in supergroup forums when it is not cached) | `f(chat_id, object_ptr<MessageTopic>, q)` | `message thread not found` (topic 1 in forums), `Message thread not found` default for TDLib errors. Direct-messages supergroups get `messageTopicDirectMessages(dm_topic_id)` without any lookup; private chats with `forum_topic_id != 0` are checked with `getForumTopic`; `allow_unknown_user` is passed to `check_chat` only when `forum_topic_id == 0` |
| `check_reply_parameters(chat, InputReplyParameters&&, forum_topic_id, dm_topic_id, q, f, allow_unknown_user)` | above + `check_chat(Read)` for a foreign reply chat + `getMessage` | `f(chat_id, topic, CheckedReplyParameters, q)` | `message to be replied not found` (unless `allow_sending_without_reply`, then the reply is dropped; a reply chat without message access fails anyway). `reply_to_ephemeral_message_id > 0` skips all reply checks |
| `check_message(chat, message_id, allow_empty, AccessRights, "message type", q, f)` / `check_messages` | `check_chat` + `getMessage(s)` | `f(chat_id, message_id, q)` / `f(chat_id, vector<int64>, q)` | `<message type> not found`; `check_messages` with `allow_empty = true` silently drops missing messages (used by forward/copy/delete multi) |
| `check_business_connection(id, q, f)` / `check_business_connection_chat_id(id, chat_id_str, q, f)` | `getBusinessConnection` (cache first) | `f(const BusinessConnection *, [int64 chat_id,] q)` | `business connection not found`; `_chat_id`: `chat identifier is empty`, `chat identifier must be a valid Integer` (probe; strict parse, no `@username`) |
| `check_bot_command_scope(BotCommandScope&&, q, f)` | `check_chat(ReadMembers)` [+ `check_user_no_fail`] | `f(object_ptr<BotCommandScope>, q)` | |
| `check_remote_file_id(file_id, q, f)` | `getRemoteFile` | `f(object_ptr<td_api::file>, q)` | `file_id not specified` |
| `resolve_sticker_set(name, q, f)` | `searchStickerSet` | `f(int64 set_id, q)` | `sticker_set_name is empty` |
| `get_chat_member(chat_id, user_id, q, f)` | `check_user_no_fail` + `getChatMember` | `f(object_ptr<chatMember>, q)` | |

`AccessRights` as implemented in `check_chat_access` (`Read` for read-only operations, `ReadMembers` for member lists,
`Edit` for edit/pin/delete/admin actions, `Write` for sending):

| Chat type | Fails for any rights | Fails for `Edit`, `Write` (and `ReadMembers` in basic groups) | Fails only for `Write` and `ReadMembers` |
|---|---|---|---|
| private | user type Unknown -> 400 `private chat not found` | deleted user -> 403 `user is deactivated` (not for `ReadMembers`) | - |
| basic group | - | bot kicked/left from an active group -> 403 | inactive group: 400 `group chat was upgraded to a supergroup chat` + `migrate_to_chat_id`, or 403 `the group chat was deleted` |
| supergroup/channel | bot banned -> 403 `bot was kicked from the ...`; not a member of a **private** one -> 403 `bot is not a member of the ...` | not a member of a **public** one (has usernames or a location) | - |

So `Edit` and `Write` differ only for inactive basic groups, and `ReadMembers` equals `Write` in basic groups and
`Read` elsewhere.

`allow_unknown_user` (passed as `allow_paid_broadcast` by the send path): a positive `chat_id < 2^40` is accepted
without any lookup, and `have_message_access` returns true for all positive chat ids.

#### 5.6 Bot username resolution for `login_url` buttons

`get_inline_keyboard_button_type` (~L10835) cannot block on `searchPublicChat`, so for `login_url.bot_username` it
assigns a temporary id `cur_temp_bot_user_id_++ * 1000` in `bot_user_ids_.bot_user_ids_[username]` and inserts the
name into `bot_user_ids_.unresolved_bot_usernames_` (any id divisible by 1000 counts as unresolved, so a cached real
bot id that happens to be divisible by 1000 is re-resolved on every use; `request_write_access = false` is encoded as
`-id - 1`; with `bot_user_ids == nullptr`, i.e. inside rich messages, a `bot_username` is rejected). The handler must
then call `resolve_reply_markup_bot_usernames(markup, q, f)` (or `resolve_inline_query_results_bot_usernames`) **in the same synchronous turn**: if the set is non-empty it moves the
query into `pending_bot_resolve_queries_` (`resolve_bot_usernames` ~L9622, one `searchPublicChat` per name shared by all
waiting queries via `awaiting_bot_resolve_queries_`, the set is cleared), and `on_resolve_bot_username` either fails the
query with `bot "<name>" not found` or rewrites the temporary ids (`fix_reply_markup_bot_user_ids` using
`temp_to_real_bot_user_id_`) and calls `f(markup, q)`. `get_reply_markup` clears the set itself when the result is not
an inline keyboard; `on_cmd` clears it before every dispatch.

#### 5.7 The send path

```
process_send_X_query (sync):  parse content-specific args -> InputMessageContent  (errors: return Status)
  [sendMessage/sendRichMessage only: fast flood path, yet_unsent_message_count_[numeric chat_id] >= 310 -> 429 after 3 s]
  do_send_message(content, query)                                            ~L17762
    parse chat_id, message_thread_id, business_connection_id, ephemeral params, reply_parameters,
          disable_notification, protect_content, allow_paid_broadcast, message_effect_id,
          direct_messages_topic_id, suggested_post_parameters, reply_markup
          (any error -> fail_query_with_error(400, msg); this function returns void)
    resolve_reply_markup_bot_usernames(markup, q, lambda)
      business_connection_id set -> check_business_connection_chat_id
          -> sendBusinessMessage (TdOnReturnBusinessMessageCallback: answers at once with the businessMessage;
             thread/topic/paid-broadcast/suggested-post/ephemeral parameters are ignored; no per-chat
             counter; the reply is NOT checked: get_input_message_reply_to_unchecked drops it if
             reply_parameters.chat_id is set)
      else check_reply_parameters(chat, reply, topic, dm_topic, q, on_success, allow_paid_broadcast)
        on_success(chat_id, topic, checked_reply, q):
          count = yet_unsent_message_count_[chat_id]; if count >= 310 -> fail_query_flood_limit_exceeded
          count++
          ephemeral receiver set -> sendEphemeralMessage(...) else sendMessage(chat, topic, reply_to, options,
                                                                              markup, content)
          handler: TdOnSendMessageCallback(this, chat_id, q)                  ~L6952
TDLib returns the temporary message (state pending) synchronously:
  TdOnSendMessageCallback::on_result
    error -> decrease_yet_unsent_message_count(chat, 1); fail_query_with_error
    ok    -> query_id = get_send_message_query_id(q, is_multisend=false)      // parks q
             on_sent_message(message, query_id): yet_unsent_messages_[{chat, temp_id}] = query_id,
                                                 awaited_message_count++, total_message_count++
later, Client::on_update (~L9910):
  updateMessageSendSucceeded{message, old_message_id} -> on_message_send_succeeded   ~L14052
     add_message; query_id = extract_yet_unsent_message_query_id(chat, old_id)  (count--)
     single: answer Message (or MessageId for "copymessage"); erase pending entry
     multi : push JSON (Message, or MessageId for "forwardmessages"/"copymessages"); awaited--;
             when 0 -> answer JsonMessages(array) or fail with the stored error
  updateMessageSendFailed{message, old_message_id, error} -> on_message_send_failed    ~L14089
     single: fail_query_with_error(error)
     multi : keep the first error; non-special errors become
             'Failed to send message #<k> with the error message "<msg>"' (k = total - awaited + 1, i.e. the
             order of completion, not the index in the request); 401/429/>=500, 406 and
             "Group send failed" are kept as is (and may replace an earlier "Group send failed");
             the query fails once all awaited messages finished, even if some were sent
     then deleteMessages(failed message) via TdOnDeleteFailedToSendMessageCallback (unless closing)
```

Multi-message variants (`is_multisend = true`):

| Method | Handler | TDLib function | Count bookkeeping | Answer |
|---|---|---|---|---|
| `sendMediaGroup` (~L14910) | `get_input_message_contents("media")`; `reply_markup` deliberately not parsed (commented out, `nullptr` is still passed through `resolve_reply_markup_bot_usernames`) | `sendMessageAlbum` (`sendBusinessMessageAlbum` for business, answered at once by `TdOnSendBusinessMessageAlbumCallback`, no counter) | `count += n` before the request (check is `count >= 310` before adding); n is not limited here (TDLib rejects > 10 afterwards, the callback then decrements) | array of Message; `TdOnSendMessageAlbumCallback` `CHECK`s that TDLib returned exactly n messages |
| `forwardMessages`/`copyMessages` (~L14862/L14795) | `get_message_ids(100)` (empty -> 400); `check_reply_parameters` with empty reply and `allow_unknown_user = false`, a fast `>= 310` check, then `check_messages(from_chat, allow_empty = true, Read)`, so missing source messages are silently skipped | `forwardMessages(send_copy = copy, remove_caption)`; no `business_connection_id`, `allow_paid_broadcast` (always false), `reply_parameters` or `reply_markup` | `count += n`; `TdOnForwardMessagesCallback` removes null results and decrements the difference; all null -> 400 `Messages can't be forwarded` | array of MessageId |
| `forwardMessage`/`copyMessage` (~L14845/L14770) | `check_message(from_chat, Read)` first, then `do_send_message(inputMessageForwarded)` | `sendMessage` | single | Message / MessageId |

The album size limit (10) and allowed types are enforced by TDLib (`check_message_group_message_contents` in
td/td/telegram/MessageContent.cpp: `Too many messages to send as an album`).

Stories use the same idea with a separate container, but only for `postStory`: `TdOnPostStoryCallback` calls
`on_sent_story`, which parks the query in `yet_unsent_stories_[{poster_chat_id, story_id}]`; `updateStoryPostSucceeded`
/`Failed` complete it (`on_story_send_succeeded/failed`, ~L14122, both `CHECK` that the entry exists).
`TdOnRepostStoryCallback` (`repostStory`) and `TdOnGetStoryCallback` (`editStory` -> `editBusinessStory`) answer
`JsonStory` immediately from the TDLib result.

Ordering assumption: TDLib delivers the result of `sendMessage` before `updateMessageSendSucceeded/Failed` for that
message; both travel through the same `TdCallback` and `send_closure_later` to the `Client`, so they stay ordered.
`extract_yet_unsent_message_query_id` `CHECK`s the entry exists, i.e. every outgoing message created by TDLib for this
bot must have been registered by `on_sent_message` (the bot sends messages only through these paths;
`use_message_database_ = false`, so no pending messages are resumed from a previous run). A yet unsent message of a
private chat or a basic group (`YetUnsentMessage::is_common_box`) is a send, which the detector of missing messages
counts until TDLib confirms it (`updateMessageSendSucceeded`, as the source `send_succeeded`), fails it
(`on_message_send_failed`) or the instance is closed (`on_closed`, `~Client`): `BotMetrics::on_outgoing_common_box_message`,
the cause `outgoing_unconfirmed` (METRICS.md).

#### 5.8 The `process_*_query` family

183 handlers, 188 table names. Aliases: `kickchatmember` -> ban, `stopmessagelivelocation` -> edit live location (the
handler checks `query->method() == "editmessagelivelocation"`), `getchatmemberscount`, `setstickersetthumb`,
`deletewebhook` -> `process_set_webhook_query` (checks `"setwebhook"`). `close`/`logout` are handled in `on_cmd`.

By domain (contiguous line ranges at cbd8511):

| Range | Group | Count |
|---|---|---|
| L14211-L14385 | bot profile: getMe, my commands, default admin rights, name, description, short description, profile photo, chat menu button, user profile photos/audios | 18 |
| L14386-L15039 | sending: 20 `send*` single messages, copy/forward (4), sendMediaGroup, stopPoll, sendChatAction, sendMessageDraft, sendRichMessageDraft | 29 |
| L15040-L15489 | reactions, `editMessage*` (6), `editEphemeralMessage*` (4), `delete*` (5) | 16 |
| L15490-L15564 | stories (post/repost/edit/delete, business only) | 4 |
| L15565-L15757 | invoice link, stars, gifts catalogue, sendGift, premium, managed bots, verification | 16 |
| L15758-L15989 | games, inline/web-app/guest/callback/shipping/pre-checkout/join-request answers, prepared messages/buttons | 12 |
| L15990-L16075 | chat invite links | 6 |
| L16076-L16344 | business account management, received gifts, emoji status | 18 |
| L16345-L17079 | chat management, pins, suggested posts, chat sticker set, forum topics, members, bans, join requests, boosts | 42 |
| L17080-L17302 | sticker sets | 15 |
| L17303-L17444 | passport errors, custom requests, getUpdates, setWebhook, getWebhookInfo, getFile | 7 |

By implementation pattern (counts from a scan of the bodies; a handler can combine several):

* **P1 - send through `do_send_message`** (22: the 20 `send*` single-message methods + `copyMessage`, `forwardMessage`).
  The handler only parses its content into one `InputMessageContent` and calls `do_send_message`; every common send
  parameter is added in one place. Example: `process_send_document_query` (~L14462): `get_input_file("document")` or
  `There is no document in the request`, `get_input_thumbnail`, `get_caption`, `disable_content_type_detection`,
  `do_send_message(inputMessageDocument(...))`. Multi-sends (3) are hand-written variants of the same flow (5.7).
* **P2 - validate, check, TDLib call, `TdOnOkQueryCallback` -> `true`** (94 handlers, 20 of them without any
  `check_*`/`resolve_*`/`get_chat_member` call, e.g. `setMyName`, sticker-set edits by name, `answerCallbackQuery`;
  the three `editEphemeralMessage*` handlers that delegate to `do_edit_ephemeral_message` also end in
  `TdOnOkQueryCallback`). Synchronous parsing with
  `TRY_RESULT`, then zero or more nested `check_*`, then `send_request(make_object<td_api::f>(...),
  td::make_unique<TdOnOkQueryCallback>(std::move(query)))`. Examples: no check - `process_set_my_name_query` (~L14283);
  chat - `process_leave_chat_query` (~L16793); message - `process_delete_message_query` (~L15394, `AccessRights::Write`,
  `"message to delete"`); chat + user - `process_ban_chat_member_query` (~L16908: `check_chat(Write)` ->
  `check_user_no_fail` -> `banChatMember`).
* **P3 - dedicated `TdOn<X>Callback` that converts the TDLib result to a `Json*` object** (58 handlers use at least
  one; `process_unpin_chat_message_query` mixes P2 and P3). Example:
  `process_get_my_name_query` -> `getBotName` -> `TdOnGetMyNameCallback` (~L7925) -> `answer_query(JsonBotName(text))`.
  A sub-variant **preloads data needed by serialization** before answering: `TdOnGetStickersCallback` (~L8587) calls
  `get_sticker_set_names(set_ids, PromiseCreator::lambda(... send_closure(actor_id, &Client::return_stickers, ...)))`
  because sticker JSON needs set names synchronously; `return_*` (~L17493-L17512) then answer. The edit family uses
  `TdOnEditMessageCallback` (Message JSON from the cache), `TdOnEditInlineMessageCallback` (`true`) and
  `TdOnReturnBusinessMessageCallback`.
* **P4 - answer synchronously from `Client` state** (`getMe`, `getWebhookInfo`, `setWebhook` when nothing changes,
  `getBusinessConnection` on a cache hit, `getChatMemberCount` for private and basic group chats after `check_chat`).
  Example: `process_get_me_query` (~L14211) `answer_query(JsonUser(my_id_, this, true), std::move(query))`.
  `getChatMember` looks similar but answers from the `getChatMember` TDLib result via the `get_chat_member` helper.
* **Triple routing** used by edit/stop-poll/pin methods (31 handlers touch business connections): `inline_message_id`
  (no chat and no message id) -> `editInlineMessage*`; `business_connection_id` -> `check_business_connection_chat_id`
  -> `editBusinessMessage*`; else `check_message(Edit)` -> `editMessage*`. Example: `process_edit_message_text_query`
  (~L15056).
* **Special state machines**: `getUpdates` (long poll, section on updates), `setWebhook`/`deleteWebhook` (webhook
  section), `getFile` (`check_remote_file_id` -> `do_get_file` -> `file_download_listeners_` -> `on_file_download`).

#### 5.9 Metric method ids (fork)

`init_methods` (~L228; also section 4) builds, after the table: `method_stat_names_[0] = "unknown"`, then all
`methods_` keys plus `close` and `logout`, sorted, get ids 1..190 in `method_stat_ids_`. `get_method_stat_id(method)`
(~L434) returns 0 for unknown names; `get_method_stat_name(id)` maps back ("unknown" for out of range). Hook points:
`Client::do_send` sets `query->set_stat_method_id(get_method_stat_id(query->method()))` for non-internal queries;
queries answered without reaching a `Client` compute it themselves (`ClientManager::send` when the restart queue is
full, ~L173; `ClientManager::fail_restart_queries`, ~L513; `ClientManager::on_query_abandoned` in
ClientManagerMetrics.cpp). `init_methods` runs in the first `Client` constructor, so before any bot exists every name
maps to 0. The id is a label only: `BotMetrics` keys its per-method map by it
and prints `Client::get_method_stat_name(id)` as `method="..."`; ids are process-local and change when a method is
added (sorted order), which is harmless because nothing persists them. Aliases get their own label
(`kickchatmember`). `BotMetrics::on_response` special-cases the name `getupdates` (excluded from the duration
histogram). Parsers report input files with `metrics_->on_input_file(query->get_stat_method_id(), type, size)`.

### Actors, threads and lifetimes (which scheduler/thread, actor ownership ActorOwn/ActorShared/ActorId, who creates/destroys what, message passing via send_closure/promises)

* Every `process_*`, parser, `check_*` and `TdOn*Callback::on_result` runs on the `Client` actor, i.e. on the client
  scheduler thread (`SharedData::get_client_scheduler_id()` = 4, ClientParameters.h) shared by `ClientManager`, the
  `HttpServer`/`HttpStatsServer` actors and all bots (telegram-bot-api.cpp creates them there;
  `ClientManager::create_client_actor` uses plain `td::create_actor`, i.e. the current scheduler). CPU-heavy
  parsing (32 KiB markdown via `Client::execute(parseTextEntities)`, deep rich-message JSON, `json_decode` of big
  arguments) blocks all bots; in `--local` mode the fork's `get_input_file` also does a synchronous `td::stat` per
  `file://` argument.
* TDLib requests: `send_request` -> `handlers_.create(callback)` -> `send_closure(td_client_, &td::ClientActor::request,
  id, f)`; results come back via `Client::on_result` (section 3.4/section 4). Callbacks hold a raw `Client *` (safe:
  the `Client` owns `handlers_`) and the `PromisedQueryPtr`. When `closing_ || logging_out_`, `send_request` calls
  `handler->on_result(error)` **synchronously** (closing error) instead of sending, so a callback can run before the
  handler that created it returns; code after a `send_request` call must not touch the moved query or rely on the
  callback not having run.
* Query ownership moves along the continuation chain: handler (by reference) -> lambda capture / `TdOnCheck*Callback`
  -> `on_success(..., PromisedQueryPtr)` -> next callback -> finally `answer_query`/`fail_query*` or a parking container
  (`pending_send_message_queries_`, `yet_unsent_stories_`, `pending_bot_resolve_queries_`, `file_download_listeners_`).
  Slices captured from `query->arg()` stay valid while the `Query` lives (its buffers are heap-owned and do not move
  with the `unique_ptr`).
* Promise-based tails (`get_sticker_set_names` -> `MultiPromiseActorSafe` -> `send_closure(actor_id, &Client::return_*)`)
  re-enter the actor through its mailbox; if the `Client` is gone the closure is dropped and the query is answered by
  its destructor (`429 retry after 5`, reason `dropped`, section 3).
* Timers: `fail_query_flood_limit_exceeded` and upload throttling create released `td::SleepActor`s that own the query.

### State and persistence (in-memory state, on-disk files, formats)

Only in memory, per `Client`; nothing in this area is persisted by the server:

| Member | Content | Cleared |
|---|---|---|
| `pending_send_message_queries_` (`int64` -> `unique_ptr<PendingSendMessageQuery{query, is_multisend, total_message_count, awaited_message_count, messages (JSON strings), error}>`), `current_send_message_query_id_` | parked send queries | on completion; `on_closed` fails the rest (`fail_query_closing`, with LOG(ERROR) "Doesn't receive updateMessageSendFailed") |
| `yet_unsent_messages_` (`{chat_id, temp message_id}` -> `{send_message_query_id}`) | map from TDLib temp message to pending query | per message; `on_closed` clears |
| `yet_unsent_message_count_` (chat_id -> count) | in-flight messages per chat (flood limit 310) | per message/failed request; `on_closed` clears |
| `yet_unsent_stories_` (`{poster_chat_id, temp story_id}` -> `{query}`) | parked `postStory` queries | per story; **not** drained by `on_closed` (a leftover query is answered by `PromiseDeleter` with 429 `retry_after` 5, reason `dropped`, when the map is destroyed with the `Client`) |
| `bot_user_ids_`, `pending_bot_resolve_queries_`, `awaiting_bot_resolve_queries_`, `temp_to_real_bot_user_id_` | login_url username resolution | resolved entries stay cached for the `Client` lifetime |
| `last_send_message_time_` (`WaitFreeHashMap<file size, time>`) | upload throttle buckets (section 3) | `delete_last_send_message_time` via `SleepActor` |
| `delayed_upload_query_count_` (fork) | number of queries, which the upload throttle holds in a `DoSendMessageSleepActor`; `can_close_for_restart` waits for 0 | when the delayed query is re-dispatched to `on_cmd` with `force = true` |
| `file_download_listeners_`, `download_started_file_ids_`, fork `cached_download_file_ids_` | getFile waiters | `on_file_download` |

TDLib runs with `use_message_database_ = false` (`Client::USE_MESSAGE_DATABASE`), so messages pending at shutdown are
not resent after a restart. The fork's graceful restart (`can_close_for_restart`, ~L8693) waits until
`pending_send_message_queries_`, `yet_unsent_messages_`, `yet_unsent_stories_`, `file_download_listeners_`,
`pending_bot_resolve_queries_`, `handlers_` and `cmd_queue_` are all empty, plus `pending_updates_`, the five
`new_*_queues_` and `can_finish_restart_pause()` (no long poll, no webhook change in progress, webhook paused, and
`BotStatActor::get_active_request_count() == 0`, which already covers every unanswered parked query).

### Errors, limits and flood control

* Validation errors: 400 from parsers (5.4). Unknown method: 404 `Not Found: method not found` (probe).
* Per-chat in-flight limit: `MAX_CONCURRENTLY_SENT_CHAT_MESSAGES = 310` checked in `do_send_message.on_success`, the
  fast path of `sendMessage`/`sendRichMessage`, albums and forwards/copies; exceeding it calls
  `fail_query_flood_limit_exceeded` (answer 429 `retry_after` 60 after a 3 s delay, fork reason `server_flood`). Albums
  and forwards/copies (n <= 100) add n after a `>= 310` check, so the counter can exceed the limit by n - 1 (for
  albums n is not limited before TDLib's own check of 10, the excess is decremented when TDLib rejects the album).
  Business sends (`sendBusinessMessage(Album)`) are not counted at all.
* Server-wide limits (active requests/uploads in `do_send`) and the upload throttle in `on_cmd` are in section 3.
* List limits in handlers: `get_message_ids(..., 100)` for forward/copy/delete messages and business deletes,
  `get_strings(country_codes, 12)`, `get_user_ids(added_user_ids, 10)`, `getUserProfilePhotos` limit 1..100 (default
  100), `getUserPersonalChatMessages` 0..20, `open_period` 0..2628000, `cache_time` 0..86400 (default 300) in
  `answerInlineQuery` but 0..2592000 in `answerCallbackQuery`, `star_count` 0..1e9 in `sendPaidMedia` but 0..1e6 in
  `upgradeGift`, `member_limit` 0..100000, `active_period` 0..1e9; text 32768 bytes (`> 1 << 15` -> `Text is too
  long`); sticker emoji 1..20. All `get_integer_arg` limits clamp silently; `grep -o 'get_integer_arg(query[^;]*'
  lists them.
* TDLib errors are mapped by `fail_query_with_error` (section 3.5), sometimes with a default message:
  `check_message` -> `<type> not found`, `TdOnCheckForumTopicCallback` -> `Message thread not found`.
* Multi-send errors: see 5.7 (`Failed to send message #k ...`, `is_special_error_code` = 401, 429, >= 500).
* Errors returned with code 0 from a handler become 400 with LOG(ERROR) in `fail_query_with_error` (any code < 200
  is logged; every code < 400 and 404 is silently turned into 400); always use 400 in handler-level
  `td::Status::Error`.

### Interfaces with other components (inbound/outbound calls)

| Direction | Peer | Interface |
|---|---|---|
| in | `Client::on_cmd` | `(this->*methods_[name])(query)` |
| in | `Client::on_result` | `TdQueryCallback::on_result` of every continuation |
| in | `Client::on_update` | `updateMessageSendSucceeded/Failed`, `updateStoryPostSucceeded/Failed`, `updateFile` (getFile) |
| out | TDLib (`td::ClientActor`) | `send_request(td_api::Function)`; synchronous `Client::execute(parseTextEntities)` |
| out | `Query` | `answer_query(Json*)`, `fail_query`, `fail_query_with_error`, `set_retry_after_error` |
| out | caches (section 4) | `get_chat`, `get_user_info`, `get_message`, `add_message`, `get_business_connection`, `sticker_set_names_` |
| out | `BotMetrics` (fork) | `on_input_file` (in `get_input_file`), `on_download_finished` (getFile) |
| out | serializers | `JsonMessage`, `JsonMessageId`, `JsonMessages`, `JsonUser`, `JsonChatMember`, `JsonFile`, `JsonStickers`, ... |
| out | `WebhookActor` / long poll | only via `process_set_webhook_query`, `process_get_updates_query` (other sections) |

### Changes of this fork in this area (vs upstream e3e9dd8)

`git diff e3e9dd8 origin/master -- telegram-bot-api/Client.cpp` touches this area only with metrics and failure
reasons; no method, parser or check changed behavior:

* `init_methods` builds `method_stat_ids_`/`method_stat_names_`; new statics `get_method_stat_id`,
  `get_method_stat_name` (5.9).
* `get_input_file` reports `BotMetrics::InputFileType::LocalPath` (with `td::stat` size), `Url` (string contains `.`,
  the same rule TDLib uses), `FileId`, `Upload` (with size). A file is counted whenever it is resolved, even if the
  request fails later.
* `do_get_file`/`on_file_download` report `DownloadResult::TooBig/Cached/Completed/Closing/Error`.
* `on_cmd` `close` flood uses `first_start_time_` (kept across TDLib restarts) and `QueryFailReason::CloseFlood`;
  `process_set_webhook_query` passes `QueryFailReason::WebhookChangeFlood`; `fail_query_flood_limit_exceeded` passes
  `ServerFlood`; `fail_query_closing` sets `Closing`; `fail_query_with_error` passes `TelegramFlood` for TDLib 429
  errors with a parsable retry time (so every TDLib flood error of every method is labelled).
* `Client::do_send` (fork wrapper of the old `send`, with `send_delayed` skipping flood checks for queries held
  during a restart) is where the stat method id is attached (5.9).
* Restart support: `can_close_for_restart` lists the parking containers of this area (5.7, State).

### How to extend (concrete recipes: exactly which places to touch, in order, for typical modifications in this area)

**R1. Add a new Bot API method end-to-end** (upstream did exactly this in 8f01750 `setMySettings` and c913c3c
`getUniqueGift`, both visible with `git show <sha>` in /home/user/telegram-bot-api):

1. Check TDLib first: the function and result types in td/td/generate/scheme/td_api.tl. If the
   function is missing, the work starts in TDLib (td-patches), not here.
2. Client.h: declare `td::Status process_<snake_name>_query(PromisedQueryPtr &query);` in the `process_*` block
   (~L931-L1113, keep the order of `init_methods`).
3. Client.cpp `init_methods` (~L228): `methods_.emplace("<lowercasename>", &Client::process_<snake_name>_query);`.
   The key must be all lower case (dispatch lower-cases the request). The metric id and the `method` label appear
   automatically. Add to `is_local_method` only if the method must bypass server flood control (it normally must not;
   `Client::do_send` skips the active-request/upload limits for local methods). Note that every method whose name
   does not start with `get` (and is not `setwebhook`/`deletewebhook`/`close`/`logout`) can also be called as a
   webhook reply (`WebhookActor`, ~L673 of WebhookActor.cpp: the reply's `method` field becomes a `Query` with a
   promise-less `PromisedQueryPtr`, so its answer is discarded); name a side-effect-free reader `get*` and keep side
   effects out of `get*` methods.
4. Parse arguments at the top of the handler, synchronously, with the helpers of 5.2/5.3; on a validation error
   `return td::Status::Error(400, "...")` without touching `query`. For a new JSON object type write the two-level
   parser pair (R3). Copy what you need out of `query->arg()` (`.str()`) before moving the query if the value is used
   after the query could be gone; Slices are fine inside the continuation that receives the query.
5. Choose the pattern:
   * returns `True`: P2 - `send_request(make_object<td_api::f>(...), td::make_unique<TdOnOkQueryCallback>(std::move(query)))`;
   * returns an object: P3 - add `class TdOn<X>Callback;` to the Client.h forward-declaration list (~L335-L397), define
     it in the `TdOn*` region of Client.cpp before first use (~L6796-L8640): on error
     `return fail_query_with_error(std::move(query_), move_object_as<td_api::error>(result));`, then
     `CHECK(result->get_id() == td_api::T::ID)` and `answer_query(JsonX(...), std::move(query_))`; add a `Json*` class
     (forward-declared in Client.h ~L147-L333, defined in the Json region of Client.cpp ~L484-L6795 before the
     `TdOn*` classes that use it) if no serializer fits; if serialization needs sticker-set names, preload
     with `get_sticker_set_names` and answer from a `return_*` member (P3 sub-variant);
   * sends a message: P1 - build an `InputMessageContent` and call `do_send_message(content, std::move(query))`;
     return `td::Status::OK()`.
6. Wrap the TDLib call in the needed checks in this order: business connection (if the method supports
   `business_connection_id`), then `check_chat`/`check_message`/`check_user`, choosing `AccessRights` by the strictest
   operation; use `check_user_no_fail` when TDLib can resolve the user itself.
7. If the reply markup can contain an inline keyboard, parse it with `get_reply_markup(query.get(), bot_user_ids_)`
   and call `resolve_reply_markup_bot_usernames` in the same synchronous turn (5.6).
8. Always `return td::Status::OK()` after the query was moved; never return an error after moving it.
9. Tests/docs: METRICS.md needs no change (labels are dynamic); add the method to any fork doc only if it changes
   fork-specific behavior. Offline tests can only cover validation and dispatch: start a server with the harness of
   test/restart/restart_test.py (`testlib.prepare_work_dir` + `testlib.Server`) and assert on 400 texts and on
   `tgbotapi_bot_requests_total{method="<lowercasename>"}` (labels `bot`, `method`, `code`, `reason`, probe); note that
   `testlib.Server` starts the server with `--local` unless `local=False` is passed, so server-wide flood control and
   the upload throttle are exercised only by such a server (the upload throttle by `hot_delayed_uploads` of
   test/restart/hot_handover_test.py), and that any request needing a TDLib network round trip (most
   `check_chat`/`getMessage` cache misses) just hangs offline. Anything that needs Telegram must be checked against the real API. If the method adds metrics,
   `test/test_docs.py` (run by `test/run_all.sh`) requires them in METRICS.md. Build only with your own build
   directory.

**R2. Add a common parameter to all send methods**: add the parsing next to the others at the top of
`do_send_message` (~L17762; return via `fail_query_with_error(std::move(query), 400, ...)` because the function is
`void`), capture it into the lambda, pass it to `get_message_send_options` (extend it; it has exactly 4 callers:
`do_send_message`, `process_send_media_group_query`, `process_forward_messages_query`, `process_copy_messages_query`)
or to `sendMessage`. `copyMessage`/`forwardMessage` go through `do_send_message` and get the parameter for free. Then
repeat for the hand-written multi-sends (`process_send_media_group_query`, `process_forward_messages_query`,
`process_copy_messages_query`) and decide for the business path (`sendBusinessMessage(Album)`) and ephemeral path
(`sendEphemeralMessage` uses only `protect_content`).

**R3. Add a JSON object argument** (e.g. a new `InputXxx`): level 2 `static td::Result<object_ptr<td_api::T>>
get_x(td::JsonValue &&value)` (type check -> fields -> nested parsers, every error with code 400; `const` member
instead of `static` if it calls `get_input_file`), level 1 `get_x(const Query *query)` with `json_decode` and
`Can't parse X: ` wrapping (recommended; not all existing parsers wrap, 5.2); arrays with
`get_array`/`get_array_generic`; declare both in Client.h (~L589-L910). Use `get_input_file(query, td::Slice(),
string, force_file)` for files inside JSON so that `attach://` and `file://` work and metrics are counted (with
`field_name` empty, only `attach://<name>` reaches multipart files; with `force_file = true` any other string except a
`--local` `file://` path yields `nullptr`, so check for it).

**R4. Add a new message content type that is sent**: content parser in a new `process_send_x_query` (P1). If its
answer must differ from `Message` (as `copyMessage` -> `MessageId`), add a method-name branch in
`on_message_send_succeeded` (~L14052); if TDLib returns several messages, model it on `TdOnSendMessageAlbumCallback`
(`get_send_message_query_id(q, true)` + `on_sent_message` per message + count bookkeeping).

**R5. Add a new place that parks queries**: add the container, answer every parked query in `on_closed`
(`fail_query_closing`), add an `empty()` condition to `can_close_for_restart` (fork) and, if useful, a field in
`get_cache_stats` (fork); make every completion path tolerate `closing_`/`logging_out_`.

**R6. Add a new `check_*` helper**: template on `OnSuccess` (current fork) with a `TdOnCheck<X>Callback<OnSuccess>`
template declared next to the others (Client.h ~L452-L476); fail the query on error with a default message; call
`on_success` synchronously on a cache hit. Expect to rewrite it to `td::Action` when merging upstream (see hotspots).

### Pitfalls, invariants and upstream-merge hotspots

* **`json_decode` decodes in place.** Strings with escape sequences shrink inside the query buffer, so an argument must
  be decoded at most once; never re-read `query->arg(x)` (or re-dispatch the query to a handler) after it was parsed.
* **Top-level vs JSON booleans differ**: `to_bool("yes")` is true, but inside JSON only real booleans are accepted.
  Top-level integers never fail (`td::to_integer` garbage -> 0, then clamp); add explicit checks if 0 is ambiguous.
* `get_input_entities` ignores undecodable JSON and non-array values silently (probe); a malformed element inside a
  valid array still fails with `Can't parse MessageEntity: ...`; `parse_mode` overrides `entities`.
* **Stale unresolved bot usernames (code reading, not reproduced at runtime):** if `get_reply_markup` fails in the
  middle of an inline keyboard after registering a `login_url.bot_username`, or a handler returns an error after
  `get_reply_markup` but before `resolve_*` (e.g. `editMessageMedia` with invalid `media`), the names stay in
  `bot_user_ids_.unresolved_bot_usernames_` until the next `on_cmd`. `copyMessage`/`forwardMessage` call
  `do_send_message` from a TDLib callback (after `check_message`), i.e. without the `on_cmd` reset; with no
  `reply_markup`, `get_reply_markup` returns nullptr without clearing and `resolve_reply_markup_bot_usernames` hits
  `CHECK(reply_markup != nullptr)`; with an inline keyboard the stale names are resolved for the wrong query (may fail
  it with `bot "x" not found`). Same code in upstream/master. A defensive fix is to clear the set at the start of
  `do_send_message` or when `get_reply_markup(const Query *)` returns early.
* `TdOnSendMessageAlbumCallback` `CHECK`s `messages_.size() == message_count_`; `extract_yet_unsent_message_query_id`
  and `on_message_send_succeeded` `CHECK` that every outgoing message was registered (5.7). Any new path that sends
  messages through TDLib must register them or TDLib's success update aborts the process.
* `decrease_yet_unsent_message_count` `CHECK`s the counter: increment exactly once per message that you will later see
  in `updateMessageSendSucceeded/Failed`, and decrement on request failure.
* `message_type` strings passed to `check_message(s)` are stored as `td::Slice` in callbacks: pass string literals.
* `check_message` with `allow_empty = true` turns any TDLib error into "no message" (`message_id` 0).
* `allow_paid_broadcast` skips the chat lookup for positive ids `< 2^40`; code after the check must not assume the
  chat is cached (`get_chat` can be null; `check_message_topic` `CHECK`s `chat_info != nullptr || allow_unknown_user`).
* Business variants ignore several common parameters (5.7); keep this in mind when adding a parameter.
* All method work shares one thread with every bot (Actors section); keep parsers linear and avoid blocking calls.
* Upload metrics are counted at parse time; a request that fails later still increments
  `tgbotapi_bot_input_files_total` (probe: the album above never reached Telegram).
* `TdOnCheckChatCallback` `CHECK`s `chat_info->title == chat->title_` and `TdOnCheck*Callback`s `CHECK` that the
  object "must have already been received through updates": a new check must rely on the same TDLib guarantee
  (updates before the function result) or fail softly.
* `process_*` must not return an error after moving `query`: `on_cmd` then calls
  `fail_query_with_error(std::move(query), ...)` on a null `PromisedQueryPtr`, which dereferences it
  (`query->set_error` / `set_retry_after_error` / `*query` in LOG) - a null-pointer crash, not a clean `CHECK`.
* Upload metrics can over-count (probe): `get_input_thumbnail(query, object, allow_legacy = true)`, called by
  `get_input_media` for every InputMedia item of any type, falls back to a top-level multipart `thumbnail`/`thumb`
  file, so `sendMediaGroup` with 2 photos plus one `thumbnail` upload reported
  `tgbotapi_bot_input_files_total{type="upload"} 4` and 6000 bytes for 2000+3000+500 uploaded bytes.
* Method-name string comparisons are scattered and use the lower-cased name: `on_message_send_succeeded`
  (`copymessage`, `forwardmessages`, `copymessages`), `process_edit_message_live_location_query`
  (`editmessagelivelocation`), `process_set_webhook_query`/`do_set_webhook` (`setwebhook`), `fail_query_with_error`
  (`setchatmembertag`), `is_local_method`, `BotMetrics::on_response` (`getupdates`), `ClientManager::send`
  (`close`, `getupdates`, `setwebhook`, `deletewebhook`), `Query::Query` (`getupdates`), `WebhookActor`
  (webhook-reply filter). An alias or a renamed method must be checked against all of them.
* **Upstream-merge hotspots** (`git log e3e9dd8..upstream/master`, 56 commits, 1452 changed lines in Client.cpp):
  * c1bba70 "Use td::Action instead of template OnSuccess": every `check_*`/`resolve_*` loses its template parameter
    and takes typed `td::Action<void(...)>` aliases (`OnChatChecked`, `OnMessageChecked`, `OnReplyParametersChecked`,
    ...); `TdOnCheck*Callback` stop being templates; `AccessRights` gains `ReadEphemeral`, `EditEphemeral`,
    `WriteEphemeral`; `check_message_topic` gains an `AccessRights` parameter; `check_users` is added. Any fork code
    calling these helpers or adding new ones conflicts.
  * 9 new methods (`setmysettings`, `sendwidget`, `sendsharedwidget`, `editmessagewidgetdata`, `editsharedwidgetdata`,
    `getuniquegift`, `getchatsharethemebackdrops`, `answerwidgetquery`, `deletebusinessaccountgift`): conflicts in
    `init_methods` and the Client.h declaration block if the fork adds methods nearby; metric ids shift (harmless).
  * TDLib 1.8.71 `SleepActor` takes a plain lambda: conflicts with the fork's `fail_query_flood_limit_exceeded`
    (`QueryFailReason::ServerFlood`) and with the upload throttle in `on_cmd`.
  * `process_get_me_query` gains a `my_bot_type_` check (500 `Failed to get information about the bot` if unset);
    ephemeral-message handling changes in 357c1f5 (`do_send_message`, `get_ephemeral_message_parameters`), 72fd758
    (`check_chat_access`, `do_edit_ephemeral_message`, edit/delete ephemeral handlers), 0820571
    (`check_reply_parameters`, `check_chat_no_fail`), 524c413 and 114fe93 (update handling).
  * Fork-only hunks to re-apply: `get_input_file` metrics, `do_get_file`/`on_file_download` metrics, `init_methods`
    metric ids, failure reasons in `on_cmd`/`process_set_webhook_query`/`fail_query_*`.

### Open questions

* Does TDLib always deliver `updateMessageSendSucceeded/Failed` for `sendEphemeralMessage` results (the query is
  parked like a normal send)? Partially checked: `MessagesManager::send_ephemeral_message` (td/td/telegram/
  MessagesManager.cpp) builds the message with `get_message_to_send` and sends it with the same `do_send_message`
  pipeline as `sendMessage`, and `send_update_message_send_succeeded` has no ephemeral special case, so the updates are
  expected; the server-side failure paths for ephemeral messages were not traced (unverified).
* Is the stale `unresolved_bot_usernames_` crash (Pitfalls) reachable in practice? It needs a `copyMessage`/
  `forwardMessage` whose `getMessage` answer arrives right after a failed handler of the same bot; reproducing it
  requires network access, which the offline harness lacks.
* Are queries ever re-dispatched to a handler after `json_decode` mutated their arguments (e.g. by future restart
  logic)? Today restart queues only hold queries that have not reached `Client` (section 2); keep it that way.
* `yet_unsent_stories_` is not drained in `on_closed`; whether TDLib always sends `updateStoryPostFailed` before
  closing is unverified (also noted in section 3). If it does not, the query is not lost: it is answered with 429
  `retry_after` 5 (reason `dropped`) by `PromiseDeleter` when `finish_closing` stops the `Client` and the map is
  destroyed.

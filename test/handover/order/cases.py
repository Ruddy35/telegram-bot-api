#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""The cases of the order test: a request for every method of the Bot API and for every handler of an answer of TDLib in
Client.cpp, and an event for every update of TDLib, which the server handles. order_test.py compares these lists with
the sources of the server."""
from fake_tdlib import (BOT_ID, CONNECTION, GROUP, NOW, SCOPES, STRANGER, TOPIC, USER,
                        api_message_id, text_id)

ID = text_id()
OTHER_CHAT = SCOPES['channel'][0]  # of a case in another chat
MESSAGE, POLL_MESSAGE, OLD_MESSAGE = api_message_id(1), api_message_id(2), api_message_id(8)
KEYBOARD = {'inline_keyboard': [[{'text': 'button', 'callback_data': 'data'}]]}
LOGIN_KEYBOARD = {'inline_keyboard': [[{'text': 'login', 'login_url': {
    'url': 'https://example.com', 'bot_username': 'bot_%s' % ID}}]]}
PHOTO = {'type': 'photo', 'media': 'file %s' % ID}
STICKER = {'sticker': 'file %s' % ID, 'emoji_list': ['\U0001f600'], 'format': 'static'}
ARTICLE = {'type': 'article', 'id': '1', 'title': 'title', 'input_message_content': {'message_text': 'text'}}


class Case:
    """A request to the Bot API. chat is the type of its chat, one of SCOPES; the fields of params with the value None
    aren't sent. A tagged case has an identifier of the case in every request, which the server sends to TDLib; the
    others begin one after another. is_ok is false, if the answer without a handover is an error. FakeTdlib knows some
    of the variants."""

    def __init__(self, method, chat='user', variant='', /, is_tagged=True, is_ok=True, **params):
        self.method, self.chat, self.variant = method, chat, variant
        self.is_tagged, self.is_ok = is_tagged, is_ok
        self.name = method + (' ' + variant if variant else '') + ' in ' + chat
        self.params = {'chat_id': SCOPES[chat][0], **params}
        self.params = {name: value for name, value in self.params.items() if value is not None}


def send(method, chat='user', variant='', /, **params):
    return Case(method, chat, variant, **params)


def bot(method, variant='', /, **params):
    """A method without a chat, whose request has the text of the case in one of its parameters."""
    return Case(method, 'user', variant, **{'chat_id': None, **params})


def alone(method, variant='', /, **params):
    """A method, whose request to TDLib has nothing of the case."""
    return Case(method, 'user', variant, is_tagged=False, chat_id=None, **params)


def business(method, variant='', /, **params):
    return Case(method, 'user', ('business ' + variant).strip(), business_connection_id=CONNECTION,
                **{'chat_id': None, **params})


FILE = 'file %s' % ID
LOCAL_FILE = 'file:///nonexistent/%s' % ID  # of a local Bot API server; some methods need an uploaded file
CHECKLIST = {'title': 'title', 'tasks': [{'id': 1, 'text': 'task'}]}
STORY = {'content': {'type': 'photo', 'photo': LOCAL_FILE}, 'active_period': 86400}
INVOICE = {'title': 'title %s' % ID, 'description': 'description', 'payload': 'payload', 'currency': 'XTR',
           'prices': [{'label': 'label', 'amount': 1}]}

REQUESTS = [
    # the bot
    alone('getMe'),
    bot('getMyCommands', language_code=ID),
    Case('getMyCommands', 'group', 'chat', chat_id=None, scope={'type': 'chat', 'chat_id': -GROUP}),
    Case('getMyCommands', 'group', 'member', chat_id=None,
         scope={'type': 'chat_member', 'chat_id': -GROUP, 'user_id': STRANGER}),
    bot('setMyCommands', language_code=ID, commands=[{'command': 'start', 'description': 'description'}]),
    Case('setMyCommands', 'group', 'member', chat_id=None, commands=[{'command': 'start', 'description': 'text'}],
         scope={'type': 'chat_member', 'chat_id': -GROUP, 'user_id': STRANGER}),
    bot('deleteMyCommands', language_code=ID),
    Case('deleteMyCommands', 'group', 'member', chat_id=None,
         scope={'type': 'chat_member', 'chat_id': -GROUP, 'user_id': STRANGER}),
    alone('getMyDefaultAdministratorRights'),
    alone('setMyDefaultAdministratorRights', rights={'can_manage_chat': True}),
    bot('getMyName', language_code=ID),
    bot('setMyName', language_code=ID, name='name'),
    bot('setMyProfilePhoto', photo={'type': 'static', 'photo': LOCAL_FILE}),
    alone('removeMyProfilePhoto'),
    bot('getMyDescription', language_code=ID),
    bot('setMyDescription', language_code=ID, description='description'),
    bot('getMyShortDescription', language_code=ID),
    bot('setMyShortDescription', language_code=ID, short_description='description'),
    Case('getChatMenuButton'),
    alone('getChatMenuButton', 'default'),
    Case('setChatMenuButton', menu_button={'type': 'commands'}),
    alone('setChatMenuButton', 'default', menu_button={'type': 'commands'}),
    bot('getUserProfilePhotos', user_id=USER),
    bot('getUserProfileAudios', user_id=USER),

    # messages
    send('sendMessage', text='text'),
    send('sendMessage', 'group', text='text'),
    send('sendMessage', 'supergroup', text='text'),
    send('sendMessage', 'channel', text='text'),
    send('sendMessage', 'supergroup', 'topic', text='text', message_thread_id=TOPIC),
    send('sendMessage', 'user', 'reply', text='text', reply_parameters={'message_id': MESSAGE}),
    send('sendMessage', 'supergroup', 'reply in a topic to another chat', text='text', message_thread_id=TOPIC,
         reply_parameters={'message_id': MESSAGE, 'chat_id': OTHER_CHAT}),
    send('sendMessage', 'supergroup', 'username', chat_id='@name_' + ID, text='text'),
    send('sendMessage', 'user', 'login button', text='text', reply_markup=LOGIN_KEYBOARD),
    send('sendRichMessage', rich_message={'html': '<b>text</b>'}),
    send('sendAnimation', animation=FILE),
    send('sendAudio', audio=FILE),
    send('sendDice'),
    send('sendDocument', document=FILE),
    send('sendLivePhoto', live_photo=FILE, photo=FILE),
    send('sendPhoto', photo=FILE),
    send('sendSticker', sticker=FILE),
    send('sendVideo', video=FILE),
    send('sendVideoNote', video_note=FILE),
    send('sendVoice', voice=FILE),
    send('sendPaidMedia', 'channel', star_count=1, media=[PHOTO]),
    send('sendGame', game_short_name='game'),
    send('sendInvoice', **INVOICE),
    send('sendLocation', latitude=1.5, longitude=2.5),
    send('sendVenue', latitude=1.5, longitude=2.5, title='title', address='address'),
    send('sendContact', phone_number='1', first_name='name'),
    send('sendPoll', 'group', question='question', options=['one', 'two']),
    business('sendMessage', chat_id=USER, text='text'),
    business('sendChecklist', chat_id=USER, checklist=CHECKLIST),
    business('sendMediaGroup', chat_id=USER, media=[PHOTO, PHOTO]),
    business('sendChatAction', chat_id=USER, action='typing'),
    send('sendMediaGroup', media=[PHOTO, PHOTO]),
    send('sendMediaGroup', 'supergroup', 'reply in a topic to another chat', media=[PHOTO, PHOTO],
         message_thread_id=TOPIC, reply_parameters={'message_id': MESSAGE, 'chat_id': OTHER_CHAT}),
    send('copyMessage', 'group', from_chat_id=-GROUP, message_id=MESSAGE),
    send('copyMessages', 'group', from_chat_id=-GROUP, message_ids=[MESSAGE, OLD_MESSAGE]),
    send('copyMessages', 'supergroup', 'from another chat to a topic', from_chat_id=OTHER_CHAT,
         message_ids=[MESSAGE, OLD_MESSAGE], message_thread_id=TOPIC),
    send('forwardMessage', 'group', from_chat_id=-GROUP, message_id=MESSAGE),
    send('forwardMessages', 'group', from_chat_id=-GROUP, message_ids=[MESSAGE, OLD_MESSAGE]),
    send('forwardMessages', 'supergroup', 'from another chat to a topic', from_chat_id=OTHER_CHAT,
         message_ids=[MESSAGE, OLD_MESSAGE], message_thread_id=TOPIC),
    send('sendMessage', 'user', 'deleted at once', text='text', is_ok=False),
    send('sendMessage', 'user', 'not sent', text='text', is_ok=False),
    send('sendMessage', 'stranger', text='text', allow_paid_broadcast=True),  # without a request about the chat
    send('sendChatAction', action='typing'),
    send('sendMessageDraft', draft_id=5, text='text'),
    send('sendRichMessageDraft', draft_id=5, rich_message={'html': '<b>text</b>'}),
    send('setMessageReaction', message_id=MESSAGE, reaction=[{'type': 'emoji', 'emoji': '\U0001f44d'}]),
    send('stopPoll', message_id=POLL_MESSAGE),
    send('stopPoll', 'user', 'deleted', message_id=POLL_MESSAGE, is_ok=False),
    business('stopPoll', chat_id=USER, message_id=MESSAGE),

    # edited and deleted messages
    send('editMessageText', message_id=MESSAGE, text='text', reply_markup=KEYBOARD),
    send('editMessageCaption', message_id=MESSAGE, caption='caption'),
    send('editMessageMedia', message_id=MESSAGE, media=PHOTO),
    send('editMessageReplyMarkup', message_id=MESSAGE, reply_markup=KEYBOARD),
    send('editMessageLiveLocation', message_id=MESSAGE, latitude=1.5, longitude=2.5),
    send('stopMessageLiveLocation', message_id=MESSAGE),
    send('editMessageChecklist', message_id=MESSAGE, checklist=CHECKLIST),
    bot('editMessageText', 'inline', inline_message_id=ID, text='text'),
    bot('editMessageCaption', 'inline', inline_message_id=ID, caption='caption'),
    bot('editMessageMedia', 'inline', inline_message_id=ID, media=PHOTO),
    bot('editMessageReplyMarkup', 'inline', inline_message_id=ID, reply_markup=KEYBOARD),
    bot('editMessageLiveLocation', 'inline', inline_message_id=ID, latitude=1.5, longitude=2.5),
    business('editMessageText', chat_id=USER, message_id=MESSAGE, text='text'),
    business('editMessageCaption', chat_id=USER, message_id=MESSAGE, caption='caption'),
    business('editMessageMedia', chat_id=USER, message_id=MESSAGE, media=PHOTO),
    business('editMessageReplyMarkup', chat_id=USER, message_id=MESSAGE, reply_markup=KEYBOARD),
    business('editMessageLiveLocation', chat_id=USER, message_id=MESSAGE, latitude=1.5, longitude=2.5),
    business('editMessageChecklist', chat_id=USER, message_id=MESSAGE, checklist=CHECKLIST),
    send('editEphemeralMessageText', 'group', receiver_user_id=USER, ephemeral_message_id=1, text='text'),
    send('editEphemeralMessageMedia', 'group', receiver_user_id=USER, ephemeral_message_id=1, media=PHOTO),
    send('editEphemeralMessageCaption', 'group', receiver_user_id=USER, ephemeral_message_id=1, caption='caption'),
    send('editEphemeralMessageReplyMarkup', 'group', receiver_user_id=USER, ephemeral_message_id=1,
         reply_markup=KEYBOARD),
    send('sendMessage', 'group', 'ephemeral', text='text', receiver_user_id=USER),
    send('deleteMessage', message_id=MESSAGE),
    send('deleteMessages', message_ids=[MESSAGE, OLD_MESSAGE]),
    send('deleteEphemeralMessage', 'group', receiver_user_id=USER, ephemeral_message_id=1),
    send('deleteMessageReaction', 'group', message_id=MESSAGE, user_id=STRANGER),
    send('deleteMessageReaction', 'supergroup', 'of a chat', message_id=MESSAGE, actor_chat_id=OTHER_CHAT),
    send('deleteAllMessageReactions', 'group', user_id=STRANGER),
    send('deleteAllMessageReactions', 'supergroup', 'of a chat', actor_chat_id=OTHER_CHAT),
    send('approveSuggestedPost', 'channel', message_id=MESSAGE),
    send('declineSuggestedPost', 'channel', message_id=MESSAGE),

    # stories
    business('postStory', **STORY),
    business('postStory', 'not posted', **STORY, is_ok=False),
    business('repostStory', from_chat_id=OTHER_CHAT, from_story_id=1, active_period=86400),
    business('editStory', story_id=1, content=STORY['content']),
    business('deleteStory', story_id=1),

    # payments and gifts
    bot('createInvoiceLink', **INVOICE),
    business('createInvoiceLink', **INVOICE),
    alone('getMyStarBalance'),
    alone('getStarTransactions'),
    bot('refundStarPayment', user_id=USER, telegram_payment_charge_id=ID),
    bot('editUserStarSubscription', user_id=USER, telegram_payment_charge_id=ID, is_canceled=True),
    alone('getAvailableGifts'),
    bot('sendGift', user_id=USER, gift_id='5'),
    send('sendGift', 'channel', gift_id='5'),
    bot('giftPremiumSubscription', user_id=USER, month_count=3, star_count=1000),
    business('getBusinessAccountGifts'),
    bot('getUserGifts', user_id=USER),
    send('getChatGifts', 'channel'),
    business('convertGiftToStars', owned_gift_id=ID),
    business('upgradeGift', owned_gift_id=ID),
    business('transferGift', owned_gift_id=ID, new_owner_chat_id=USER),

    # other bots, users and the business account
    bot('getManagedBotToken', user_id=USER),
    bot('replaceManagedBotToken', user_id=USER),
    bot('getManagedBotAccessSettings', user_id=USER),
    bot('setManagedBotAccessSettings', user_id=USER, is_access_restricted=True),
    bot('verifyUser', user_id=USER),
    bot('removeUserVerification', user_id=USER),
    send('verifyChat', 'channel'),
    send('removeChatVerification', 'channel'),
    bot('setUserEmojiStatus', user_id=USER, emoji_status_custom_emoji_id='5'),
    bot('getUserPersonalChatMessages', user_id=USER, limit=2),
    bot('setPassportDataErrors', user_id=USER, errors=[
        {'source': 'data', 'type': 'passport', 'field_name': 'name', 'data_hash': 'ZGF0YQ==', 'message': 'wrong'}]),
    business('getBusinessConnection'),
    business('readBusinessMessage', chat_id=USER, message_id=MESSAGE),
    business('deleteBusinessMessages', message_ids=[MESSAGE]),
    business('setBusinessAccountName', first_name='name'),
    business('setBusinessAccountUsername', username='name'),
    business('setBusinessAccountBio', bio='bio'),
    business('setBusinessAccountProfilePhoto', photo={'type': 'static', 'photo': LOCAL_FILE}),
    business('removeBusinessAccountProfilePhoto'),
    business('setBusinessAccountGiftSettings', show_gift_button=True, accepted_gift_types={
        'unlimited_gifts': True, 'limited_gifts': True, 'unique_gifts': True, 'premium_subscription': True,
        'gifts_from_channels': True}),
    business('getBusinessAccountStarBalance'),
    business('transferBusinessAccountStars', star_count=1),

    # games, queries and prepared messages
    send('setGameScore', message_id=MESSAGE, user_id=STRANGER, score=5),
    bot('setGameScore', 'inline', inline_message_id=ID, user_id=USER, score=5),
    send('getGameHighScores', message_id=MESSAGE, user_id=STRANGER),
    bot('getGameHighScores', 'inline', inline_message_id=ID, user_id=USER),
    bot('answerWebAppQuery', web_app_query_id=ID, result=ARTICLE),
    bot('answerWebAppQuery', 'login button', web_app_query_id=ID, result=dict(ARTICLE, reply_markup=LOGIN_KEYBOARD)),
    bot('answerGuestQuery', guest_query_id=str(USER), result=ARTICLE),
    bot('answerInlineQuery', inline_query_id=str(USER), results=[ARTICLE]),
    bot('answerInlineQuery', 'login button', inline_query_id=str(USER),
        results=[dict(ARTICLE, reply_markup=LOGIN_KEYBOARD)]),
    bot('answerChatJoinRequestQuery', chat_join_request_query_id=str(USER), result='approve'),
    bot('sendChatJoinRequestWebApp', chat_join_request_query_id=str(USER), web_app_url='https://example.com'),
    bot('savePreparedInlineMessage', user_id=USER, result=ARTICLE, allow_user_chats=True),
    bot('savePreparedKeyboardButton', user_id=USER, button={
        'text': 'button', 'request_chat': {'request_id': 1, 'chat_is_channel': False}}),
    bot('answerCallbackQuery', callback_query_id=str(USER)),
    bot('answerShippingQuery', shipping_query_id=str(USER), ok=False, error_message='error'),
    bot('answerPreCheckoutQuery', pre_checkout_query_id=str(USER), ok=True),
    bot('answerCustomQuery', custom_query_id=str(USER), data='data'),
    bot('sendCustomRequest', method=ID, parameters='{}'),

    # chats
    Case('getChat'),
    Case('getChat', 'bot'),
    Case('getChat', 'group'),
    Case('getChat', 'supergroup'),
    Case('getChat', 'channel'),
    Case('setChatPhoto', 'group', photo=LOCAL_FILE),
    Case('deleteChatPhoto', 'group'),
    Case('setChatTitle', 'group', title='title'),
    Case('setChatPermissions', 'supergroup', permissions={'can_send_messages': True}),
    Case('setChatDescription', 'supergroup', description='description'),
    Case('pinChatMessage', 'group', message_id=MESSAGE),
    business('pinChatMessage', chat_id=USER, message_id=MESSAGE),
    Case('unpinChatMessage', 'group', message_id=MESSAGE),
    Case('unpinChatMessage', 'group', 'last'),
    business('unpinChatMessage', chat_id=USER, message_id=MESSAGE),
    Case('unpinAllChatMessages', 'supergroup'),
    Case('setChatStickerSet', 'supergroup', sticker_set_name=ID),
    Case('deleteChatStickerSet', 'supergroup'),
    alone('getForumTopicIconStickers'),
    Case('createForumTopic', 'supergroup', name='name'),
    Case('editForumTopic', 'supergroup', message_thread_id=TOPIC, name='name'),
    Case('closeForumTopic', 'supergroup', message_thread_id=TOPIC),
    Case('reopenForumTopic', 'supergroup', message_thread_id=TOPIC),
    Case('deleteForumTopic', 'supergroup', message_thread_id=TOPIC),
    Case('unpinAllForumTopicMessages', 'supergroup', message_thread_id=TOPIC),
    Case('editGeneralForumTopic', 'supergroup', name='name'),
    Case('closeGeneralForumTopic', 'supergroup'),
    Case('reopenGeneralForumTopic', 'supergroup'),
    Case('hideGeneralForumTopic', 'supergroup'),
    Case('unhideGeneralForumTopic', 'supergroup'),
    Case('unpinAllGeneralForumTopicMessages', 'supergroup'),
    Case('getChatMember', 'supergroup', user_id=STRANGER),
    Case('getChatAdministrators', 'group'),
    Case('getChatAdministrators', 'supergroup'),
    Case('getChatMemberCount', 'user'),
    Case('getChatMemberCount', 'group'),
    Case('getChatMemberCount', 'supergroup'),
    Case('getChatMembersCount', 'supergroup'),
    Case('leaveChat', 'group'),
    Case('promoteChatMember', 'supergroup', user_id=STRANGER, can_change_info=True),
    Case('setChatAdministratorCustomTitle', 'supergroup', user_id=STRANGER, custom_title='title'),
    Case('setChatMemberTag', 'supergroup', user_id=STRANGER, tag='tag'),
    Case('banChatMember', 'supergroup', user_id=STRANGER),
    Case('kickChatMember', 'supergroup', user_id=USER),
    Case('restrictChatMember', 'supergroup', user_id=STRANGER, permissions={'can_send_messages': True}),
    Case('unbanChatMember', 'supergroup', user_id=STRANGER),
    Case('unbanChatMember', 'supergroup', 'only banned', user_id=STRANGER, only_if_banned=True),
    Case('banChatSenderChat', 'supergroup', sender_chat_id=OTHER_CHAT),
    Case('unbanChatSenderChat', 'supergroup', sender_chat_id=OTHER_CHAT),
    Case('approveChatJoinRequest', 'supergroup', user_id=STRANGER),
    Case('declineChatJoinRequest', 'supergroup', user_id=STRANGER),
    Case('getUserChatBoosts', 'supergroup', user_id=STRANGER),
    Case('exportChatInviteLink', 'supergroup'),
    Case('createChatInviteLink', 'supergroup'),
    Case('createChatSubscriptionInviteLink', 'channel', subscription_period=2592000, subscription_price=1),
    Case('editChatInviteLink', 'supergroup', invite_link=ID),
    Case('editChatSubscriptionInviteLink', 'channel', invite_link=ID),
    Case('revokeChatInviteLink', 'supergroup', invite_link=ID),

    # stickers and files
    bot('getStickerSet', name=ID),
    bot('getCustomEmojiStickers', custom_emoji_ids=[str(USER)]),
    bot('uploadStickerFile', user_id=USER, sticker=FILE, sticker_format='static'),
    bot('createNewStickerSet', user_id=USER, name=ID, title='title', stickers=[STICKER]),
    bot('addStickerToSet', user_id=USER, name=ID, sticker=STICKER),
    bot('replaceStickerInSet', user_id=USER, name=ID, old_sticker=FILE, sticker=STICKER),
    bot('setStickerSetTitle', name=ID, title='title'),
    bot('setStickerSetThumb', user_id=USER, name=ID, thumb=FILE),
    bot('setStickerSetThumbnail', user_id=USER, name=ID, thumbnail=FILE, format='static'),
    bot('setCustomEmojiStickerSetThumbnail', name=ID, custom_emoji_id='5'),
    bot('deleteStickerSet', name=ID),
    bot('setStickerPositionInSet', sticker=FILE, position=1),
    bot('deleteStickerFromSet', sticker=FILE),
    bot('setStickerEmojiList', sticker=FILE, emoji_list=['\U0001f600']),
    bot('setStickerKeywords', sticker=FILE, keywords=['word']),
    bot('setStickerMaskPosition', sticker=FILE,
        mask_position={'point': 'eyes', 'x_shift': 1.0, 'y_shift': 1.0, 'scale': 1.0}),
    bot('getFile', file_id=FILE),
]
# only a server without --local limits the size of downloaded files
REMOTE_REQUESTS = [bot('getFile', 'too big', file_id=FILE, is_ok=False), bot('getFile', file_id=FILE)]


class Event:
    """An update of TDLib, which the server handles without a request. make(fake) returns the updates in their order.
    If has_qts is true, the Telegram server gives the update to the next instance again, unless the old one received it
    before the cut; the pushes of all other updates are copied to the next instance by the relay of td-patch 0008.
    bot_api is the type of the update of the Bot API, which the bot gets, or None."""

    is_tagged = is_ok = True
    variant = ''

    def __init__(self, name, chat, bot_api, make, variant='', has_qts=False):
        self.update, self.chat, self.bot_api, self.make, self.has_qts = name, chat, bot_api, make, has_qts
        self.name = name + (' ' + variant if variant else '') + ' in ' + chat


def update(name, chat, bot_api, variant='', /, has_qts=False, before=lambda fake: [], **fields):
    """fields: name -> value or a function, which gets FakeTdlib and returns it."""
    def make(fake):
        return before(fake) + [fake.make(name, **{field: value(fake) if callable(value) else value
                                                  for field, value in fields.items()})]
    return Event(name, chat, bot_api, make, variant, has_qts)


def incoming(**fields):
    """A message, which the bot received."""
    return lambda fake: fake.message(7, is_outgoing=False, **{
        name: value(fake) if callable(value) else value for name, value in fields.items()})


def channel_post(fake):
    return incoming(sender_id=lambda fake: fake.make('messageSenderChat'))(fake)


def edited(fake):
    fields = {'chat_id': fake.chat_id, 'message_id': fake.message(7)['id']}
    return [fake.make('updateMessageContent', new_content=fake.content(), **fields),
            fake.make('updateMessageEdited', edit_date=NOW + 5, **fields)]


def member(user_id):
    """The members before and after the change."""
    def make(fake):
        return fake.make('chatMember', member_id=fake.make('messageSenderUser', user_id=user_id))
    return {'old_chat_member': make, 'new_chat_member': make}


def business_message(fake):
    return fake.make('businessMessage', message=incoming()(fake))


CUSTOM = '{"case":"%s"}' % ID

EVENTS = [
    update('updateNewMessage', 'user', 'message', message=incoming()),
    update('updateNewMessage', 'group', 'message', message=incoming()),
    update('updateNewMessage', 'supergroup', 'message', message=incoming()),
    update('updateNewMessage', 'channel', 'channel_post', message=channel_post),
    update('updateNewMessage', 'group', 'message', 'with a reply', message=incoming(
        reply_to=lambda fake: fake.make('messageReplyToMessage', message_id=fake.message(3)['id'], quote=None,
                                        content=None))),
    update('updateNewMessage', 'group', 'message', 'with a sticker', message=incoming(
        content=lambda fake: fake.make('messageSticker'))),
    update('updateNewMessage', 'supergroup', 'message', 'of an anonymous administrator', message=incoming(
        sender_id=lambda fake: fake.make('messageSenderChat'))),
    update('updateNewMessage', 'supergroup', 'message', 'of a channel',
           before=lambda fake: fake.other_chat('channel')[0],
           message=incoming(sender_id=lambda fake: fake.make('messageSenderChat', chat_id=OTHER_CHAT))),
    Event('updateMessageEdited', 'user', 'edited_message', edited),
    Event('updateMessageEdited', 'channel', 'edited_channel_post', edited),
    update('updateNewInlineQuery', 'user', 'inline_query'),
    update('updateNewChosenInlineResult', 'user', 'chosen_inline_result'),
    update('updateNewCallbackQuery', 'group', 'callback_query'),
    update('updateNewInlineCallbackQuery', 'user', 'callback_query'),
    update('updateNewBusinessCallbackQuery', 'user', 'callback_query', message=business_message),
    update('updateNewShippingQuery', 'user', 'shipping_query'),
    update('updateNewPreCheckoutQuery', 'user', 'pre_checkout_query'),
    update('updateNewCustomEvent', 'user', 'custom_event', event=CUSTOM),
    update('updateNewCustomQuery', 'user', 'custom_query', data=CUSTOM),
    update('updateStopMessageDraft', 'user', 'stopped_message_generation'),
    update('updatePoll', 'user', 'poll'),
    update('updatePollAnswer', 'user', 'poll_answer', has_qts=True),
    update('updateChatMember', 'group', 'my_chat_member', 'of the bot', has_qts=True, **member(BOT_ID)),
    update('updateChatMember', 'supergroup', 'chat_member', has_qts=True, **member(USER)),
    update('updateNewChatJoinRequest', 'supergroup', 'chat_join_request', has_qts=True),
    update('updateChatBoost', 'channel', 'chat_boost', has_qts=True),
    update('updateChatBoost', 'channel', 'removed_chat_boost', 'removed', has_qts=True,
           boost=lambda fake: fake.make('chatBoost', expiration_date=0)),
    update('updateMessageReaction', 'supergroup', 'message_reaction', has_qts=True),
    update('updateMessageReactions', 'supergroup', 'message_reaction_count', has_qts=True),
    update('updateBusinessConnection', 'user', 'business_connection', has_qts=True),
    update('updateNewBusinessMessage', 'user', 'business_message', has_qts=True, message=business_message),
    update('updateBusinessMessageEdited', 'user', 'edited_business_message', has_qts=True, message=business_message),
    update('updateBusinessMessagesDeleted', 'user', 'deleted_business_messages', has_qts=True),
    update('updatePaidMediaPurchased', 'user', 'purchased_paid_media', has_qts=True),
    update('updateManagedBot', 'user', 'managed_bot', has_qts=True),
    update('updateNewGuestQuery', 'group', 'guest_message', has_qts=True, message=incoming(),
           reference_messages=lambda fake: [fake.message(8)]),
    update('updateUserSubscription', 'user', 'subscription', has_qts=True, is_canceled=True),
    update('updateFileGenerationStart', 'user', None, original_path=ID, generation_id=USER),
    update('updateConnectionState', 'user', None, state=lambda fake: fake.make('connectionStateUpdating')),
    update('updateOption', 'user', None, name='unix_time',
           value=lambda fake: fake.make('optionValueInteger', value=NOW)),
]

#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""What the fake TDLib of the order test knows and answers.

Every case has its own chats, users, messages and files, whose identifiers contain the number of the case, so thousands
of cases run at once in one server, and an answer with an object of another case can't be the expected one. Objects are
built for the case number PATTERN and are changed to another case as text. Every object has two versions, 0 and 1, which
differ in every field, which the server can show; an answer of the Bot API with a value of the version 0 after TDLib
sent the updates to the version 1 is a wrong answer."""
import base64
import json
import os.path
import re

from tl_schema import Builder

BOT_ID = 1087968824
NOW = 1700000000  # the date of every message and update; the server gets this time from TDLib
PATTERN = 999999  # the number of the case in the objects, which are built here
FIRST_CASE, LAST_CASE = 200000, 899999  # no constant of the test contains such a number


def object_id(number, case=PATTERN):
    """The identifier of an object of the case: a user, a basic group, a supergroup, a community, a sticker set, ..."""
    return int('7%06d%03d' % (case, number))


def file_id(number, case=PATTERN):
    return int('11%06d%02d' % (case, number))


def api_message_id(number, case=PATTERN):
    """The identifier of a message in the Bot API: private chats and basic groups have a common numbering."""
    return int('1%06d%d' % (case, number))


def message_id(number, case=PATTERN):
    return api_message_id(number, case) << 20


def pending_message_id(number, case=PATTERN):
    """The identifier of an unsent message is between the ones of two server messages."""
    return message_id(number, case) - 1000


def failed_message_id(number, case=PATTERN):
    return message_id(number, case) - 500


def text_id(case=PATTERN):
    """Is in every string of the objects of the case."""
    return 'c%06de' % case


USER, OTHER_USER, BOT_USER = object_id(1), object_id(2), object_id(3)
STRANGER = object_id(4)  # a user, about whom TDLib sends an update only before the answer about the user
GROUP, SUPERGROUP, CHANNEL, COMMUNITY = object_id(100), object_id(200), object_id(300), object_id(400)
STICKER_SET, EMOJI_STICKER_SET, CUSTOM_EMOJI = object_id(500), object_id(501), object_id(600)
SUPERGROUP_CHAT, CHANNEL_CHAT = -10**12 - SUPERGROUP, -10**12 - CHANNEL
CONNECTION = 'connection ' + text_id()
TOPIC = api_message_id(9)  # a forum topic is identified by its first message
MESSAGE_NUMBERS = range(10)
BOT_USERNAME = 'bot_'  # the beginning of the names of the bots, whose users a request mentions

# scope of a case -> (the chat, its type)
SCOPES = {'user': (USER, {'@type': 'chatTypePrivate', 'user_id': USER}),
          'bot': (BOT_USER, {'@type': 'chatTypePrivate', 'user_id': BOT_USER}),
          'stranger': (STRANGER, {'@type': 'chatTypePrivate', 'user_id': STRANGER}),
          'group': (-GROUP, {'@type': 'chatTypeBasicGroup', 'basic_group_id': GROUP}),
          'supergroup': (SUPERGROUP_CHAT, {'@type': 'chatTypeSupergroup', 'supergroup_id': SUPERGROUP,
                                           'is_channel': False}),
          'channel': (CHANNEL_CHAT, {'@type': 'chatTypeSupergroup', 'supergroup_id': CHANNEL, 'is_channel': True})}

_CASE = re.compile(r'(?<![0-9])(?:-?100|-)?7(\d{6})\d{3}(?![0-9])|(?<![0-9])11(\d{6})\d\d(?![0-9])|c(\d{6})e')
_MESSAGE_IDS = [str(message_id(number)) for number in MESSAGE_NUMBERS]
_ALL_MESSAGE_IDS = [(function, number) for function in (message_id, pending_message_id, failed_message_id)
                    for number in MESSAGE_NUMBERS]
_MESSAGE_ID_PATTERNS = [(str(function(number)), function, number) for function, number in _ALL_MESSAGE_IDS]


_MESSAGE_ID_PREFIX = os.path.commonprefix([value for value, _, _ in _MESSAGE_ID_PATTERNS])


def find_case(text):
    """The number of the case, whose object the text contains, or None."""
    match = _CASE.search(text)
    return int(match.group(1) or match.group(2) or match.group(3)) if match else None


def to_case(text, case):
    """The text about PATTERN as a text about the case."""
    if _MESSAGE_ID_PREFIX in text:
        for value, function, number in _MESSAGE_ID_PATTERNS:
            if value in text:
                text = text.replace(value, str(function(number, case)))
    return text.replace(str(PATTERN), str(case))


def from_case(text, case):
    for value, function, number in _MESSAGE_ID_PATTERNS:
        text = text.replace(str(function(number, case)), value)
    return text.replace(str(case), str(PATTERN))


# abstract type of td_api.tl -> the constructor, if the first one isn't the one, which the server shows with most fields
CHOICES = {
    'UserType': 'userTypeRegular', 'MessageSender': 'messageSenderUser', 'MessageContent': 'messageText',
    'ChatMemberStatus': 'chatMemberStatusAdministrator', 'StickerFormat': 'stickerFormatWebp',
    'ChatAvailableReactions': 'chatAvailableReactionsSome', 'PollType': 'pollTypeRegular',
    'MessageOrigin': 'messageOriginUser', 'StarTransactionType': 'starTransactionTypeGiftPurchase',
    'SentGift': 'sentGiftRegular', 'CallbackQueryPayload': 'callbackQueryPayloadData',
}
# the constructors with the fields, which TDLib can leave out
FILLED = {'user', 'chat', 'userFullInfo', 'basicGroupFullInfo', 'supergroup', 'supergroupFullInfo', 'community',
          'chatPhoto', 'businessInfo', 'businessStartPage', 'gift', 'sticker'}
# booleans, which are different in the versions of an object; all others are false
CHANGED_FLAGS = {'chatPermissions', 'acceptedGiftTypes', 'chatAdministratorRights', 'communityPermissions'}
CHANGED_FLAG_FIELDS = {'has_protected_content', 'has_private_forwards', 'is_premium', 'has_hidden_members',
                       'has_restricted_voice_and_video_note_messages', 'join_to_send_messages', 'join_by_request',
                       'has_aggressive_anti_spam_enabled', 'is_all_history_available', 'has_paid_media_allowed',
                       'can_set_sticker_set', 'can_send_gift'}
IDS = {'chat_id': None, 'supergroup_id': None, 'basic_group_id': GROUP, 'community_id': COMMUNITY,
       'sticker_set_id': STICKER_SET, 'custom_emoji_sticker_set_id': EMOJI_STICKER_SET, 'set_id': STICKER_SET,
       'custom_emoji_id': CUSTOM_EMOJI}
IDS_OF_OBJECTS = {'user': USER, 'message': message_id(1), 'basicGroup': GROUP, 'community': COMMUNITY,
                  'file': file_id(1), 'sticker': object_id(502), 'stickerSet': STICKER_SET, 'chat': None,
                  'poll': object_id(700)}
QUERY = object_id(800)  # the server skips a query with the identifier of another one


class FakeTdlib:
    """Builds the objects of a case in a chat of the type scope."""

    def __init__(self, schema):
        self.schema = schema
        self.variant = ''
        self.message_changes_by_number = {}
        self.objects = {}
        self.builder = Builder(schema, self.get_value, CHOICES, FILLED)

    def set(self, scope, version, variant=None):
        """Chooses the chat, the version of the objects and the variant of the behavior of TDLib in the case."""
        self.scope, self.version = scope, version
        self.chat_id, self.chat_type = SCOPES[scope]
        if variant is not None:
            self.variant = variant
        return self

    def make(self, name, /, **fields):
        """An object with the default values except fields; objects are never changed after they were built."""
        if fields:
            return self.builder.make(name, **fields)
        return self.remember(name, lambda: self.builder.make(name))

    def remember(self, name, make):
        """Objects without values of a request are built only once for a chat and a version."""
        key = (name, self.scope, self.version)
        if key not in self.objects:
            self.objects[key] = make()
        return self.objects[key]

    def get_value(self, constructor, field, field_type):
        # the fields of a message, except the ones, about which TDLib sends updates, never change
        version = 0 if constructor == 'message' else self.version
        if field_type == 'Bool':
            if constructor == 'user' and field == 'have_access':
                return True
            if constructor == 'supergroup' and field == 'is_forum':
                return self.scope == 'supergroup'
            if constructor == 'supergroup' and field == 'is_channel':
                return self.scope == 'channel'
            if constructor == 'basicGroup' and field == 'is_active' or field in ('is_member', 'can_be_edited'):
                return True
            return bool(version) and (constructor in CHANGED_FLAGS or field in CHANGED_FLAG_FIELDS)
        if field_type == 'double':
            return 0.5 + version
        if field_type == 'bytes':
            return base64.b64encode(b'data').decode()
        if field_type == 'string':
            if field == 'language_code':
                return 'en'
            return '%s %d %s' % (field, version, text_id())
        if field_type in ('int32', 'int53', 'int64'):
            if field == 'id' and constructor in IDS_OF_OBJECTS:
                return IDS_OF_OBJECTS[constructor] or self.chat_id
            if field == 'forum_topic_id':
                return TOPIC
            if field_type != 'int32':  # the identifiers of all other objects are longer
                if field == 'id' and constructor.startswith('updateNew'):
                    return QUERY
                if field in ('supergroup_id', 'id') and constructor in ('supergroup', 'updateSupergroupFullInfo'):
                    return CHANNEL if self.scope == 'channel' else SUPERGROUP
                if field in IDS:
                    return IDS[field] or self.chat_id
                if field.endswith(('user_id', 'user_ids')):
                    return USER
                if field.endswith('chat_id'):
                    return self.chat_id
                if field.endswith(('message_id', 'message_ids')):
                    return message_id(1)
                if 'custom_emoji' in field:
                    return CUSTOM_EMOJI
            if 'expiration_date' in field:
                return NOW + 3600 + version
            if constructor in ('supergroup', 'community') and field == 'date':
                return NOW - 3600  # the bot joined the chat before all messages
            if 'date' in field:
                return NOW + version
            if field == 'media_album_id' or field.startswith(('direct_messages', 'linked_', 'guard_', 'upgraded_')):
                return 0
            return 10 + version
        return None

    # updates about the objects of the case
    def user(self, user_id=USER):
        if user_id == BOT_USER:
            return self.make('user', id=BOT_USER, type=self.make('userTypeBot'))
        return self.make('user', id=user_id)

    def chat(self):
        return self.make('chat', type=self.chat_type)

    def introduction(self):
        """The updates, which TDLib sends before the first answer or update about the objects."""
        return self.remember('introduction', self.make_introduction)

    def make_introduction(self):
        updates = [self.make('updateUser', user=self.user(user_id)) for user_id in (USER, OTHER_USER)]
        updates.append(self.make('updateCommunity'))
        if self.scope in ('bot', 'stranger'):
            updates.append(self.make('updateUser', user=self.user(self.chat_id)))
        elif self.scope == 'group':
            updates.append(self.make('updateBasicGroup'))
        elif self.scope in ('supergroup', 'channel'):
            updates.append(self.make('updateSupergroup'))
        updates.append(self.make('updateNewChat', chat=self.chat()))
        return updates

    def full_info(self):
        """The update, which TDLib sends before the answer with the full information about the chat."""
        return self.remember('full info', self.make_full_info)

    def make_full_info(self):
        if self.scope in ('supergroup', 'channel'):
            return [self.make('updateSupergroupFullInfo')]
        if self.scope == 'group':
            return [self.make('updateBasicGroupFullInfo')]
        return [self.make('updateUserFullInfo', user_id=self.chat_id)]

    CHAT_CHANGES = ('updateChatTitle', 'updateChatPhoto', 'updateChatPermissions', 'updateChatMessageAutoDeleteTime',
                    'updateChatEmojiStatus', 'updateChatAvailableReactions', 'updateChatAccentColors',
                    'updateChatHasProtectedContent')

    def changes(self, known=()):
        """The updates, which change every object of the case to the version, and the messages, which the server got;
        known is what the server knows, see remember_messages."""
        updates = list(self.remember('changes', self.make_changes))
        for number in sorted(item[1] for item in known if item[0] == 'message'):
            message = self.message(number, content=self.poll_content(False) if number == 2 else self.content())
            updates += self.message_changes(message)
            updates.append(self.make('updateMessageSuggestedPostInfo', chat_id=self.chat_id, message_id=message['id'],
                                     suggested_post_info=self.make('suggestedPostInfo')))
        return updates

    def make_changes(self):
        updates = self.introduction()[:-1]
        chat = self.chat()
        for name in self.CHAT_CHANGES:
            fields = {field: chat[field] for field, _ in self.schema.constructors[name].fields if field in chat}
            updates.append(self.make(name, **fields))
        return updates + self.full_info()

    # What the server knows about the messages of the chat, is a set of ('message', number), if it has the message, and
    # (the name of a field, number, the value as text), if TDLib sent an update about a change of the field
    def get_shown_messages(self, answer):
        """The messages of the chat in an answer, which the server keeps in its cache."""
        return {('message', _MESSAGE_IDS.index(str(message['id']))) for message in answer.get('messages', [answer])
                if message['@type'] == 'message' and message['chat_id'] == self.chat_id and
                'sending_state' not in message}

    def remember_messages(self, known, updates):
        """Adds the changes of messages to what the server knows."""
        for update in updates:
            field, name = {'updateMessageContent': ('new_content', 'content'),
                           'updateMessageEdited': ('edit_date', 'edit_date'),
                           'updateMessageSuggestedPostInfo': ('suggested_post_info', 'suggested_post_info'),
                           }.get(update['@type'], (None, None))
            if field is not None:
                key = (name, _MESSAGE_IDS.index(str(update['message_id'])))
                known = {item for item in known if item[:2] != key} | {(*key, json.dumps(update[field]))}
        return known

    def use_messages(self, known):
        """The next answers have the messages as they were changed."""
        self.message_changes_by_number = {}
        for item in known:
            if item[0] in ('content', 'edit_date', 'suggested_post_info'):
                self.message_changes_by_number.setdefault(item[1], {})[item[0]] = json.loads(item[2])

    def get_failure(self, update):
        """The update, which TDLib sends instead of the one about a success."""
        error = {'@type': 'error', 'code': 400, 'message': 'Test error'}
        if update['@type'] == 'updateMessageSendSucceeded':
            message = dict(update['message'], id=update['message']['id'] - 500,
                           sending_state=self.make('messageSendingStateFailed', error=error))
            return self.make('updateMessageSendFailed', message=message, old_message_id=update['old_message_id'],
                             error=error)
        if update['@type'] == 'updateStoryPostSucceeded':
            story = dict(update['story'], id=update['old_story_id'])
            return self.make('updateStoryPostFailed', story=story, error=error)
        if update['@type'] == 'updateFile':
            return self.make('updateFile', file=dict(self.file(False), local=self.make('localFile', path='')))
        return update

    # messages
    def content(self):
        return self.make('messageText', text=self.make('formattedText', text='text %d %s' % (self.version, text_id()),
                                                       entities=[]))

    def poll_content(self, is_closed):
        return self.make('messagePoll', poll=self.make('poll', is_closed=is_closed))

    def message(self, number=1, **fields):
        """A message of the bot; its sender is a user of the case, so that the message shows an object of the case."""
        fields = {'id': message_id(number), 'is_outgoing': True, 'content': self.content(), 'edit_date': 0, **fields}
        return self.make('message', **fields)

    def message_changes(self, message):
        """The updates, which change the content of a message."""
        fields = {'chat_id': message['chat_id'], 'message_id': message['id']}
        return [self.make('updateMessageContent', new_content=message['content'], **fields),
                self.make('updateMessageEdited', edit_date=NOW + 5, **fields)]

    def answer(self, name, request, handler):
        """What TDLib does for a request: (updates before the answer, the answer, later events), where later events are
        [(updates, the last update)]."""
        method = getattr(self, 'answer_' + name, None)
        if method is not None:
            result = method(request, handler)
            return result if isinstance(result, tuple) else ([], result, [])
        if name.startswith(('editMessage', 'setGameScore')) and self.schema.constructors[name].result == 'Message':
            message = self.message(content=self.content(), edit_date=NOW + 5)
            return self.message_changes(message), message, []
        return [], self.make(self.schema.constructors[name].result), []

    def other_chat(self, scope):
        """The answer with another chat than the one of the case, and the updates about it."""
        own_scope, version = self.scope, self.version
        updates = self.set(scope, version).introduction()
        self.set(own_scope, version)
        return updates, updates[-1]['chat'], []

    def answer_getChat(self, request, handler):
        for scope, (chat_id, _) in SCOPES.items():
            if chat_id == request['chat_id'] != self.chat_id:
                return self.other_chat(scope)
        return self.chat()

    def answer_searchPublicChat(self, request, handler):
        return self.other_chat('bot') if request['username'].startswith(BOT_USERNAME) else self.chat()

    def answer_getUser(self, request, handler):
        user = self.user(request['user_id'])
        return ([self.make('updateUser', user=user)] if user['id'] == STRANGER else []), user, []

    def message_of(self, chat_id, message_id):
        number = MESSAGE_NUMBERS[_MESSAGE_IDS.index(str(message_id))]
        fields = {'content': self.poll_content(False)} if number == 2 else {}
        if number == 7:  # the only message, which the bot received
            fields = {'is_outgoing': False, 'edit_date': NOW + 5}
            if self.scope == 'channel':
                fields['sender_id'] = self.make('messageSenderChat')
        return self.message(number, chat_id=chat_id, **{**fields, **self.message_changes_by_number.get(number, {})})

    def answer_getMessage(self, request, handler):
        return self.message_of(request['chat_id'], request['message_id'])

    answer_getCallbackQueryMessage = answer_getMessage

    def answer_getRepliedMessage(self, request, handler):
        return self.message(3)

    def answer_getChatPinnedMessage(self, request, handler):
        return self.message(4)

    def answer_getMessages(self, request, handler):
        return self.make('messages', messages=[self.message_of(request['chat_id'], message)
                                               for message in request['message_ids']])

    def send(self, count):
        """The answer to a request to send messages, and the updates about their sending."""
        pending, later = [], []
        for number in range(count):
            message = self.message(number + 5)
            # an unsent message has an identifier between two server messages
            pending.append(dict(message, id=pending_message_id(number + 5),
                                sending_state=self.make('messageSendingStatePending')))
            fields = {'message': message, 'old_message_id': pending[-1]['id']}
            later.append(([], self.make('updateMessageSendSucceeded', **fields)))
        if self.variant == 'not sent':
            later = [(updates, self.get_failure(last)) for updates, last in later]
        if self.variant == 'deleted at once':
            later = [([], self.make('updateDeleteMessages', message_ids=[message['id'] for message in pending]))]
        return pending, later

    def answer_sendMessage(self, request, handler):
        pending, later = self.send(1)
        return [], pending[0], later

    answer_sendEphemeralMessage = answer_sendMessage

    def answer_sendMessageAlbum(self, request, handler):
        pending, later = self.send(len(request.get('input_message_contents', request.get('message_ids'))))
        return [], self.make('messages', messages=pending), later

    answer_forwardMessages = answer_sendMessageAlbum

    def answer_stopPoll(self, request, handler):
        fields = {'chat_id': request['chat_id'], 'message_id': request['message_id']}
        updates = [self.make('updateMessageContent', new_content=self.poll_content(True), **fields)]
        if self.variant == 'deleted':
            updates.append(self.make('updateDeleteMessages', message_ids=[request['message_id']]))
        return updates, self.make('ok'), []

    def answer_stopBusinessPoll(self, request, handler):
        return self.make('businessMessage', message=self.message(content=self.poll_content(True)))

    def answer_getForumTopic(self, request, handler):
        return self.make('forumTopic', info=self.make('forumTopicInfo', forum_topic_id=request['forum_topic_id']))

    def answer_postStory(self, request, handler):
        story = self.make('story', id=11)
        if 'Repost' in handler:
            return story
        end = self.make('updateStoryPostSucceeded', story=story, old_story_id=12)
        if 'not posted' in self.variant:
            end = self.get_failure(end)
        return [], dict(story, id=12), [([], end)]

    def answer_sendCustomRequest(self, request, handler):
        return self.make('customRequestResult', result='{"case":"%s"}' % text_id())

    def answer_getStickerSetName(self, request, handler):
        return self.make('text', text='set %d %s' % (int(request['set_id']) % 1000, text_id()))

    def file(self, is_downloaded):
        return self.make('file', id=file_id(1), local=self.make(
            'localFile', path='/nonexistent/%s' % text_id(), is_downloading_completed=is_downloaded,
            is_downloading_active=not is_downloaded))

    def answer_getRemoteFile(self, request, handler):
        return self.file(False)

    def answer_downloadFile(self, request, handler):
        file = self.file(True)
        if self.variant == 'too big':
            file = dict(self.file(False), local=dict(self.file(False)['local'], downloaded_size=30 << 20))
        return [], self.file(False), [([], self.make('updateFile', file=file))]

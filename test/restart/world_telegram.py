#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""The fake Telegram server of test/restart/world.py for one bot: which chats, messages and updates exist, what a query
is answered, and to which session an update is sent. The MTProto part is restart-test-world-dc (world_dc.cpp).

The rules of the server come from production logs (VERIFICATION.md; the numbers are at each rule below), not from the
code, which is tested:

- Keys. An update belongs to one living key of the main sessions, chosen at random, and goes to the session of the key
  with the last query outside of invokeWithoutUpdates. A key lives, until it expires or an auth.dropTempAuthKeys, whose
  list doesn't have it, is handled; so the server goes on assigning updates to a key, which its session replaced, until
  then. Not known, so chosen in favour of TDLib: auth.dropTempAuthKeys never drops the key, with which it came, nor a
  key, which was used only for files.
- An update without an acknowledgement is sent again on the next connection of its session with its msg_id, also 15-50
  minutes later.
- updates.getDifference goes over an update, which is assigned to a living key, without returning it (`omit` is the
  share), and the same with a message of the bot, whose request isn't answered yet, or was answered with an error: it
  is assigned to the request. An answer never has an update up to the PTS, from which an earlier getDifference or
  repair of any instance started. Every message of the bot comes with its updateMessageID (17 415 of 18 836 answers to
  repairs).
- A repair (getDifference with pts_limit) returns the first update after the requested PTS with its own PTS in the
  state, also one, which is assigned to a living key, so its answer is often the first copy or the only one; seldom it
  leaves out such an update and returns the next one (48 of 18 836 answers).
- A send takes its time. After `timeout` seconds its query is answered with 500 POSTPONED_TIMEOUT (20 seconds in
  production, 1151 cases), but the work goes on, unless it was lost. A query with the same random_id waits for the end
  of the work and is answered with 500 RANDOM_ID_DUPLICATE, when the message is created meanwhile (264 of 268 cases).
  Otherwise a repeated query is answered with the message, which exists already, with pts_count 0 and the current PTS
  (a conclusion by elimination, VERIFICATION.md, "The answers to repeated sends"). Until then the bot learns about the
  message only by the gap in the PTS.
- FLOOD_WAIT (2144 lines in 4 hours), refused requests, slow answers.
- The seq of an update without a PTS is seldom set, and it jumps by 101 (10 times in 12 hours), so that the container
  waits behind the jump, until a getDifference goes over it.
- Supergroups and channels have their own PTS; updates.getChannelDifference returns everything after the PTS, and
  updates.channelDifferenceTooLong, if it is more than the limit.

A query, which the server doesn't know, is a violation: it must be added here, not answered with an error."""
import asyncio
import bisect
import collections
import time
import zlib

USER = 6000000000
GROUP = 8000000  # a basic group
SUPERGROUP = 1100000000
CHANNEL = 1200000000  # a broadcast channel
NOT_FOUND = 900000  # chats of every kind, whose identifiers are above the first one by this number, don't exist
FIRST_IDS = {'user': USER, 'group': GROUP, 'supergroup': SUPERGROUP, 'channel': CHANNEL}
CREATOR = 6777000000  # of every group
CHANNEL_SHIFT = 1000000000000  # of the identifiers of the Bot API
FILE_QUERIES = ('upload.saveFilePart', 'upload.saveBigFilePart', 'upload.getFile')
OLD_COUNT = 2100  # TDLib remembers the msg_ids of the last 1000-2000 updates of a session


def error(code, text):
    return {'_': 'rpc_error', 'code': code, 'text': text}


class Peer(collections.namedtuple('Peer', ['kind', 'id'])):
    """kind: user, group, supergroup or channel."""
    __slots__ = ()

    @property
    def chat_id(self):
        return self.id if self.kind == 'user' else -self.id if self.kind == 'group' else -CHANNEL_SHIFT - self.id

    @property
    def is_found(self):
        return self.id < FIRST_IDS[self.kind] + NOT_FOUND or self.id == CREATOR

    @property
    def tl(self):
        if self.kind == 'user':
            return {'_': 'peerUser', 'user_id': self.id}
        if self.kind == 'group':
            return {'_': 'peerChat', 'chat_id': self.id}
        return {'_': 'peerChannel', 'channel_id': self.id}


def channel_peer(channel_id):
    return Peer('channel' if channel_id >= CHANNEL else 'supergroup', channel_id)


class Update:
    """What happened at Telegram once and what the bot must learn about it."""
    __slots__ = ('number', 'kind', 'identity', 'text', 'box', 'pts', 'count', 'tl', 'message', 'peer', 'user', 'send',
                 'key', 'time', 'sent', 'sent_time', 'is_old', 'is_never_sent', 'omitted', 'returned', 'repaired',
                 'seq', 'seq_passed', 'delivered', 'is_acked')

    def __init__(self, number, kind, identity, peer, user=None, text=None):
        self.number = number
        self.kind = kind
        self.identity = identity  # at the Bot API; None: the bot isn't told
        self.text = text
        self.peer = peer
        self.user = user
        self.box = self.pts = self.tl = self.message = self.send = self.key = None
        self.count = 0
        self.time = time.time()
        self.sent = False  # to a session
        self.sent_time = None
        self.is_old = self.is_never_sent = False
        # the first time, when a difference went over it without returning it, returned it, a repair returned it
        self.omitted = self.returned = self.repaired = None
        self.seq = 0
        self.seq_passed = None  # 'normal' or 'handover': the seq of a state of getDifference went over it
        self.delivered = []  # times
        self.is_acked = None


class Box:
    """Messages with one PTS: all private chats and basic groups, or one supergroup or channel."""

    def __init__(self, pts, next_message_id):
        self.pts = pts
        self.next_message_id = next_message_id
        self.log = []  # updates in the order of their PTS
        self.log_pts = []
        self.messages = {}
        self.new_messages = {}  # message identifier -> the update, which created it
        self.requested_pts = 0
        self.first = None  # the update, from which TDLib takes the PTS of a channel

    def add(self, update, count):
        self.pts += count
        update.box, update.pts, update.count = self, self.pts, count
        self.log.append(update)
        self.log_pts.append(self.pts)
        return update

    def after(self, pts):
        return bisect.bisect_right(self.log_pts, pts)


class Key:
    """A temporary key of the bot."""

    def __init__(self, key_id, lifetime):
        self.id = key_id
        self.expires = time.time() + lifetime
        self.is_living = True
        self.is_main = False  # not only for files
        self.has_updates = False  # a session with the key made a query outside of invokeWithoutUpdates
        self.replaced = None  # when its session got another key
        self.replacement = None
        self.requests = 0  # auth.dropTempAuthKeys, which TDLib made after that, but which kept the key
        self.end = None  # why it doesn't live anymore
        self.lost = []  # the times, when Telegram closed the connection of the session

    def can_lose_connection(self, max_count):
        """A session can lose its connection as often as it happens. The limit is for a server up to v10.3.8, which gives
        a continued session up after 3 closed connections in a minute, with the updates, which Telegram keeps for it or
        sends to it later: such a server needs losses=2 (VERIFICATION.md, "Closed connections of a continued session")."""
        self.lost = [t for t in self.lost if t > time.time() - 60]
        return len(self.lost) < max_count


class Send:
    """The messages, which one request of the bot sends: several ones for an album."""

    def __init__(self, method, random_ids, peer, items, origins):
        self.method = method
        self.random_ids = random_ids
        self.peer = peer
        self.items = items  # [(text, media)]
        self.origins = origins  # messageFwdHeader of each message of a forward, or None
        self.start = time.time()
        self.updates = None  # the created messages
        self.task = None
        self.queries = 0
        self.errors = []
        self.refusal = None  # the error, with which Telegram refused it for good
        self.answer_time = None  # the first answer with the messages
        self.end = None  # when the last query was answered with the messages, refused or given up
        self.retry_time = 0  # how long TDLib waited before its repeats in all, and the next pause (NetQueryDelayer)
        self.next_retry = 1
        self.is_given_up = False  # TDLib fails such a query of a bot with the error 429
        self.is_claimed = False  # a request got the messages as its answer
        self.is_only_timeout = False  # the message was given to a difference, and the query isn't answered anymore

    def on_error(self, code, text):
        self.errors.append((time.time(), text))
        if code == 420:
            wait, self.next_retry = int(text.rsplit('_', 1)[1]), 1
        else:
            wait, self.next_retry = self.next_retry, self.next_retry * 2
        self.retry_time += wait
        self.is_given_up = self.retry_time > 8
        if self.is_given_up:
            self.end = time.time()
        return error(code, text)


class Telegram:
    def __init__(self, bot_id, scheme, write, options, random, violation, trace):
        self.bot_id = bot_id
        self.scheme = scheme
        self.write = write  # a command to restart-test-world-dc
        self.o = options
        self.random = random
        self.violation = violation
        self.trace = trace
        self.stats = collections.Counter()
        self.common = Box(100, 1000)
        self.channels = {}
        self.qts = 50
        self.qts_log = []
        self.seq = 1
        self.containers = []  # updates in containers with a seq
        self.updates = {}  # by the number
        self.by_identity = {}
        self.update_count = 0
        self.titles = {}  # chat -> [(time, title)]
        self.keys = {}
        self.sessions = {}  # session -> its current key
        self.sends = {}  # by the random_id
        self.sends_by_text = collections.defaultdict(list)  # (chat_id, text of the first message)
        self.files = collections.defaultdict(dict)
        self.uploads = {}  # text of a message -> CRC of the file, which the bot uploaded
        self.media = {}
        self.repeated_edits = set()  # (chat, message identifier)
        self.edited_twice = {}  # (chat, message identifier) -> the text before the second edit in one second
        self.is_ready = False  # TDLib received its first state; vanilla TDLib drops the updates, which come before
        self.is_calm = False  # no faults anymore
        self.happened = set()  # the names of the faults
        self.force_time = None
        self.is_handover = False
        self.active_queries = {}
        self.query_count = 0
        self.users = [USER + i for i in range(options['known'])]
        self.next_user = USER + options['known']
        self.next_ids = {'group': GROUP + options['chats'], 'supergroup': SUPERGROUP + options['chats'],
                         'channel': CHANNEL + options['chats']}
        self.old_waiting = 0

    # ---------------------------------------------------------------- chats
    def chance(self, name):
        """Whether the fault happens now; each one happens at least once in the second half of a run."""
        if self.is_calm or not self.o[name]:
            return False
        is_overdue = name not in self.happened and self.force_time is not None and time.time() > self.force_time
        if is_overdue or self.random.random() < self.o[name]:
            self.happened.add(name)
            return True
        return False

    def new_peer(self, kind):
        if kind == 'user':
            self.next_user += 1
            self.users.append(self.next_user)
            return Peer('user', self.next_user)
        self.next_ids[kind] += 1
        return Peer(kind, self.next_ids[kind])

    def known_peer(self, kind, random):
        if kind == 'user':
            # most messages are of the users, who wrote recently
            return Peer('user', random.choice(self.users[-100:] if random.random() < 0.7 else self.users))
        return Peer(kind, FIRST_IDS[kind] + random.randrange(self.o['chats']))

    @staticmethod
    def missing_peer(kind, random):
        return Peer(kind, FIRST_IDS[kind] + NOT_FOUND + random.randrange(90000))

    def channel_box(self, channel_id):
        if channel_id not in self.channels:
            self.channels[channel_id] = Box(10, 10)
        return self.channels[channel_id]

    def box_of(self, peer):
        return self.common if peer.kind in ('user', 'group') else self.channel_box(peer.id)

    @staticmethod
    def user_name(user_id):
        return 'User %d' % user_id

    def title(self, peer):
        return self.titles[peer][-1][1] if peer in self.titles else 'Chat %d' % peer.id

    def titles_since(self, peer, since):
        """The titles, which the chat had at any time since then."""
        history = [(0, 'Chat %d' % peer.id)] + self.titles.get(peer, [])
        return {title for i, (_, title) in enumerate(history) if i + 1 == len(history) or history[i + 1][0] >= since}

    @staticmethod
    def members_count(peer):
        return 3 + peer.id % 50

    def user_tl(self, user_id):
        if user_id == self.bot_id:
            return {'_': 'user', 'self': True, 'bot': True, 'bot_info_version': 1, 'id': user_id, 'access_hash': 1,
                    'first_name': 'Bot', 'username': 'world_test_bot'}
        if not Peer('user', user_id).is_found:
            return {'_': 'userEmpty', 'id': user_id}
        return {'_': 'user', 'id': user_id, 'access_hash': user_id * 7 + 1, 'first_name': self.user_name(user_id)}

    def chat_tl(self, peer):
        if not peer.is_found:
            return {'_': 'chatEmpty', 'id': peer.id}
        common = {'id': peer.id, 'title': self.title(peer), 'photo': {'_': 'chatPhotoEmpty'}, 'date': 1700000000,
                  'participants_count': self.members_count(peer)}
        if peer.kind == 'group':
            return dict(common, _='chat', version=1, default_banned_rights={'_': 'chatBannedRights',
                                                                             'until_date': 2147483647})
        rights = {'_': 'chatAdminRights', 'other': True, 'change_info': True, 'post_messages': True,
                  'edit_messages': True, 'delete_messages': True}
        result = dict(common, _='channel', access_hash=peer.id * 7 + 1)
        if peer.kind == 'channel':
            return dict(result, broadcast=True, admin_rights=rights)
        return dict(result, megagroup=True, default_banned_rights={'_': 'chatBannedRights', 'until_date': 2147483647})

    def users_and_chats(self, updates, more_users=()):
        users, chats = {self.bot_id} | set(more_users), set()
        for update in updates:
            if update.user is not None:
                users.add(update.user)
            if update.message is not None:
                users.update(self.origin_users(update.message))
            if update.peer.kind == 'user':
                users.add(update.peer.id)
            else:
                chats.add(update.peer)
        return {'users': [self.user_tl(user) for user in users], 'chats': [self.chat_tl(chat) for chat in chats]}

    @staticmethod
    def origin_users(message):
        origin = message.get('fwd_from')
        return [origin['from_id']['user_id']] if origin is not None else []

    def message_tl(self, message_id, peer, text, user=None, media=None, grouped_id=None):
        message = {'_': 'message', 'id': message_id, 'peer_id': peer.tl, 'date': int(time.time()), 'message': text,
                   'media': media, 'grouped_id': grouped_id}
        if peer.kind == 'channel':
            message.update(post=True, views=1, forwards=0)
        elif user is not None and not (peer.kind == 'user' and user != self.bot_id):
            message['from_id'] = {'_': 'peerUser', 'user_id': user}
        if user == self.bot_id:
            message['out'] = True
        return message

    # ---------------------------------------------------------------- updates
    def new_update(self, kind, identity, peer, user=None, text=None):
        self.update_count += 1
        update = Update(self.update_count, kind, identity, peer, user, text)
        self.updates[update.number] = update
        if identity is not None:
            self.by_identity[identity] = update
        self.stats['created: ' + kind] += 1
        return update

    def new_message(self, peer, user, text, media=None, grouped_id=None, skipped_ids=0):
        """A new message of the user or of the bot; it isn't pushed here."""
        box = self.box_of(peer)
        box.next_message_id += 1 + skipped_ids
        message_id = box.next_message_id - 1
        is_own = user == self.bot_id
        field = 'channel_post' if peer.kind == 'channel' else 'message'
        update = self.new_update('own message' if is_own else field,
                                 None if is_own else (field, peer.chat_id, message_id), peer, user, text)
        update.message = self.message_tl(message_id, peer, text, user, media, grouped_id)
        box.messages[message_id] = update.message
        box.new_messages[message_id] = update
        box.add(update, 1)
        self.set_message_tl(update)
        return update

    def set_message_tl(self, update, is_edit=False):
        name = 'updateEdit' if is_edit else 'updateNew'
        name += 'Message' if update.box is self.common else 'ChannelMessage'
        update.tl = {'_': name, 'message': update.message, 'pts': update.pts, 'pts_count': update.count}

    def new_edit(self, peer, message, text):
        """An edit of a message; the identity has the date of the edit."""
        box = self.box_of(peer)
        former = (message.get('edit_date'), message['message'])
        message['message'] = text
        message['edit_date'] = max(int(time.time()), message['date'] + 1)
        if former[0] == message['edit_date']:
            self.edited_twice[(peer, message['id'])] = former[1]
        is_own = message.get('out', False) or peer.kind == 'channel' and text.startswith('e')
        field = 'edited_channel_post' if peer.kind == 'channel' else 'edited_message'
        update = self.new_update('own edit' if is_own else field, None if is_own else
                                 (field, peer.chat_id, message['id'], message['edit_date']), peer,
                                 message['from_id']['user_id'] if 'from_id' in message else peer.id if
                                 peer.kind == 'user' else None, text)
        update.message = dict(message)
        box.add(update, 1)
        self.set_message_tl(update, True)
        return update

    def new_deletion(self, peer, message_ids):
        box = self.box_of(peer)
        update = self.new_update('deletion', None, peer)
        for message_id in message_ids:
            box.messages.pop(message_id, None)
        box.add(update, len(message_ids))
        update.tl = {'_': 'updateDeleteMessages', 'messages': message_ids} if box is self.common else \
            {'_': 'updateDeleteChannelMessages', 'channel_id': peer.id, 'messages': message_ids}
        update.tl.update(pts=box.pts, pts_count=len(message_ids))
        return update

    def receivers(self):
        return [key for key in self.keys.values() if key.is_living and key.is_main and key.has_updates]

    def push(self, update, delay=0.0, command='p'):
        """Assigns the update to a key and sends it to the session of the key, now or later."""
        receivers = self.receivers()
        if not receivers:
            return self.violation('no session', 'the bot has no key, to which an update can be sent')
        update.key = self.random.choice(sorted(receivers, key=lambda key: key.id))
        if update.key.replaced is not None:
            self.stats['updates assigned to a replaced key'] += 1
        if delay > 0:
            self.stats['late pushes'] += 1
            asyncio.get_event_loop().call_later(delay, self.send_push, update, command)
        else:
            self.send_push(update, command)

    def send_push(self, update, command='p'):
        if not update.key.is_living:
            self.trace('update %s is not sent: its key %d %s' % (update.identity, update.key.id, update.key.end))
            return
        if update.kind == 'callback_query' and command == 'p' and self.chance('seq'):
            # updates with a seq are sent at once, in the order of the seq
            is_jump = self.stats['jumps of the seq'] == 0 or self.random.random() < 0.3
            self.seq += 101 if is_jump else 1
            self.stats['jumps of the seq' if is_jump else 'containers with a seq'] += 1
            update.seq = self.seq
            self.containers.append(update)
        body = dict(self.users_and_chats([update]), _='updates', updates=[update.tl], date=int(time.time()),
                    seq=update.seq)
        update.sent, update.sent_time = True, time.time()
        self.stats['pushes'] += 1
        self.trace('push %d %s PTS %s to key %d%s' % (update.number, update.identity or update.kind, update.pts,
                                                       update.key.id, ' ' + command if command != 'p' else ''))
        self.write('%s %d %d %s' % (command, update.number, update.key.id, self.scheme.encode(body).hex()))

    def on_pushed(self, number, session_id):
        if session_id == 0:
            # the key has no session now, or, after the server forgot it, one, which made only queries with
            # invokeWithoutUpdates, as those of the old instance of a handover: the server keeps the update, until there
            # is one (not known)
            asyncio.get_event_loop().call_later(0.5, self.send_push, self.updates[number])

    def random_delay(self):
        value = 1 if self.is_calm else self.random.random()
        return 0 if value > 0.25 else self.random.uniform(0.05, 0.6) if value > 0.05 else self.random.uniform(0.6, 4)

    def is_known_channel(self, box):
        """TDLib takes the PTS of a channel, which it doesn't know, from its first update, so nothing else happens
        there, until the bot got it: a later update, which came first, would pass it (vanilla TDLib)."""
        if box.first is None:
            return True
        return box.first.identity is None and (box.first.send is None or box.first.send.is_claimed) or \
            bool(box.first.delivered)

    def create_event(self):
        """Something happens at Telegram without the bot."""
        value = self.random.random()
        is_new = self.random.random() < self.o['new_chats']
        if value < 0.12:
            return self.create_callback_query()
        if value < 0.16:
            return self.create_edit()
        if value < 0.20:
            return self.create_deletion()
        if value < 0.22:
            return self.create_bot_status()
        if value < 0.24:
            return self.rename_chat()
        kind = 'user' if value < 0.68 else 'group' if value < 0.78 else 'supergroup' if value < 0.92 else 'channel'
        peer = self.new_peer(kind) if is_new else self.known_peer(kind, self.random)
        box = self.box_of(peer)
        if box is not self.common and not self.is_known_channel(box):
            return None
        user = None if kind == 'channel' else peer.id if kind == 'user' else \
            (self.new_peer('user') if is_new else self.known_peer('user', self.random)).id
        update = self.new_message(peer, user, 'in %d' % (self.update_count + 1),
                                  skipped_ids=self.random.randrange(1, 4) if self.random.random() < 0.05 else 0)
        if box is not self.common and box.first is None:
            box.first = update
            return self.push(update)
        return self.push(update, self.random_delay())

    def create_callback_query(self):
        """A button under a message of the bot is pressed."""
        send = self.random_send()
        if send is None:
            return
        message, peer = send.updates[0].message, send.peer
        user = peer.id if peer.kind == 'user' else self.known_peer('user', self.random).id
        query_id = 10 ** 15 + self.update_count + 1
        update = self.new_update('callback_query', ('callback_query', query_id), peer, user, 'data %d' % query_id)
        update.tl = {'_': 'updateBotCallbackQuery', 'query_id': query_id, 'user_id': user, 'peer': peer.tl,
                     'msg_id': message['id'], 'chat_instance': 7, 'data': update.text.encode()}
        self.push(update)

    def random_send(self):
        for _ in range(5):
            sends = self.claimed_sends
            if not sends:
                return None
            send = self.random.choice(sends[-200:])
            if send.updates[0].message['id'] in self.box_of(send.peer).messages:
                return send
        return None

    claimed_sends = ()  # set by world.py: the sends, whose request was answered

    def old_message(self):
        """A message of a user, which the bot got some seconds ago, and which nobody changed yet."""
        for _ in range(10):
            update = self.updates.get(self.update_count - int(self.random.expovariate(1 / 300)))
            if update is not None and update.kind == 'message' and update.message['_'] == 'message' and \
                    update.delivered and update.delivered[0] < time.time() - 3 and \
                    'edit_date' not in update.message and update.message['id'] in update.box.messages:
                return update
        return None

    def create_edit(self):
        update = self.old_message()
        if update is not None:
            self.push(self.new_edit(update.peer, update.message, 'changed %d' % (self.update_count + 1)),
                      self.random_delay())

    def create_deletion(self):
        update = self.old_message()
        if update is not None:
            message_ids = [update.message['id']]
            other = self.old_message()
            if other is not None and other is not update and other.box is self.common is update.box:
                message_ids.append(other.message['id'])
            self.push(self.new_deletion(update.peer, message_ids), self.random_delay())

    def create_bot_status(self):
        """A new user stops the bot: an update with a QTS, which every getDifference returns."""
        peer = self.new_peer('user')
        date = int(time.time())
        update = self.new_update('my_chat_member', ('my_chat_member', peer.chat_id, date), peer, peer.id)
        self.qts += 1
        update.pts, update.count = self.qts, 1
        update.tl = {'_': 'updateBotStopped', 'user_id': peer.id, 'date': date, 'stopped': True, 'qts': self.qts}
        self.qts_log.append(update)
        self.push(update)

    def rename_chat(self):
        """The title changes, and the bot learns it with a message."""
        peer = self.known_peer('supergroup', self.random)
        box = self.box_of(peer)
        if not self.is_known_channel(box):
            return
        title = 'Title %d' % (self.update_count + 1)
        self.titles.setdefault(peer, []).append((time.time(), title))
        user = self.known_peer('user', self.random).id
        update = self.new_message(peer, user, None)
        del update.message['message'], update.message['media'], update.message['grouped_id']
        update.message.update(_='messageService', action={'_': 'messageActionChatEditTitle', 'title': title})
        if box.first is None:
            box.first = update
        self.push(update)

    # ---------------------------------------------------------------- old updates
    def create_old_updates(self):
        """Some updates of a session, whose acknowledgements are lost, or which the server doesn't send yet, become
        older than everything, what the session remembers; the server sends them on its next connection."""
        receivers = [key for key in self.receivers() if key.replaced is None]
        if not receivers or self.old_waiting:
            return
        key = self.random.choice(sorted(receivers, key=lambda key: key.id))
        for _ in range(self.random.randrange(1, 4)):
            peer = self.known_peer('user', self.random)
            update = self.new_message(peer, peer.id, 'in %d' % (self.update_count + 1))
            update.is_old = True
            update.is_never_sent = self.random.random() < 0.3
            update.key = key
            self.stats['old updates, never sent before' if update.is_never_sent else 'old updates'] += 1
            self.send_push(update, 'p-never' if update.is_never_sent else 'p-old')
        self.old_waiting = 1
        loop = asyncio.get_event_loop()
        loop.call_later(1, self.write, 'newer %d %d' % (key.id, OLD_COUNT))
        loop.call_later(2, self.write, 'check-acks')

    def on_old_updates(self, count):
        if count:
            asyncio.get_event_loop().call_later(1, self.write, 'check-acks')
        else:
            self.old_waiting = 0

    # ---------------------------------------------------------------- keys
    def add_key(self, key_id, lifetime):
        if key_id not in self.keys:  # the last query of its exchange can come twice
            self.keys[key_id] = Key(key_id, lifetime)

    def on_query_key(self, key_id, session_id, name, is_without_updates):
        key = self.keys.get(key_id)
        if key is None:  # a permanent key
            return
        previous = self.sessions.get(session_id)
        if previous is not key:
            self.sessions[session_id] = key
            if previous is not None:
                key.is_main |= previous.is_main
                key.lost = previous.lost
                if previous.is_main and previous.replacement is None:
                    # a request, which drops the former key, can come before the first query with the new one (drop_keys)
                    previous.replaced, previous.replacement = previous.replaced or time.time(), key_id
                    self.stats['renewals of a key'] += 1
                    if self.is_handover:
                        self.stats['renewals of a key in a handover'] += 1
                    self.trace('session %d replaced its key %d by %d' % (session_id, previous.id, key_id))
        if name not in FILE_QUERIES and name != 'auth.bindTempAuthKey':
            key.is_main = True
        if not is_without_updates:
            key.has_updates = True

    def drop_key(self, key, reason):
        key.is_living = False
        key.end = reason
        self.trace('key %d %s' % (key.id, reason))
        self.write('drop %d' % key.id)

    def check_keys(self):
        now = time.time()
        for key in self.keys.values():
            if key.is_living and key.expires <= now:
                self.drop_key(key, 'expired')
                self.stats['expired keys'] += 1

    def drop_keys(self, key_id, kept):
        for key in self.keys.values():
            if not key.is_living or not key.is_main:
                continue
            if key.id not in kept and key.id != key_id:
                if key.replaced is None and key.expires <= time.time() + 120:
                    # TDLib replaces a key 2 minutes before it expires; the session has the new one, but it made no query
                    # with it yet, maybe because its connection is closed, and if its instance closes now, it never does
                    key.replaced = time.time()
                elif key.replaced is None and key.has_updates:
                    self.stats['dropped keys of sessions, which TDLib closed'] += 1
                self.drop_key(key, 'was dropped by a request')
            elif key.replacement in kept:
                key.requests += 1
                if key.requests == 2:
                    # the first request can have both keys (VERIFICATION.md, "A day of a bot")
                    self.violation('replaced key', 'key %d was replaced %.1f s ago, but TDLib keeps it' % (
                        key.id, time.time() - key.replaced))
        return True

    # ---------------------------------------------------------------- queries
    async def on_query(self, key_id, session_id, msg_id, is_without_updates, data):
        q = self.scheme.decode(data)
        name = q['_']
        self.query_count += 1
        number = self.query_count
        self.on_query_key(key_id, session_id, name, is_without_updates)
        if name not in FILE_QUERIES:
            self.trace('q%d key %d session %d%s %s' % (number, key_id, session_id, ' without updates' if
                                                        is_without_updates else '', str(q)[:600]))
        self.active_queries[number] = (time.time(), name)
        try:
            await asyncio.sleep(self.random.expovariate(2 / self.o['rtt']))
            if name != 'auth.dropTempAuthKeys' and self.chance('slow'):
                self.stats['slow answers'] += 1
                await asyncio.sleep(self.random.uniform(0.2, self.o['slow_max']))
            answer = self.answer(q, key_id)
            if asyncio.iscoroutine(answer):
                answer = await answer
            await asyncio.sleep(self.random.expovariate(2 / self.o['rtt']))
            command = 'a'
            key = self.keys.get(key_id)
            if self.chance('lost_answer') and key is not None and key.can_lose_connection(self.o['losses']):
                key.lost.append(time.time())
                self.stats['answers lost with their connection'] += 1
                command = 'lost-answer'
            self.write('%s %d %d %d %s' % (command, key_id, session_id, msg_id, self.scheme.encode(answer).hex()))
            if name not in FILE_QUERIES:
                self.trace('a%d %s %s' % (number, command if command != 'a' else '', str(answer)[:600]))
        except Exception as e:  # pylint: disable=broad-except
            self.violation('fake server', '%s failed with %r' % (str(q)[:500], e))
            raise
        finally:
            del self.active_queries[number]

    def answer(self, q, key_id):
        handler = getattr(self, 'on_' + q['_'].replace('.', '_'), None)
        if handler is None:
            self.violation('fake server', 'the query %s is not known' % str(q)[:500])
            return error(400, 'FAKE_SERVER_UNSUPPORTED')
        return handler(q, key_id) if q['_'] == 'auth.dropTempAuthKeys' else handler(q)

    def on_auth_dropTempAuthKeys(self, q, key_id):
        return self.drop_keys(key_id, set(x & (2 ** 64 - 1) for x in q['except_auth_keys']))

    def on_auth_bindTempAuthKey(self, _):
        return True

    def on_help_getConfig(self, _):
        now = int(time.time())
        config = {field: 0 for field, tl_type, flags, _ in self.scheme.by_name['config'][2] if tl_type == 'int' and
                  flags is None}
        config.update(_='config', date=now, expires=now + 3600, test_mode=False, this_dc=2, dc_options=[],
                      dc_txt_domain_name='', chat_size_max=200, megagroup_size_max=200000, forwarded_count_max=100,
                      push_chat_limit=2, stickers_recent_limit=200, edit_time_limit=172800,
                      revoke_time_limit=2147483647, revoke_pm_time_limit=2147483647,
                      tmp_sessions=self.o['sessions'], me_url_prefix='https://t.me/',
                      caption_length_max=1024, message_length_max=4096, webfile_dc_id=4)
        return config

    def on_help_setBotUpdatesStatus(self, _):
        return True

    def on_help_getNearestDc(self, _):
        return {'_': 'nearestDc', 'country': 'NL', 'this_dc': 2, 'nearest_dc': 2}

    # ---------------------------------------------------------------- differences
    def state(self, pts):
        """The state in an answer; its seq goes over the containers, which are still on their way."""
        for update in self.containers:
            if update.seq <= self.seq and update.seq_passed is None:
                update.seq_passed = 'handover' if self.is_handover else 'normal'
        self.containers.clear()
        return {'_': 'updates.state', 'pts': pts, 'qts': self.qts, 'date': int(time.time()), 'seq': self.seq,
                'unread_count': 0}

    def on_updates_getState(self, _):
        return self.state(self.common.pts)

    def is_assigned(self, update):
        """Whether the server considers the update handed over in another way."""
        if update.send is not None:
            return not update.send.is_claimed or update.repaired is not None
        return update.repaired is not None or update.key is not None and update.key.is_living

    def difference_items(self, updates):
        """new_messages, other_updates and the users and chats of a difference; a message is as it is now."""
        messages = [update for update in updates if update.kind in ('message', 'own message', 'channel_post')]
        other = [{'_': 'updateMessageID', 'id': update.message['id'], 'random_id': update.send.random_ids[
            update.send.updates.index(update)]} for update in messages if update.send is not None]
        other += [dict(update.tl, pts_count=0) if update.kind == 'deletion' else update.tl for update in updates
                  if update not in messages]
        messages.sort(key=lambda update: update.message['id'])
        return dict(self.users_and_chats(updates), new_messages=[update.message for update in messages],
                    other_updates=other)

    def on_updates_getDifference(self, q):
        box, now = self.common, time.time()
        start = box.requested_pts = max(q['pts'], box.requested_pts)
        first = box.after(start)
        if 'pts_limit' in q:
            self.stats['repairs'] += 1
            if first == len(box.log):  # TDLib never got an empty answer in production
                start = q['pts']
                first = box.after(start)
            updates = box.log[first:first + 2]
            if len(updates) == 2 and self.is_assigned(updates[0]) and self.chance('skipped_repair'):
                self.stats['repairs, which left out the update'] += 1
                updates[0].omitted = updates[0].omitted or now
                start = updates[0].pts
                updates = updates[1:]
            if not updates:
                return {'_': 'updates.differenceEmpty', 'date': int(now), 'seq': self.seq}
            update = updates[0]
            self.on_returned(update, 'repaired')
            result = dict(self.difference_items([update]), _='updates.differenceSlice', new_encrypted_messages=[],
                          intermediate_state=self.state(update.pts))
            if update.kind == 'deletion':
                # TDLib expects the deletion of one message with pts_count 0, so each PTS of a deletion of several ones
                # is one message
                result['intermediate_state']['pts'] = start + 1
                result['other_updates'][0]['messages'] = [update.tl['messages'][start - update.pts + update.count]]
            return result
        self.stats['getDifference'] += 1
        passed = box.log[first:first + 100]
        returned, left_out = [], {}
        for update in passed + box.log[box.after(q['pts']):first]:
            # an album is assigned to its request as a whole
            if (update.send or update) not in left_out:
                left_out[update.send or update] = self.is_assigned(update) and self.random.random() < self.o['omit']
            if update.pts > start and not left_out[update.send or update]:
                self.on_returned(update, 'returned')
                returned.append(update)
            else:
                self.stats['updates left out of getDifference'] += 1
                update.omitted = update.omitted or now
        qts_updates = [update for update in self.qts_log if update.pts > q['qts']]
        if not passed and not qts_updates:
            return {'_': 'updates.differenceEmpty', 'date': int(now), 'seq': self.state(box.pts)['seq']}
        is_slice = first + 100 < len(box.log)
        result = dict(self.difference_items(returned + qts_updates), new_encrypted_messages=[],
                      _='updates.differenceSlice' if is_slice else 'updates.difference')
        result['intermediate_state' if is_slice else 'state'] = self.state(passed[-1].pts if passed else max(
            q['pts'], box.requested_pts))
        return result

    def on_returned(self, update, field):
        if getattr(update, field) is None:
            setattr(update, field, time.time())
        send = update.send
        if send is not None and send.answer_time is None and self.chance('unanswered'):
            # the server handed the message over here, so it doesn't answer the query anymore
            send.is_only_timeout = True

    def on_updates_getChannelDifference(self, q):
        peer = channel_peer(q['channel']['channel_id'])
        box = self.channel_box(peer.id)
        self.stats['getChannelDifference'] += 1
        updates = box.log[box.after(q['pts']):]
        if not updates:
            return {'_': 'updates.channelDifferenceEmpty', 'final': True, 'pts': box.pts, 'timeout': 30}
        if len(updates) > max(q['limit'], 1):
            # "updates.channelDifferenceTooLong, if pts + limit < the current PTS"
            self.stats['too long getChannelDifference'] += 1
            for update in updates:
                update.omitted = update.omitted or time.time()
            last_message_id = max(box.messages, default=0)
            messages = [box.messages[last_message_id]] if box.messages else []
            users = [message['from_id']['user_id'] for message in messages if 'from_id' in message] + \
                    [user for message in messages for user in self.origin_users(message)]
            return dict(self.users_and_chats(updates[-1:], users), _='updates.channelDifferenceTooLong', final=True,
                        timeout=30, messages=messages, dialog={
                            '_': 'dialog', 'peer': peer.tl, 'top_message': last_message_id,
                            'read_inbox_max_id': 0, 'read_outbox_max_id': 0, 'unread_count': 0,
                            'unread_mentions_count': 0, 'unread_reactions_count': 0, 'unread_poll_votes_count': 0,
                            'pts': box.pts, 'notify_settings': {'_': 'peerNotifySettings'}})
        for update in updates:
            self.on_returned(update, 'returned')
        return dict(self.difference_items(updates), _='updates.channelDifference', final=True, pts=box.pts, timeout=30)

    # ---------------------------------------------------------------- sends
    def on_messages_sendMessage(self, q):
        return self.send(q['_'], q['peer'], [(q['random_id'], q['message'], None)])

    def on_messages_sendMedia(self, q):
        return self.send(q['_'], q['peer'], [(q['random_id'], q['message'], self.get_media(q['media'], q['message']))])

    def on_messages_sendMultiMedia(self, q):
        self.stats['queries of albums'] += 1
        return self.send(q['_'], q['peer'], [
            (item['random_id'], item['message'], self.get_media(item['media'], None)) for item in q['multi_media']])

    def on_messages_forwardMessages(self, q):
        source = self.peer(q['from_peer'])
        messages = self.box_of(source).messages
        if q['random_id'][0] in self.sends:  # a repeated query, also if the source was deleted meanwhile
            return self.send(q['_'], q['to_peer'], [(q['random_id'][0], None, None)])
        items = []
        origins = []
        for message_id, random_id in zip(q['id'], q['random_id']):
            if message_id not in messages:
                return error(400, 'MESSAGE_ID_INVALID')
            message = messages[message_id]
            items.append((random_id, message['message'], None))
            origins.append(None if q.get('drop_author') else {
                '_': 'messageFwdHeader', 'from_id': message.get('from_id', message['peer_id']),
                'date': message['date']})
        return self.send(q['_'], q['to_peer'], items, origins)

    def on_messages_uploadMedia(self, q):
        return self.get_media(q['media'], None)

    def peer(self, peer):
        if peer['_'] == 'inputPeerSelf':
            return Peer('user', self.bot_id)
        if peer['_'] == 'inputPeerUser':
            return Peer('user', peer['user_id'])
        if peer['_'] == 'inputPeerChat':
            return Peer('group', peer['chat_id'])
        return channel_peer(peer['channel_id'])

    def get_media(self, media, text):
        """The media of a message; an uploaded file must have the bytes of the request."""
        name, now, size = media['_'], int(time.time()), 1000000
        if name in ('inputMediaPhoto', 'inputMediaDocument'):
            return self.media[media['id']['id']]
        if name.startswith('inputMediaUploaded'):
            file = media['file']
            parts = self.files[file['id']]
            data = b''.join(parts[i] for i in sorted(parts))
            self.stats['uploaded files'] += 1
            size = len(data)
            crc = zlib.crc32(data)
            if len(parts) != file['parts'] or crc not in self.uploads.values() or \
                    text is not None and self.uploads.get(text) != crc:
                self.violation('wrong file', 'the bot uploaded another file than the one of the request: %s, %s, %d '
                               'parts' % (str(media)[:300], text, len(parts)))
        media_id = self.random.getrandbits(60)
        if 'Photo' in name:
            result = {'_': 'messageMediaPhoto', 'photo': {
                '_': 'photo', 'id': media_id, 'access_hash': 5, 'file_reference': b'r', 'date': now, 'dc_id': 2,
                'sizes': [{'_': 'photoSize', 'type': 'x', 'w': 640, 'h': 360, 'size': 10000}]}}
        else:
            result = {'_': 'messageMediaDocument', 'video': True, 'document': {
                '_': 'document', 'id': media_id, 'access_hash': 5, 'file_reference': b'r', 'date': now,
                'mime_type': 'video/mp4', 'size': size, 'dc_id': 2, 'attributes': [
                    {'_': 'documentAttributeVideo', 'supports_streaming': True, 'duration': 10.0, 'w': 640, 'h': 360},
                    {'_': 'documentAttributeFilename', 'file_name': 'v.mp4'}]}}
        self.media[media_id] = result
        return result

    def on_upload_saveFilePart(self, q):
        self.files[q['file_id']][q['file_part']] = q['bytes']
        return True

    on_upload_saveBigFilePart = on_upload_saveFilePart

    def send_result(self, send, is_repeated):
        """The answer with the messages: with their own PTS, or as existing ones with the current PTS and pts_count 0.
        """
        box = self.box_of(send.peer)
        send.end = time.time()
        if send.answer_time is None:
            send.answer_time = send.end
        if not is_repeated and send.peer.kind == 'user' and send.origins is None and len(send.updates) == 1 and \
                send.items[0][1] is None and self.random.random() < 0.7:
            update = send.updates[0]
            return {'_': 'updateShortSentMessage', 'out': True, 'id': update.message['id'], 'pts': update.pts,
                    'pts_count': 1, 'date': update.message['date']}
        updates = [{'_': 'updateMessageID', 'id': update.message['id'], 'random_id': random_id}
                   for update, random_id in zip(send.updates, send.random_ids)]
        updates += [dict(update.tl, pts=box.pts, pts_count=0) if is_repeated else update.tl for update in send.updates]
        return dict(self.users_and_chats(send.updates), _='updates', updates=updates, date=int(time.time()), seq=0)

    async def create_messages(self, send):
        is_media = send.items[0][1] is not None
        await asyncio.sleep(self.random.expovariate(1 / self.o['work']) * (4 if is_media else 1))
        if not self.is_calm and self.random.random() < self.o['long_work'] * (4 if is_media else 1):
            await asyncio.sleep(self.random.uniform(0.3, 2.5) * self.o['timeout'])
        if self.chance('lost_work'):
            self.stats['POSTPONED_TIMEOUT without a message'] += 1
            await asyncio.sleep(self.o['timeout'])
            send.task = None
            return
        send.task = None
        grouped_id = self.random.getrandbits(60) if len(send.items) > 1 else None
        box = self.box_of(send.peer)
        send.updates = []
        for i, (text, media) in enumerate(send.items):
            update = self.new_message(send.peer, self.bot_id, text, media, grouped_id)
            update.send = send
            if send.origins is not None:
                update.message['fwd_from'] = send.origins[i]
            send.updates.append(update)
            if box is not self.common and box.first is None:
                box.first = update
        self.trace('created %s in %d for random_id %s' % ([update.message['id'] for update in send.updates],
                                                           send.peer.chat_id, send.random_ids))

    async def send(self, method, input_peer, items, origins=None):
        random_id = items[0][0]
        send = self.sends.get(random_id)
        if send is None:
            peer = self.peer(input_peer)
            send = Send(method, [item[0] for item in items], peer, [item[1:] for item in items], origins)
            for item in items:
                assert item[0] not in self.sends
                self.sends[item[0]] = send
            self.sends_by_text[(peer.chat_id, items[0][1])].append(send)
        send.queries += 1
        if send.queries > 1:
            self.stats['repeated queries of sends'] += 1
        if send.updates is not None:
            return self.answer_existing(send)
        is_first = send.task is None
        if is_first:
            if send.queries == 1 and self.chance('refused') and send.peer.kind == 'user':
                send.refusal, send.end = (403, 'USER_IS_BLOCKED'), time.time()
                return error(*send.refusal)
            if self.chance('flood'):
                is_long = self.random.random() < 0.1
                self.stats['FLOOD_WAIT, long' if is_long else 'FLOOD_WAIT'] += 1
                return send.on_error(420, 'FLOOD_WAIT_%d' % (self.random.randrange(10, 60) if is_long else
                                                              self.random.randrange(1, 4)))
            send.task = asyncio.ensure_future(self.create_messages(send))
        is_lost = is_first and self.chance('late_error')
        done, _ = await asyncio.wait([send.task], timeout=self.o['timeout'])
        if done and send.updates is not None and not is_lost and not send.is_only_timeout:
            if is_first:
                return self.send_result(send, False)
            self.stats['RANDOM_ID_DUPLICATE'] += 1
            return send.on_error(500, 'RANDOM_ID_DUPLICATE')
        if done:  # the message exists, but the server doesn't notice it before the end of the time
            await asyncio.sleep(max(0.0, send.start + self.o['timeout'] - time.time()))
        self.stats['POSTPONED_TIMEOUT'] += 1
        if send.updates is not None:
            self.stats['POSTPONED_TIMEOUT after the message was created'] += 1
        return send.on_error(500, 'POSTPONED_TIMEOUT')

    def answer_existing(self, send):
        self.stats['answers with pts_count 0'] += 1
        return self.send_result(send, True)

    # ---------------------------------------------------------------- other queries about messages
    def on_messages_editMessage(self, q):
        peer = self.peer(q['peer'])
        message = self.box_of(peer).messages.get(q['id'])
        if message is None:
            return error(400, 'MESSAGE_ID_INVALID')
        if message['message'] == q.get('message', message['message']):
            self.repeated_edits.add((peer, q['id']))  # the answer to the first query was lost with its session
            return error(400, 'MESSAGE_NOT_MODIFIED')
        update = self.new_edit(peer, message, q['message'])
        return dict(self.users_and_chats([update]), _='updates', updates=[update.tl], date=int(time.time()), seq=0)

    def delete_messages(self, peer, message_ids):
        box = self.box_of(peer)
        message_ids = [message_id for message_id in message_ids if message_id in box.messages]
        if message_ids:
            self.new_deletion(peer, message_ids)
        return {'_': 'messages.affectedMessages', 'pts': box.pts, 'pts_count': len(message_ids)}

    def on_messages_deleteMessages(self, q):
        return self.delete_messages(Peer('user', self.bot_id), q['id'])

    def on_channels_deleteMessages(self, q):
        return self.delete_messages(channel_peer(q['channel']['channel_id']), q['id'])

    def get_messages(self, box, q):
        found = [box.messages.get(message['id'], {'_': 'messageEmpty', 'id': message['id']}) for message in q['id']]
        users, chats = {self.bot_id}, set()
        for message in found:
            users.update(self.origin_users(message))
            for field in ('peer_id', 'from_id'):
                if 'user_id' in message.get(field, {}):
                    users.add(message[field]['user_id'])
                if 'chat_id' in message.get(field, {}):
                    chats.add(Peer('group', message[field]['chat_id']))
        return found, [self.user_tl(user) for user in users], [self.chat_tl(chat) for chat in chats]

    def on_messages_getMessages(self, q):
        messages, users, chats = self.get_messages(self.common, q)
        return {'_': 'messages.messages', 'messages': messages, 'topics': [], 'chats': chats, 'users': users}

    def on_channels_getMessages(self, q):
        peer = channel_peer(q['channel']['channel_id'])
        messages, users, _ = self.get_messages(self.box_of(peer), q)
        return {'_': 'messages.channelMessages', 'pts': self.box_of(peer).pts, 'count': len(messages), 'topics': [],
                'messages': messages, 'chats': [self.chat_tl(peer)], 'users': users}

    def on_messages_setBotCallbackAnswer(self, _):
        return True

    def on_messages_setTyping(self, _):
        return True

    def on_messages_sendReaction(self, _):
        return {'_': 'updates', 'updates': [], 'users': [], 'chats': [], 'date': int(time.time()), 'seq': 0}

    def on_bots_setBotCommands(self, _):
        return True

    # ---------------------------------------------------------------- queries about chats
    def on_users_getUsers(self, q):
        return [self.user_tl(user.get('user_id', self.bot_id)) for user in q['id']]

    def get_chats(self, peers, text):
        """TDLib asks for the chats of several requests in one query. What Telegram answers, if only some of them
        exist, isn't known; here the others don't fail with them."""
        found = [peer for peer in peers if peer.is_found]
        return {'_': 'messages.chats', 'chats': [self.chat_tl(peer) for peer in found]} if found else error(400, text)

    def on_messages_getChats(self, q):
        return self.get_chats([Peer('group', chat_id) for chat_id in q['id']], 'CHAT_ID_INVALID')

    def on_channels_getChannels(self, q):
        return self.get_chats([channel_peer(channel['channel_id']) for channel in q['id']], 'CHANNEL_INVALID')

    def on_users_getFullUser(self, q):
        user_id = q['id'].get('user_id', self.bot_id)
        return {'_': 'users.userFull', 'chats': [], 'users': [self.user_tl(user_id)], 'full_user': {
            '_': 'userFull', 'id': user_id, 'settings': {'_': 'peerSettings'}, 'common_chats_count': 0,
            'notify_settings': {'_': 'peerNotifySettings'}, 'about': 'About %d' % user_id}}

    def on_messages_getFullChat(self, q):
        peer = Peer('group', q['chat_id'])
        participants = {'_': 'chatParticipants', 'chat_id': peer.id, 'version': 1, 'participants': [
            {'_': 'chatParticipantCreator', 'user_id': CREATOR},
            {'_': 'chatParticipant', 'user_id': self.bot_id, 'inviter_id': CREATOR, 'date': 1700000000}]}
        return {'_': 'messages.chatFull', 'chats': [self.chat_tl(peer)],
                'users': [self.user_tl(CREATOR), self.user_tl(self.bot_id)], 'full_chat': {
                    '_': 'chatFull', 'id': peer.id, 'about': 'About %d' % peer.id, 'participants': participants,
                    'notify_settings': {'_': 'peerNotifySettings'}}}

    def on_channels_getFullChannel(self, q):
        peer = channel_peer(q['channel']['channel_id'])
        return {'_': 'messages.chatFull', 'chats': [self.chat_tl(peer)], 'users': [], 'full_chat': {
            '_': 'channelFull', 'id': peer.id, 'about': 'About %d' % peer.id, 'read_inbox_max_id': 0,
            'read_outbox_max_id': 0, 'unread_count': 0, 'chat_photo': {'_': 'photoEmpty', 'id': 0}, 'bot_info': [],
            'notify_settings': {'_': 'peerNotifySettings'}, 'participants_count': self.members_count(peer),
            'pts': self.channel_box(peer.id).pts}}

    def participant(self, user_id):
        rights = {'_': 'chatAdminRights', 'other': True, 'change_info': True}
        if user_id == CREATOR:
            return {'_': 'channelParticipantCreator', 'user_id': user_id, 'admin_rights': rights}
        return {'_': 'channelParticipant', 'user_id': user_id, 'date': 1700000000}

    def on_channels_getParticipant(self, q):
        user_id = q['participant'].get('user_id', self.bot_id)
        return {'_': 'channels.channelParticipant', 'participant': self.participant(user_id), 'chats': [],
                'users': [self.user_tl(user_id)]}

    def on_channels_getParticipants(self, _):
        return {'_': 'channels.channelParticipants', 'count': 1, 'participants': [self.participant(CREATOR)],
                'chats': [], 'users': [self.user_tl(CREATOR)]}

    def on_photos_getUserPhotos(self, _):
        return {'_': 'photos.photos', 'photos': [], 'users': []}

    def on_channels_readHistory(self, _):
        return True

#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""The whole server as in production: the real telegram-bot-api with two bots, 20 main sessions each and hot handovers,
a fake Telegram server, which answers every query and behaves as badly as the real one in the production logs
(world_telegram.py has its rules, world_dc.cpp its MTProto part), random clients of the Bot API and an oracle, which
knows what really happened at Telegram. No scenario is written down: the run looks for defects, which nobody thought of
(VERIFICATION.md, "The whole server as in production").

The binary of the server is the one of a release, unchanged: a preloaded library (world_preload.cpp) makes it trust the
key of the fake server and gives it the slow disk of production.

Modes:
- storm: the real clock, restarts one after another, by request and by the memory limit; every fourth seed has the
  timeout of Telegram of production, 20 seconds, the others a shorter one, so that more handovers fit into a run;
- day: the clock of the server and of Telegram runs up to 60 times faster and slower during a handover, so that every
  main session renews its temporary key at the time, when TDLib does it, 2 minutes before it expires. The saved keys
  have random ages, so also a run of 2 hours has renewals.
In both the connections of random sessions are closed often, several times in a minute for each session, as in a bad
network; a server up to v10.3.8 gives a continued session up after 3 of them, so it needs `losses=2`.

A seed decides, what Telegram and the clients do and which options a run has (--local with a webhook for the second
bot, or uploads, which the server delays, and getUpdates for both). It doesn't control the threads, so a seed repeats
the same load, but not every order of events.

The oracle. Everything is decided by facts, which the fake server knows:
- the process never dies and exits with the code 0; it logs no line of the level ERROR and no line, which RESTARTS.md
  forbids;
- every request gets exactly one answer, and it is what Telegram did: the message with the identifier, the text and the
  file, which was created; the title and the name, which the chat has; an error only if Telegram refused the request.
  No message is created twice, and every created message is the answer of a request. Three limits of TDLib are counted
  apart: a send, which got so many errors, that vanilla TDLib gives up (429 after a total pause of more than 8 seconds,
  also with the pauses of the earlier sends to the chat, although Telegram may have created the message); an edit, whose
  first answer was lost with its session, and whose repeated query fails with "message is not modified"; the second edit
  of a message in one second, which is answered with the former text, if a getDifference went over it; an album, whose
  messages are answered in the order, in which TDLib confirmed them, if a difference or a repair returned a part of them
  before the answer;
- no request stays without an answer after Telegram answered it, and TDLib never drops the answer and restores the
  message by its number after a later getDifference (`Successfully get missing server message`). How long it took, is
  printed; only the bound, with which a request counts as forgotten, is a time: a safety net, which ends the waiting;
- every update reaches the bot exactly once with the text and the names, which it has, and update_id are consecutive.
  An edit of a message of a supergroup or channel can come as the message again, instead of as edited_message, if the
  second instance of a handover received the message only after the edit (RESTARTS.md, "Limits"), which is counted apart.
  Updates may be lost only in the documented limits of vanilla TDLib, which are counted apart: the window at the
  replacement of a key, a callback query in a container behind a jump of the seq in normal work, and an old update,
  which the server never sent before (RESTARTS.md, "Limits");
- messages of a chat come in their order, unless the server left the message out of a difference before, both instances
  of a handover delivered them, or the next instance doesn't know the PTS of a channel, which the old one learned after
  the copy of its database (RESTARTS.md, "Limits"); all are counted;
- getUpdates returns not later than the bound after its timeout, also at every step of a handover; the longest time is
  printed. The time, in which a busy machine didn't run the test itself, is subtracted.

A run, in which a fault of Telegram never happened, fails, because it didn't test anything.

Usage:
  python3 test/restart/world.py <build dir> [--server <binary>] [--mode storm|day] [--seconds <n>] [--hours <n>]
      [--seeds <a>-<b>[,<c>...]] [--parallel <n>] [--logs <dir>] [<option>=<value> ...]
<build dir> has telegram-bot-api, restart-test-world-dc and librestart-test-world-preload.so; --server is another binary
of the server, for example of an older release. The options are those of STORM and DAY below. A failed run keeps its
logs (log.txt of the server, trace-<bot>.txt of the fake server, requests-<bot>.txt of the clients) in the directory of
--logs and prints the command, which repeats it. Before a release: 1000 handovers of storm and 4 days
(VERIFICATION.md)."""
import argparse
import asyncio
import atexit
import collections
import json
import mmap
import os
import random
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import zlib

sys.dont_write_bytecode = True
sys.path[:0] = [os.path.dirname(os.path.abspath(__file__)),
                os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')]
import testlib  # noqa: E402
import world_telegram  # noqa: E402
from tl_scheme import Scheme  # noqa: E402
from world_telegram import Telegram  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCHEME = os.path.join(ROOT, 'td', 'td', 'generate', 'scheme')

STORM = dict(
    sessions=20,         # main sessions of a bot
    known=150,           # users, who can write from the start
    chats=12,            # basic groups, supergroups and channels of every kind from the start
    clients=12,          # clients of a bot, which send requests one after another
    think=0.2,           # the mean pause of a client between two requests, seconds
    unknown=0.4,         # the share of the requests about chats, which nobody mentioned before
    burst=40,            # requests about new chats, which come from the start of a handover until its cut
    events=12.0,         # events at Telegram for a bot in a second
    new_chats=0.25,      # the share of the events in new chats
    rtt=0.03,            # the mean time of an answer of Telegram
    slow=0.03,           # the share of slow answers
    slow_max=2.0,        # their longest time
    work=0.06,           # the mean time, in which Telegram sends a text; a file takes 4 times as long
    timeout=4.0,         # POSTPONED_TIMEOUT comes after this time; 20 seconds in production and with every fourth seed
    long_work=0.01,      # the share of texts, for which Telegram needs about the time of the timeout; files: 4 times
    lost_work=0.01,      # the share of the sends, which end with POSTPONED_TIMEOUT without a message
    late_error=0.03,     # the share, which end with it, although the message was created at once
    unanswered=0.5,      # the share of the messages, whose query isn't answered, after a difference returned them
    refused=0.01,        # the share of the sends, which Telegram refuses
    flood=0.01,          # the share of FLOOD_WAIT
    omit=0.8,            # the share of the updates, which getDifference leaves out, if they are assigned to a session
    skipped_repair=0.05,  # the share of the repairs, which leave out such an update
    seq=0.05,            # the share of the callback queries with a seq
    lost_answer=0.004,   # the share of the answers, whose connection is lost
    closes=3.0,          # connections closed in a second
    losses=100,          # lost connections of a session in a minute; see Key.can_lose_connection
    forgets=0.08,        # sessions forgotten in a second
    old=0.08,            # times in a second, when some updates become old
    renewals=6,          # the main sessions of a bot, whose keys are renewed during the run
    pause=0.7,           # the mean pause between two handovers of a bot
    calm=0.25,           # the share of the longer pauses, in which the memory limit restarts the bot
    min_uptime=12,       # of an instance before a restart because of the memory limit
    poll_timeout=5,      # of getUpdates
    poll_bound=2.0,      # the longest allowed delay of its answer
    forgotten=10.0,      # a request is forgotten so long after the answer of Telegram
    disk=5.0, net=4.0,   # world_preload.cpp
    speed=1.0, handover_speed=1.0)
DAY = dict(
    STORM, clients=5, think=40.0, unknown=0.15, events=0.2, new_chats=0.1, rtt=0.05, slow=0.02, slow_max=8.0, work=0.3,
    timeout=20.0, closes=0.005, forgets=0.0005, old=0.0007, renewals=20, pause=7200.0, calm=0.0, min_uptime=9000,
    poll_timeout=50, poll_bound=30.0, forgotten=300.0, disk=0.0, net=0.0, speed=60.0, handover_speed=8.0)

# lines, which must never be logged, because they mean that the bot loses its authorization or updates (RESTARTS.md)
FORBIDDEN_LINES = ('AUTH_KEY_', 'Logging out', 'Destroy auth key', 'Invalidate main key', 'Truncate', 'CRC',
                   'from on updates_differenceTooLong', 'from updatePtsChanged', 'PTS changes from',
                   'PTS decreases from', 'Failure of the duplicate guard',
                   'journal of the relay of updates of the bot is full',
                   'because of the lifetime limit', 'Session failed')
# lines of the level ERROR, which don't mean a defect, by the mode
SENT_TWICE = 'after updateNewMessageId, but was not discarded by PTS'
# TDLib measures the time of the server again after a bad_msg_notification 16, with one message, which a busy machine can
# read some seconds later
WRONG_TIME = 'Receive wrong by '
ALLOWED_ERRORS = {
    # a repair left out the missing update and returned the next one, the message, whose answer TDLib holds with the
    # same PTS (1 of 18 836 repairs in production): the first of them ends the send, and TDLib complains about the
    # second one
    'storm': (SENT_TWICE, WRONG_TIME),
    # the watchdogs of the server measure 0.25 seconds of the clock of the run, some milliseconds of the machine
    'day': (SENT_TWICE, WRONG_TIME, 'timeout expired after')}
BOTS = [(testlib.TOKEN, testlib.BOT_ID), (testlib.TOKEN2, testlib.BOT2_ID)]


class Clock:
    """The clock of the run, which world_preload.cpp reads in every process of it, also in this one."""
    FORMAT = '<Qddd'

    def __init__(self, path):
        with open(path, 'r+b') as f:
            self.data = mmap.mmap(f.fileno(), 32)

    @staticmethod
    def create(path):
        with open(path, 'wb') as f:
            f.write(struct.pack(Clock.FORMAT, 0, time.clock_gettime(time.CLOCK_MONOTONIC), 0.0, 1.0))

    def get_speed(self):
        return struct.unpack_from(self.FORMAT, self.data)[3]

    def set_speed(self, speed):
        version, start, shift, old_speed = struct.unpack_from(self.FORMAT, self.data)
        if speed == old_speed:
            return
        now = time.clock_gettime(time.CLOCK_MONOTONIC)  # of the run
        machine_now = start + (now - shift - start) / old_speed
        struct.pack_into('<Q', self.data, 0, version + 1)
        struct.pack_into('<ddd', self.data, 8, machine_now, now - machine_now, speed)
        struct.pack_into('<Q', self.data, 0, version + 2)


class HttpClient:
    """One connection of a client, which is used again."""

    def __init__(self, port, token):
        self.port = port
        self.token = token
        self.reader = self.writer = None
        self.last_use = 0.0

    async def call(self, method, params, files=None):
        """Returns the answer; raises an exception, if the server closed the connection without one."""
        if files:
            boundary = 'world-%d' % random.getrandbits(60)
            parts = [b'--%s\r\nContent-Disposition: form-data; name="%s"\r\n\r\n%s\r\n' % (
                boundary.encode(), name.encode(), (value if isinstance(value, str) else json.dumps(value)).encode())
                     for name, value in params.items()]
            parts += [b'--%s\r\nContent-Disposition: form-data; name="%s"; filename="%s"\r\n'
                      b'Content-Type: application/octet-stream\r\n\r\n%s\r\n' % (
                          boundary.encode(), name.encode(), file_name.encode(), data)
                      for name, (file_name, data) in files.items()]
            body = b''.join(parts) + b'--%s--\r\n' % boundary.encode()
            content_type = 'multipart/form-data; boundary=' + boundary
        else:
            body, content_type = json.dumps(params).encode(), 'application/json'
        if time.time() > self.last_use + 60:
            self.close()  # the server closes an idle connection after some minutes, maybe right now
        self.last_use = time.time()
        if self.writer is None:
            self.reader, self.writer = await asyncio.open_connection('127.0.0.1', self.port, limit=1 << 26)
        assert not self.reader._buffer, 'the server sent more than one answer: %r' % bytes(self.reader._buffer)[:300]
        head = 'POST /bot%s/%s HTTP/1.1\r\nHost: world\r\nConnection: keep-alive\r\nContent-Type: %s\r\n' \
               'Content-Length: %d\r\n\r\n' % (self.token, method, content_type, len(body))
        self.writer.write(head.encode() + body)
        head = (await self.reader.readuntil(b'\r\n\r\n')).decode()
        size = int(re.search(r'(?i)\r\ncontent-length: (\d+)', head).group(1))
        answer = json.loads(await self.reader.readexactly(size))
        self.last_use = time.time()
        if re.search(r'(?i)\r\nconnection: close', head):
            self.close()
        return answer

    def close(self):
        if self.writer is not None:
            self.writer.close()
        self.reader = self.writer = None


class Request:
    """A request of a client: its parameters and the check of its answer, which returns None or what is wrong."""

    def __init__(self, method, params, check, files=None, send_keys=()):
        self.method = method
        self.params = params
        self.check = check
        self.files = files
        self.send_keys = send_keys  # of Telegram.sends_by_text
        self.start = None
        self.is_reported = False

    def __str__(self):
        return '%s %s%s' % (self.method, self.params, ' with files' if self.files else '')


def text_of(message):
    return message.get('text', message.get('caption'))


class Bot:
    """A bot: its Telegram server, its clients, what it received, and the checks."""

    def __init__(self, run, index, token, bot_id):
        self.run = run
        self.o = run.o
        self.index = index
        self.token = token
        self.id = bot_id
        self.has_webhook = run.is_local and index == 1
        seed = run.seed * 100 + index * 10
        self.random = random.Random(seed)
        self.fault_random = random.Random(seed + 2)
        self.webhook_random = random.Random(seed + 4)
        self.trace_file = open(os.path.join(run.work, 'trace-%d.txt' % index), 'w')
        self.request_file = open(os.path.join(run.work, 'requests-%d.txt' % index), 'w')
        self.telegram = Telegram(bot_id, run.scheme, self.write_dc, self.o, random.Random(seed + 3), self.violation,
                                 self.trace)
        self.claimed = self.telegram.claimed_sends = []  # sends, whose request got the messages
        self.active = {}
        self.request_count = 0
        self.answers = collections.Counter()
        self.limits = collections.Counter()  # what is lost or wrong in the documented limits
        self.received = []  # (update_id, Update, time)
        self.last_update_id = None
        self.received_ids = {}
        self.unanswered_callbacks = []
        self.max_answer_time = 0.0  # after the answer of Telegram
        self.max_poll_delay = 0.0
        self.latencies = []
        self.handovers = []  # {'start', 'pause', 'cut', 'close', 'reason'}
        self.handover = None
        self.instance_start = None
        self.cancels = collections.Counter()
        self.states = {}
        self.events = collections.Counter()
        self.exchange_count = 0
        self.dc = None

    # ---------------------------------------------------------------- output
    def violation(self, kind, text):
        self.trace('VIOLATION %s: %s' % (kind, text))
        self.run.violation(kind, 'bot %d: %s' % (self.index, text))

    def trace(self, text):
        self.trace_file.write('%.6f %s\n' % (time.time(), text))

    def log_request(self, text):
        self.request_file.write('%.6f %s\n' % (time.time(), text))

    # ---------------------------------------------------------------- the process of the fake server
    async def start_dc(self):
        o, bot_dir = self.o, os.path.join(self.run.work, self.token)
        os.makedirs(bot_dir)
        renewed = set(self.random.sample(range(o['sessions']), min(o['renewals'], o['sessions'])))
        # TDLib renews a key 2 minutes before it expires
        lifetimes = [120 + self.random.uniform(5, self.run.length) if i in renewed else 86000
                     for i in range(o['sessions'])]
        self.dc = await asyncio.create_subprocess_exec(
            os.path.join(self.run.build_dir, 'restart-test-world-dc'), bot_dir, str(self.id), str(self.index),
            os.path.join(SCHEME, 'telegram_api.tl'), os.path.join(SCHEME, 'mtproto_api.tl'), str(o['sessions']),
            os.path.join(self.run.work, 'telegram-rsa.pem'), ','.join('%.0f' % x for x in lifetimes),
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, limit=1 << 28,
            env=dict(os.environ, WORLD_CLOCK_WAITS='0'))
        while True:
            fields = (await self.dc.stdout.readline()).decode().split()
            assert fields, "the fake server didn't start"
            if fields[0] == 'port':
                break
            self.telegram.add_key(int(fields[1]), float(fields[2]))

    def write_dc(self, command):
        if self.dc.returncode is None:
            self.dc.stdin.write(command.encode() + b'\n')

    async def read_dc(self):
        telegram = self.telegram
        while True:
            line = await self.dc.stdout.readline()
            if not line:
                if not self.run.is_ended:
                    self.violation('fake server', 'restart-test-world-dc exited with %s' % await self.dc.wait())
                return
            fields = line.decode().split()
            if fields[0] == 'q':
                self.run.create_task(telegram.on_query(int(fields[1]), int(fields[2]), int(fields[3]), fields[4] == '1',
                                                       bytes.fromhex(fields[5])))
            elif fields[0] == 'p':
                telegram.on_pushed(int(fields[1]), int(fields[2]))
            elif fields[0] == 'created':
                if float(fields[2]) > 0:
                    telegram.add_key(int(fields[1]), float(fields[2]))
            elif fields[0] == 'exchanges':
                self.exchange_count = int(fields[1])
            elif fields[0] == 'old':
                telegram.on_old_updates(int(fields[1]))
            elif fields[0] == 'state':
                self.states[int(fields[1])] = fields[2] == '1'
            elif fields[0] == 'forgotten':
                telegram.stats['forgotten sessions'] += 1
                telegram.stats['answers lost with their session'] += int(fields[2])
                self.trace('the server forgot the session of key %s with %s answers' % (fields[1], fields[2]))
            elif fields[0] == 'events':
                for field in fields[1:]:
                    kind, count = field.split('=')
                    self.events[kind] += int(count)
            elif fields[0] != 'kept':
                self.violation('fake server', line.decode())

    # ---------------------------------------------------------------- what Telegram does
    async def create_events(self):
        while not self.run.is_stopping:
            await asyncio.sleep(self.random.expovariate(self.o['events']))
            if self.telegram.is_ready and not self.run.is_stopping:  # nobody waits for an update created after the end
                self.telegram.create_event()

    async def create_faults(self):
        rates = {name: self.o[name] for name in ('closes', 'forgets', 'old')}
        while not self.run.is_stopping:
            await asyncio.sleep(self.fault_random.expovariate(sum(rates.values())))
            if time.time() > self.telegram.force_time:  # each fault happens at least once
                for name, stat in (('forgets', 'forgotten sessions'), ('old', 'old updates')):
                    # tried often, because it isn't always possible
                    rates[name] = self.o[name] if self.telegram.stats[stat] else 10 * self.o['closes']
            keys = sorted(self.telegram.receivers(), key=lambda key: key.id)
            if self.run.is_stopping or not keys or not self.telegram.is_ready:
                continue
            fault, = self.fault_random.choices(list(rates), rates.values())
            if fault == 'old':
                self.telegram.create_old_updates()
                continue
            key = self.fault_random.choice(keys)
            if not key.can_lose_connection(self.o['losses']):
                continue
            key.lost.append(time.time())
            if fault == 'forgets':
                self.write_dc('forget %d' % key.id)
            else:
                command = self.fault_random.choice(['close', 'lose'])
                self.telegram.stats['closed connections' if command == 'close' else 'lost queries'] += 1
                self.trace('%s the connection of key %d' % (command, key.id))
                self.write_dc('%s %d' % (command, key.id))

    # ---------------------------------------------------------------- the clients
    def choose_peer(self, r, kinds=('user', 'group', 'supergroup', 'channel')):
        weights = {'user': 6, 'group': 1, 'supergroup': 2, 'channel': 1}
        kind, = r.choices(kinds, [weights[kind] for kind in kinds])
        return self.telegram.new_peer(kind) if r.random() < self.o['unknown'] else self.telegram.known_peer(kind, r)

    def create_request(self, r):
        name, = r.choices(list(self.REQUESTS), self.REQUESTS.values())
        return getattr(self, 'request_' + name)(r)

    REQUESTS = {'sendMessage': 30, 'sendPhoto': 10, 'sendVideo': 18, 'sendMediaGroup': 7, 'forwardMessage': 3,
                'copyMessage': 3, 'edit': 7, 'deleteMessage': 4, 'answerCallbackQuery': 10, 'getChat': 8,
                'getChatMember': 4, 'getChatAdministrators': 3, 'getChatMemberCount': 3, 'sendChatAction': 6,
                'setMessageReaction': 2, 'getUserProfilePhotos': 2, 'setMyCommands': 1, 'missing': 3}

    def new_text(self):
        self.request_count += 1
        return 'r%d.%d' % (self.index, self.request_count)

    def send_request(self, method, peer, params, texts, files=None):
        """A request, which sends the messages with the texts to the chat."""
        return Request(method, dict(params, chat_id=peer.chat_id), lambda request, answer: self.check_send(
            request, answer, peer, texts), files, [(peer.chat_id, texts[0])])

    def request_sendMessage(self, r):
        text = self.new_text()
        return self.send_request('sendMessage', self.choose_peer(r), {'text': text}, [text])

    def create_file(self, r, text):
        """A new file; the server delays the uploads of files of more than 100000 bytes and the same size, unless it
        runs with --local."""
        data = r.randbytes(r.choice([120000, 120000, r.randrange(1000, 100000)]))
        self.telegram.uploads[text] = zlib.crc32(data)
        return data

    def request_sendPhoto(self, r):
        text = self.new_text()
        params, files = {'caption': text, 'photo': 'http://203.0.113.10/%s.jpg' % text}, None
        if r.random() < 0.4:
            del params['photo']
            files = {'photo': ('photo.jpg', self.create_file(r, text))}
        return self.send_request('sendPhoto', self.choose_peer(r), params, [text], files)

    def request_sendVideo(self, r):
        text = self.new_text()
        params, files = {'caption': text, 'video': 'http://203.0.113.10/%s.mp4' % text}, None
        if r.random() < 0.3:
            del params['video']
            files = {'video': ('video.mp4', self.create_file(r, text))}
        elif self.run.file_ids[self.index] and r.random() < 0.4:
            params['video'] = r.choice(self.run.file_ids[self.index][-50:])
        return self.send_request('sendVideo', self.choose_peer(r), params, [text], files)

    def request_sendMediaGroup(self, r):
        text = self.new_text()
        media, texts, files = [], [], {}
        for i in range(r.randrange(2, 6)):
            kind = r.choice(['photo', 'video'])
            texts.append('%s.%d' % (text, i))
            media.append({'type': kind, 'caption': texts[-1], 'media': 'http://203.0.113.10/%s' % texts[-1]})
            if r.random() < 0.3:
                files['file%d' % i] = ('%s.%s' % (kind, 'jpg' if kind == 'photo' else 'mp4'),
                                       self.create_file(r, texts[-1]))
                media[-1]['media'] = 'attach://file%d' % i
        return self.send_request('sendMediaGroup', self.choose_peer(r), {'media': media}, texts, files)

    def choose_message(self, r):
        """A message of a user, which the bot received."""
        for _ in range(5):
            if not self.received:
                return None
            update = self.received[-r.randrange(1, min(len(self.received), 300) + 1)][1]
            if update.kind == 'message' and update.message['_'] == 'message' and \
                    update.message['id'] in update.box.messages:
                return update
        return None

    def request_forwardMessage(self, r, method='forwardMessage'):
        update = self.choose_message(r)
        if update is None:
            return None
        peer = self.choose_peer(r, ['user', 'supergroup'])
        return Request(method, {'chat_id': peer.chat_id, 'from_chat_id': update.peer.chat_id,
                                'message_id': update.message['id']},
                       lambda request, answer: self.check_copy(request, answer, peer, update),
                       None, [(peer.chat_id, update.message['message'])])

    def request_copyMessage(self, r):
        return self.request_forwardMessage(r, 'copyMessage')

    def pop_sent(self, r):
        """A message of the bot, which only this request changes."""
        sends = self.run.editable[self.index]
        while sends:
            return sends.pop(r.randrange(len(sends)))
        return None

    def request_edit(self, r):
        sent = self.pop_sent(r)
        if sent is None:
            return None
        peer, message_id, is_text = sent
        text = 'e' + self.new_text()
        method, field = ('editMessageText', 'text') if is_text else ('editMessageCaption', 'caption')

        def check(_, answer):
            if answer.get('error_code') == 400 and 'message is not modified' in answer['description'] and \
                    (peer, message_id) in self.telegram.repeated_edits:
                self.limits['edits answered with an error, because their first answer was lost with its session'] += 1
                return None
            if answer['ok'] and text_of(answer['result']) == self.telegram.edited_twice.get((peer, message_id)):
                self.limits['edits answered with the former text, because the message was edited twice in a second'] += 1
                return None
            if not answer['ok'] or (text_of(answer['result']), answer['result']['message_id'],
                                    answer['result']['chat']['id']) != (text, message_id, peer.chat_id):
                return 'the message must have the new text'
            if self.telegram.box_of(peer).messages[message_id]['message'] != text:
                return "the message at Telegram doesn't have the text"
            self.run.editable[self.index].append(sent)
            return None
        return Request(method, {'chat_id': peer.chat_id, 'message_id': message_id, field: text}, check)

    def request_deleteMessage(self, r):
        sent = self.pop_sent(r)
        if sent is None:
            return None
        peer, message_id, _ = sent

        def check(_, answer):
            if not answer['ok'] or message_id in self.telegram.box_of(peer).messages:
                return 'the message must be deleted'
            return None
        return Request('deleteMessage', {'chat_id': peer.chat_id, 'message_id': message_id}, check)

    @staticmethod
    def check_true(_, answer):
        return None if answer == {'ok': True, 'result': True} else 'the answer must be true'

    def request_answerCallbackQuery(self, _):
        if not self.unanswered_callbacks:
            return None
        return Request('answerCallbackQuery', {'callback_query_id': self.unanswered_callbacks.pop(0)}, self.check_true)

    def request_sendChatAction(self, r, peer=None):
        peer = peer or self.choose_peer(r)
        return Request('sendChatAction', {'chat_id': peer.chat_id, 'action': 'typing'}, self.check_true)

    def request_setMyCommands(self, r):
        commands = [{'command': 'c%d' % r.randrange(1000), 'description': 'command'}]
        return Request('setMyCommands', {'commands': commands}, self.check_true)

    def request_setMessageReaction(self, r):
        update = self.choose_message(r)
        if update is None:
            return None

        def check(_, answer):
            if answer.get('error_code') == 400 and update.message['id'] not in update.box.messages:
                return None  # deleted meanwhile
            return self.check_true(None, answer)
        return Request('setMessageReaction', {
            'chat_id': update.peer.chat_id, 'message_id': update.message['id'],
            'reaction': [{'type': 'emoji', 'emoji': '\U0001f44d'}]}, check)

    def request_getUserProfilePhotos(self, r):
        peer = self.choose_peer(r, ['user'])
        return Request('getUserProfilePhotos', {'user_id': peer.id}, lambda _, answer: None if answer == {
            'ok': True, 'result': {'total_count': 0, 'photos': []}} else 'the user has no photos')

    def check_chat(self, chat, peer, since):
        """The name of a chat in an answer or in an update."""
        if chat['id'] != peer.chat_id:
            return 'the chat must be %d' % peer.chat_id
        if peer.kind == 'user':
            is_right = chat['first_name'] == self.telegram.user_name(peer.id)
        else:
            # the title can be a former one, if the bot didn't hear of the new one yet
            is_right = chat['title'] in self.telegram.titles_since(peer, since)
        return None if is_right and chat['type'] == {'user': 'private'}.get(peer.kind, peer.kind) else 'wrong chat'

    def request_getChat(self, r, peer=None):
        peer = peer or self.choose_peer(r)
        since = time.time() - self.o['forgotten']

        def check(_, answer):
            if not answer['ok']:
                return 'the chat exists'
            about = answer['result'].get('bio' if peer.kind == 'user' else 'description')
            return self.check_chat(answer['result'], peer, since) or \
                (None if about == 'About %d' % peer.id else 'wrong description')
        return Request('getChat', {'chat_id': peer.chat_id}, check)

    def request_getChatMember(self, r):
        peer = self.choose_peer(r, ['supergroup'])
        user_id = self.telegram.known_peer('user', r).id
        return Request('getChatMember', {'chat_id': peer.chat_id, 'user_id': user_id}, lambda _, answer: None if
                       answer['ok'] and answer['result']['status'] == 'member' and
                       answer['result']['user']['first_name'] == self.telegram.user_name(user_id) else 'wrong member')

    def request_getChatAdministrators(self, r):
        peer = self.choose_peer(r, ['group', 'supergroup'])
        return Request('getChatAdministrators', {'chat_id': peer.chat_id}, lambda _, answer: None if answer['ok'] and [
            (member['status'], member['user']['id'], member['user']['first_name']) for member in answer['result']] == [
                ('creator', world_telegram.CREATOR, self.telegram.user_name(world_telegram.CREATOR))] else
                       'wrong administrators')

    def request_getChatMemberCount(self, r):
        peer = self.choose_peer(r, ['group', 'supergroup', 'channel'])
        return Request('getChatMemberCount', {'chat_id': peer.chat_id}, lambda _, answer: None if answer == {
            'ok': True, 'result': self.telegram.members_count(peer)} else 'wrong number')

    def request_missing(self, r):
        """A request about a chat, which doesn't exist."""
        peer = self.telegram.missing_peer(r.choice(['user', 'group', 'supergroup', 'channel']), r)
        method = r.choice(['sendMessage', 'sendChatAction', 'getChat'])
        params = {'sendMessage': {'text': 'nobody'}, 'sendChatAction': {'action': 'typing'}, 'getChat': {}}[method]
        return Request(method, dict(params, chat_id=peer.chat_id), lambda _, answer: None if
                       answer.get('error_code') == 400 and 'not found' in answer['description'] else
                       "the chat doesn't exist")

    # ---------------------------------------------------------------- the answers of sends
    def find_sends(self, request):
        return [send for key in request.send_keys for send in self.telegram.sends_by_text.get(key, ())
                if not send.is_claimed and send.start >= request.start]

    def check_send(self, request, answer, peer, texts):
        sends = self.find_sends(request)
        if len(sends) > 1:
            return 'the message was sent %d times' % len(sends)
        if not answer['ok']:
            return self.check_send_error(request, answer, sends)
        if not sends or sends[0].updates is None:
            return 'nothing was sent'
        messages = answer['result'] if isinstance(answer['result'], list) else [answer['result']]
        updates = sends[0].updates
        if [message['message_id'] for message in messages] != [update.message['id'] for update in updates]:
            # the messages of an album are answered in the order, in which TDLib confirms them (vanilla): those, which a
            # difference or a repair returned, while the query had no answer yet, come first
            order = {update.message['id']: min(update.returned or float('inf'), update.repaired or float('inf'))
                     for update in updates}
            updates = sorted(updates, key=lambda update: order[update.message['id']])
            if min(order.values()) == float('inf') or \
                    [message['message_id'] for message in messages] != [update.message['id'] for update in updates]:
                return 'the messages are %s' % [update.message['id'] for update in sends[0].updates]
            texts = [texts[sends[0].updates.index(update)] for update in updates]
            self.limits['albums in another order, because a difference returned a part of them before the answer'] += 1
        if [text_of(message) for message in messages] != texts:
            return 'the texts are %s' % texts
        for message, update in zip(messages, updates):
            media = update.message.get('media')
            kind = None if media is None else 'photo' if 'Photo' in media['_'] else 'video'
            if kind is not None and kind not in message:
                return 'the message must have a ' + kind
            if kind == 'video':
                self.run.file_ids[self.index].append(message['video']['file_id'])
            if message['chat']['id'] != peer.chat_id or self.check_chat(message['chat'], peer,
                                                                         request.start - self.o['forgotten']):
                return 'the chat is %s' % peer.chat_id
        if len(messages) > 1 and len({message.get('media_group_id') for message in messages}) != 1:
            return 'the messages must be one album'
        self.claim(sends[0])
        for message in messages[1:] if len(messages) > 1 else messages:
            # the first message of an album stays for the callback queries
            self.run.editable[self.index].append((peer, message['message_id'], 'text' in message))
        return None

    def claim(self, send):
        send.is_claimed = True
        self.claimed.append(send)

    def inherited_pause(self, request, send):
        """The longest pause, which a send can get from the earlier ones: TDLib keeps the order of the messages to a
        chat, and when a query ends after a pause, it adds the pause to the total one of all queries of the same method,
        which wait behind it (vanilla, SequenceDispatcher.cpp)."""
        return sum(other.retry_time for other in set(self.telegram.sends.values())
                   if other is not send and other.peer.chat_id in {chat_id for chat_id, _ in request.send_keys} and
                   (send is None or other.method == send.method and other.start <= send.start) and
                   (other.end is None or other.end >= request.start))

    def check_send_error(self, request, answer, sends):
        send = sends[0] if sends else None
        if send is not None and send.refusal is not None and answer['error_code'] == send.refusal[0]:
            return None
        if send is not None and send.is_given_up and answer['error_code'] == 429:
            send.is_claimed = True
            self.limits['sends failed with 429 after the pauses of vanilla TDLib'] += 1
            return None
        pause = (send.retry_time if send else 0) + self.inherited_pause(request, send)
        if answer['error_code'] == 429 and pause > 8:
            if send is not None:
                send.is_claimed = send.is_given_up = True
            self.limits['sends failed with 429 also after the pauses of earlier sends (vanilla TDLib)'] += 1
            return None
        return 'Telegram refused nothing: %s' % ([text for _, text in send.errors] if send else 'no query')

    def check_copy(self, request, answer, peer, update):
        # the user could change the message, before Telegram copied it
        request.send_keys = [(peer.chat_id, text) for text in {update.text, update.message['message']}]
        if answer['ok']:
            message_id = answer['result']['message_id']
            created = self.telegram.box_of(peer).new_messages.get(message_id)
            if created is None or created.send is None or created.send.is_claimed or \
                    (peer.chat_id, created.text) not in request.send_keys:
                return 'another message'
            self.claim(created.send)
            return None
        if answer['error_code'] == 400 and update.message['id'] not in update.box.messages:
            return None  # deleted meanwhile
        return self.check_send_error(request, answer, self.find_sends(request))

    # ---------------------------------------------------------------- requests
    async def run_client(self, number):
        r = random.Random(self.run.seed * 100000 + self.index * 1000 + number)
        http = HttpClient(self.run.server.api_port, self.token)
        while not self.run.is_stopping:
            await asyncio.sleep(r.expovariate(1 / self.o['think']))
            if self.run.is_stopping:
                return
            request = self.create_request(r)
            if request is not None:
                await self.make_request(http, request)

    async def run_burst(self, handover):
        """Requests about chats, which TDLib doesn't know, are on their way at every step of the handover up to its cut.
        """
        r = random.Random(self.run.seed * 100000 + self.index * 1000 + 500 + len(self.handovers))
        for _ in range(self.o['burst']):
            if self.run.is_stopping or handover['cut'] is not None:
                return
            peer = self.telegram.new_peer(r.choice(['user', 'group', 'supergroup', 'channel']))
            text = self.new_text()
            method = r.choice(['sendMessage', 'sendChatAction', 'getChat', 'sendPhoto'])
            if method == 'sendMessage':
                request = self.send_request(method, peer, {'text': text}, [text])
            elif method == 'sendPhoto':
                request = self.send_request(method, peer, {'caption': text}, [text],
                                            {'photo': ('photo.jpg', self.create_file(r, text))})
            else:
                request = getattr(self, 'request_' + method)(r, peer)
            self.run.create_task(self.make_request(HttpClient(self.run.server.api_port, self.token), request))
            await asyncio.sleep(r.expovariate(1 / (0.3 * self.o['rtt'])))

    async def make_request(self, http, request):
        self.request_count += 1
        number = self.request_count
        request.start = time.time()
        self.active[number] = request
        self.log_request('> %d %s' % (number, request))
        try:
            answer = await http.call(request.method, request.params, request.files)
        except (OSError, EOFError, AssertionError) as e:
            self.active.pop(number)
            if not self.run.is_dead():
                self.violation('no answer', '%s: %r' % (request, e))
            http.close()
            return
        now = time.time()
        self.active.pop(number)
        self.log_request('< %d %s' % (number, json.dumps(answer)))
        self.latencies.append(now - request.start)
        answered = [send.answer_time for send in self.find_sends(request) if send.answer_time is not None]
        if answered:
            self.max_answer_time = max(self.max_answer_time, now - max(answered))
        self.answers[(request.method, answer.get('error_code', 200), re.sub(r'\d+', 'N', answer.get(
            'description', ''))[:80])] += 1
        try:
            problem = request.check(request, answer)
        except (KeyError, TypeError, IndexError, AttributeError) as e:
            problem = 'the check failed: %r' % e
        if problem is not None:
            self.violation('wrong answer', '%s was answered with %s: %s' % (request, json.dumps(answer)[:500], problem))

    def check_active(self):
        """Reports requests, which are forgotten; returns whether there are others."""
        now, count = time.time(), 0
        for request in self.active.values():
            answered = [send for send in self.find_sends(request) if send.answer_time is not None]
            if answered:
                is_forgotten = now - answered[0].answer_time > self.o['forgotten']
                text = 'the messages %s were created, and Telegram answered %.1f s ago; its errors: %s' % (
                    [update.message['id'] for update in answered[0].updates], now - answered[0].answer_time,
                    [error for _, error in answered[0].errors])
            else:
                sends = self.find_sends(request)
                is_forgotten = now - request.start > 6 * self.o['forgotten'] + 5 * self.o['timeout'] and not \
                    any(send.task is not None for send in sends)
                text = 'Telegram works on nothing for it; its errors: %s' % [error for send in sends for _, error in
                                                                             send.errors]
            if is_forgotten and not request.is_reported:
                request.is_reported = True
                self.violation('request without an answer', '%s has no answer for %.1f s: %s' % (
                    request, now - request.start, text))
            count += not is_forgotten
        return count > 0

    # ---------------------------------------------------------------- updates
    async def poll(self):
        http, offset = HttpClient(self.run.server.api_port, self.token), 0
        while not self.run.is_ended:
            # the server itself takes 3 seconds instead of a lesser timeout, if the bot asks again and again
            timeout = self.random.choice([3, self.o['poll_timeout']])
            start, stalled = time.time(), self.run.stalled
            try:
                answer = await http.call('getUpdates', {'offset': offset, 'timeout': timeout, 'limit': 100})
            except (OSError, EOFError, AssertionError) as e:
                if not self.run.is_dead() and not self.run.is_ended:
                    self.violation('no answer', 'getUpdates: %r' % e)
                return
            if self.run.is_ended:
                return  # the server is being stopped
            delay = time.time() - start - timeout - (self.run.stalled - stalled)
            self.max_poll_delay = max(self.max_poll_delay, delay)
            if delay > self.o['poll_bound']:
                self.violation('late getUpdates', 'getUpdates with the timeout %d was answered after %.1f s' % (
                    timeout, delay + timeout))
            if not answer['ok']:
                self.violation('wrong answer', 'getUpdates was answered with %s' % answer)
                await asyncio.sleep(0.2)
                continue
            for update in answer['result']:
                if self.last_update_id is not None and update['update_id'] != self.last_update_id + 1:
                    self.violation('update_id', 'update_id %d after %d' % (update['update_id'], self.last_update_id))
                self.last_update_id = update['update_id']
                offset = update['update_id'] + 1
                self.on_update(update)

    async def on_webhook(self, reader, writer):
        """The webhook of the bot; it sometimes fails, and the server must send the update again then."""
        r = self.webhook_random  # one for all connections, so that a connection after a failed one doesn't fail too
        try:
            while True:
                head = (await reader.readuntil(b'\r\n\r\n')).decode()
                size = int(re.search(r'(?i)\r\ncontent-length: (\d+)', head).group(1))
                update = json.loads(await reader.readexactly(size))
                value = 1 if self.run.is_stopping else r.random()
                if value < 0.01:
                    self.telegram.stats['failures of the webhook'] += 1
                    if value < 0.005:
                        writer.close()
                        return
                    writer.write(b'HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n')
                    continue
                if value < 0.05:
                    await asyncio.sleep(r.uniform(0, 1))
                if update['update_id'] in self.received_ids:
                    self.violation('update_id', 'the webhook got update_id %d again' % update['update_id'])
                self.on_update(update)
                writer.write(b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n')
        except (OSError, EOFError):
            writer.close()

    @staticmethod
    def get_identity(update):
        field, value = [(field, value) for field, value in update.items() if field != 'update_id'][0]
        if field == 'callback_query':
            return (field, int(value['id'])), value['message']['chat'], value['data'], value['from']
        if field == 'my_chat_member':
            return (field, value['chat']['id'], value['date']), value['chat'], None, value['from']
        identity = (field, value['chat']['id'], value['message_id'])
        if field.startswith('edited_'):
            identity += (value.get('edit_date'),)
        return identity, value['chat'], text_of(value), value.get('from')

    def get_edit_of_copy(self, event, update):
        """The edit, which came as the message instead of as edited_message: the second instance of a handover received a
        message of a supergroup or channel only after the user edited it (RESTARTS.md, "Limits")."""
        value = update.get(event.kind)
        if event.kind not in ('message', 'channel_post') or not event.delivered or event.box is self.telegram.common or \
                self.handover is None and not any(time.time() < handover['close'] + 1 for handover in self.handovers):
            return None
        return self.telegram.by_identity.get(('edited_%s' % event.kind, value['chat']['id'], value['message_id'],
                                              value.get('edit_date')))

    def on_update(self, update):
        now = time.time()
        self.log_request('update %s' % json.dumps(update))
        identity, chat, text, user = self.get_identity(update)
        event = self.telegram.by_identity.get(identity)
        self.received_ids[update['update_id']] = identity
        if event is None:
            return self.violation('unexpected update', json.dumps(update)[:500])
        edit = self.get_edit_of_copy(event, update)
        if edit is not None:
            self.limits['edits in a supergroup or channel, which came as the message again in a handover'] += 1
            identity, event = edit.identity, edit
        event.delivered.append(now)
        self.received.append((update['update_id'], event, now))
        if len(event.delivered) > 1:
            self.violation('repeated update', '%s was delivered %d times: %s' % (
                identity, len(event.delivered), ['%.3f' % t for t in event.delivered]))
        if event.kind == 'callback_query':
            self.unanswered_callbacks.append(update['callback_query']['id'])
        problem = self.check_chat(chat, event.peer, event.time - self.o['forgotten'])
        if problem is None and text != event.text and not (event.message is not None and
                                                           text == event.message.get('message')):
            problem = 'the text must be %s' % event.text
        if problem is None and user is not None and user['first_name'] != self.telegram.user_name(event.user):
            problem = 'the user must be %s' % event.user
        if problem is None and event.kind == 'callback_query' and \
                update['callback_query']['message']['message_id'] != event.tl['msg_id']:
            problem = 'the message must be %d' % event.tl['msg_id']
        if problem is not None:
            self.violation('wrong update', '%s: %s' % (json.dumps(update)[:500], problem))
        return None

    def missing_updates(self):
        return [event for event in self.telegram.by_identity.values() if not event.delivered]

    def is_gap_unknown(self, event):
        """Whether nothing, which came later in the supergroup or channel, shows TDLib, that it misses the update."""
        box = event.box
        return box is not self.telegram.common and (box.first is event or not any(
            later.delivered or later.send is not None for later in box.log[box.after(event.pts):]))

    def is_first_for_next_instance(self, event, came):
        """Whether the update is the first one, which the bot received in the supergroup or channel, and the old
        instance of a handover learned the PTS there from the answer to a send. The next instance has the database from
        before the answer, so it takes the PTS from the update, as TDLib always does with the first one of a channel."""
        first = event.box.first
        return event.box is not self.telegram.common and first is not None and first.send is not None and \
            not any(earlier.box is event.box and now < came for _, earlier, now in self.received) and \
            any(handover['start'] < (first.send.answer_time or 0) < handover['close'] for handover in self.handovers)

    def check_updates(self):
        """The updates, which the bot didn't get, and the order of the messages in the chats, at the end."""
        for event in self.missing_updates():
            key = event.key
            text = '%s with PTS %s, created at %.3f' % (event.identity, event.pts, event.time)
            is_acked = self.states.get(event.number)
            if key is not None:
                text += ', assigned to key %d%s' % (key.id, '' if key.replaced is None else
                                                    ' %.3f s after its replacement' % (event.time - key.replaced))
            text += (', sent at %.3f' % event.sent_time if event.sent else ', not sent') + \
                    (', acknowledged' if is_acked else ', not acknowledged') + ''.join(
                        ', %s at %.3f' % (what, value) for what, value in (
                            ('left out of a difference', event.omitted), ('returned by a difference', event.returned),
                            ('returned by a repair', event.repaired)) if value is not None) + \
                    (', in a container with seq %d, passed in %s' % (event.seq, event.seq_passed) if event.seq else '')
            is_returned = event.returned is not None or event.repaired is not None
            if key is not None and key.replaced is not None and key.requests < 2 and not is_returned and \
                    (not is_acked or event.time > key.replaced) and \
                    (event.box is None or event.omitted is not None or self.is_gap_unknown(event)):
                self.limits['updates lost in the window at the replacement of a key'] += 1
                self.trace('LIMIT ' + text)
            elif event.seq_passed is not None and (event.seq_passed == 'normal' or not any(
                    handover['start'] < event.sent_time < handover['close'] for handover in self.handovers)):
                self.limits['callback queries lost behind a jump of the seq in normal work'] += 1
                self.trace('LIMIT ' + text)
            elif event.is_never_sent and not is_returned:
                self.limits['old updates lost, which the server never sent before'] += 1
                self.trace('LIMIT ' + text)
            else:
                self.violation('lost update', text)
        last = {}  # chat -> the message with the greatest identifier
        for update_id, event, now in self.received:
            if event.kind not in ('message', 'channel_post'):
                continue
            message_id = event.message['id']
            previous = last.get(event.peer)
            if previous is None or previous[0] < message_id:
                last[event.peer] = (message_id, now, event)
            elif event.omitted is not None and event.omitted < now or event.is_old:
                self.limits['messages out of their order, because Telegram left them out of a difference'] += 1
            elif any(handover['start'] < now and previous[1] < handover['close'] + 1 for handover in self.handovers):
                self.limits['messages out of their order in a handover'] += 1
            elif self.is_first_for_next_instance(previous[2], previous[1]):
                self.limits['messages out of their order, because the next instance did not know the PTS'] += 1
            else:
                self.violation('order', '%s, created at %.3f, came at %.3f (update_id %d) after message %d, created at '
                               '%.3f, which came at %.3f' % (event.identity, event.time, now, update_id, previous[0],
                                                             previous[2].time, previous[1]))
        ids = sorted(self.received_ids)
        if ids and ids != list(range(ids[0], ids[0] + len(ids))):
            self.violation('update_id', 'the identifiers of the updates have gaps')

    def check_sends(self):
        for send in set(self.telegram.sends.values()):
            if send.updates is None or send.is_claimed and not send.is_given_up:
                continue
            if send.is_given_up:
                self.limits['messages, whose send failed with 429 (vanilla TDLib)'] += 1
            elif not any(send in self.find_sends(request) for request in self.active.values()):
                self.violation('wrong answer', 'the messages %s in %d were created, but no request got them' % (
                    [update.message['id'] for update in send.updates], send.peer.chat_id))

    # ---------------------------------------------------------------- handovers
    def on_log_line(self, line, now):
        """A line of the log of the server about a restart of the bot."""
        if 'Start graceful restart of TDLib instance of bot' in line:
            self.handover = {'start': now, 'pause': now, 'cut': None, 'close': None, 'reason': line.rsplit(
                'because of ', 1)[1]}
            self.telegram.is_handover = True
            self.run.create_task(self.run_burst(self.handover))
        elif 'Receive the update state with PTS ' in line:
            self.telegram.is_ready = True
        elif self.handover is None:
            return
        elif 'Start graceful restart of TDLib instance after' in line:
            self.handover['pause'] = now
        elif 'Hand over bot' in line:
            self.handover['cut'] = now
        elif 'Previous TDLib instance of bot' in line:
            self.handover['close'] = now
            self.handovers.append(self.handover)
            self.end_handover(now)
        elif 'Cancel graceful restart' in line:
            self.cancels[re.sub(r'[\d.]+', 'N', line.split(': ', 1)[-1])] += 1
            self.end_handover(now)
        elif 'Failed to restart TDLib instance' in line:
            self.end_handover(now)

    def end_handover(self, now):
        self.instance_start = now
        self.handover = None
        self.telegram.is_handover = False

    async def restart(self):
        """Restarts the bot again and again, by request or by the memory limit."""
        r = random.Random(self.run.seed * 100 + self.index * 10 + 5)
        await asyncio.sleep(r.uniform(0, self.o['pause']))
        while not self.run.is_stopping:
            count = len(self.handovers) + sum(self.cancels.values())
            is_overdue = time.time() > self.telegram.force_time and self.o['calm'] > 0 and not any(
                handover['reason'] == 'bot memory limit' for bot in self.run.bots for handover in bot.handovers)
            if is_overdue or r.random() < self.o['calm']:
                await asyncio.sleep(self.o['min_uptime'] + 8)
            else:
                await asyncio.sleep(r.expovariate(1 / self.o['pause']))
            if self.run.is_stopping:
                return
            if self.handover is None and count == len(self.handovers) + sum(self.cancels.values()):
                self.run.is_restart_requested = True
                await self.run.request_restart(self.id)
                while self.handover is None and count == len(self.handovers) + sum(self.cancels.values()) and \
                        not self.run.is_stopping:
                    await asyncio.sleep(0.02)
                self.run.is_restart_requested = False
            while self.handover is not None and not self.run.is_ended:
                await asyncio.sleep(0.02)


class Run:
    """One seed."""

    def __init__(self, build_dir, server_binary, mode, seed, length, options, logs):
        self.build_dir = build_dir
        self.server_binary = server_binary
        self.mode = mode
        self.seed = seed
        self.length = length  # seconds of the clock of the run
        self.logs = logs
        r = random.Random(seed)
        self.o = dict(STORM if mode == 'storm' else DAY)
        self.o['omit'] = r.choice([0.5, 0.9, 1.0])
        self.o['unanswered'] = r.choice([0.0, 0.5, 1.0])
        if mode == 'storm' and seed % 4 == 0:
            # as in production: the main session #0 is busy for up to 20 seconds, before it can be handed over
            self.o['timeout'], self.o['long_work'] = 20.0, 0.03
        if mode == 'day':  # a short run has some handovers too
            self.o['pause'] = min(self.o['pause'], length / 5)
            self.o['min_uptime'] = min(self.o['min_uptime'], int(length / 4))
        self.o.update(options)
        self.is_local = seed % 2 == 1
        self.work = tempfile.mkdtemp(prefix='telegram-bot-api-world-%s-%d-' % (mode, seed))
        self.clock = Clock(os.environ['WORLD_CLOCK']) if 'WORLD_CLOCK' in os.environ else None
        self.scheme = Scheme(os.path.join(SCHEME, 'telegram_api.tl'))
        self.violations = collections.Counter()
        self.is_stopping = self.is_ended = False
        self.is_restart_requested = False
        self.file_ids = [[], []]
        self.editable = [[], []]
        self.tasks = set()
        self.log_counts = collections.Counter()
        self.log_position = 0
        self.log_tail = b''
        self.lag = 0.0  # seconds of the machine
        self.stalled = 0.0  # seconds of the run, in which the machine had no time for this process
        self.server = None
        self.bots = []

    def violation(self, kind, text):
        self.violations[kind] += 1
        if self.violations[kind] <= 5:
            print('VIOLATION at %.3f: %s: %s' % (time.time(), kind, text), flush=True)

    def create_task(self, coroutine):
        task = asyncio.ensure_future(coroutine)
        self.tasks.add(task)
        task.add_done_callback(self.on_task_done)
        return task

    def on_task_done(self, task):
        self.tasks.discard(task)
        if not task.cancelled() and task.exception() is not None:
            self.violation('test', ''.join(traceback.format_exception(task.exception()))[-1500:])

    def is_dead(self):
        return self.server.proc.poll() is not None

    async def request_restart(self, bot_id):
        reader, writer = await asyncio.open_connection('127.0.0.1', self.server.stat_port)
        writer.write(('GET /?restart=%d HTTP/1.1\r\nHost: world\r\nConnection: close\r\n'
                      'Authorization: Bearer %s\r\n\r\n' % (bot_id, self.server.stat_token)).encode())
        answer = await reader.read(12)
        assert answer == b'HTTP/1.1 200' or self.is_dead(), answer
        writer.close()

    # ---------------------------------------------------------------- the log of the server
    LINE = re.compile(r'^\[ ?(-?\d+)\]\[t ?\d+\]\[([\d.]+)\]')

    def read_log(self):
        with open(os.path.join(self.work, 'log.txt'), 'rb') as f:
            f.seek(self.log_position)
            data = f.read()
        self.log_position += len(data)
        lines = (self.log_tail + data).split(b'\n')
        self.log_tail = lines.pop()
        for line in lines:
            line = line.decode(errors='replace')
            match = self.LINE.match(line)
            level, now = (int(match.group(1)), float(match.group(2))) if match else (2, time.time())
            for bot in self.bots:
                if 'of bot %d' % bot.id in line or 'over bot %d ' % bot.id in line or '[#%d.' % bot.id in line:
                    bot.on_log_line(line.split('\t', 1)[-1], now)
            text = line.split('\t', 1)[-1]
            is_wrong = level <= 1 or any(x in line for x in FORBIDDEN_LINES)
            if is_wrong and not any(allowed in line for allowed in ALLOWED_ERRORS[self.mode]):
                self.violation('log', line[:500])
            if 'Successfully get missing server message' in text:
                self.violation('restored send', 'TDLib dropped the answer and asked for the message by its number: ' +
                               line[:300])
            for what in ('Confirm the send of', 'Skip too old pushed', 'Skip repeated',
                         'was created anew by the server', 'Give up continued session_id', "Don't continue session_id",
                         'Deliver skipped', 'earlier skipped pushes', SENT_TWICE):
                if what in text:
                    self.log_counts[what] += 1

    def control_clock(self, lag):
        """The clock is slow, while a handover runs or the memory limit can start one, and during a key exchange, because
        the limits of their steps are times. It is slower too on a busy machine, where a step of this process comes
        late."""
        if self.clock is None:
            return
        self.lag += 0.05 * (lag - self.lag)
        speed = self.o['speed'] / max(1.0, self.lag / 0.001)
        is_slow = self.is_restart_requested or any(
            bot.handover is not None or bot.exchange_count > 0 or bot.instance_start is not None and
            time.time() > bot.instance_start + self.o['min_uptime'] - 5 for bot in self.bots)
        self.clock.set_speed(min(speed, self.o['handover_speed']) if is_slow else speed)

    async def watch(self):
        step = 0
        while not self.is_ended and not self.is_dead():
            speed, start = self.clock.get_speed() if self.clock else 1, time.time()
            await asyncio.sleep(0.005 * speed)
            lag = time.time() - start - 0.005 * speed
            if lag > 0.02 * speed:
                self.stalled += lag
            self.control_clock(lag / speed)
            self.read_log()
            step += 1
            if self.clock is not None and step % 2 == 0:
                for bot in self.bots:
                    bot.write_dc('exchanges')
            if step % 20 == 0:
                for bot in self.bots:
                    bot.telegram.check_keys()
                    bot.check_active()

    # ---------------------------------------------------------------- the run
    async def execute(self):
        loop = asyncio.get_event_loop()
        for index, (token, bot_id) in enumerate(BOTS):
            bot = Bot(self, index, token, bot_id)
            self.bots.append(bot)
            await bot.start_dc()
        with open(os.path.join(self.work, 'telegram-rsa.pem.pub')) as f:
            public_key = f.read()
        env = {'LD_PRELOAD': os.path.join(self.build_dir, 'librestart-test-world-preload.so'),
               'WORLD_RSA_PUBLIC_KEY': public_key, 'WORLD_DISK_MS': str(self.o['disk']),
               'WORLD_NET_MS': str(self.o['net'])}
        self.server = testlib.Server(self.server_binary, self.work, [
            '--tdlib-restart-hot-handover', '--tdlib-restart-cooldown-seconds=0',
            '--tdlib-restart-bot-memory-limit-mib=1', '--tdlib-restart-min-uptime-seconds=%d' % self.o['min_uptime']],
                                     env=env, local=self.is_local)
        for bot in self.bots:
            self.create_task(bot.read_dc())
        await loop.run_in_executor(None, self.server.start)
        for bot in self.bots:
            answer = await HttpClient(self.server.api_port, bot.token).call('getMe', {})
            assert answer['ok'], answer
            bot.instance_start = time.time()
        self.create_task(self.watch())
        while not all(bot.telegram.is_ready for bot in self.bots):
            await asyncio.sleep(0.05)
        start = time.time()
        for bot in self.bots:
            bot.telegram.force_time = start + self.length / 2
            if bot.has_webhook:
                webhook = await asyncio.start_server(bot.on_webhook, '127.0.0.1', 0)
                port = webhook.sockets[0].getsockname()[1]
                answer = await HttpClient(self.server.api_port, bot.token).call(
                    'setWebhook', {'url': 'http://127.0.0.1:%d/webhook' % port})
                assert answer['ok'], answer
            else:
                self.create_task(bot.poll())
            for coroutine in [bot.create_events(), bot.create_faults(), bot.restart()] + [
                    bot.run_client(i) for i in range(self.o['clients'])]:
                self.create_task(coroutine)
        while time.time() < start + self.length and not self.is_dead():
            await asyncio.sleep(0.1)
        length = time.time() - start
        await self.finish()
        return length

    async def finish(self):
        """The clients and the faults stop, and everything, what is on its way, must arrive."""
        self.is_stopping = True
        for bot in self.bots:
            bot.telegram.is_calm = True
        # the last updates show every gap
        deadline = time.time() + 3 * self.o['forgotten'] + 5 * self.o['timeout']
        next_push = 0
        last_work = time.time()
        while time.time() < min(deadline, last_work + self.o['forgotten']) and not self.is_dead():
            if any([bot.check_active() or bot.handover is not None for bot in self.bots]):
                last_work = time.time()
            elif not any(event.seq_passed != 'normal' and not event.is_never_sent for bot in self.bots
                         for event in bot.missing_updates()):
                break
            if time.time() > next_push:
                next_push = time.time() + self.o['forgotten'] / 4
                for bot in self.bots:
                    for _ in range(self.o['sessions']):  # so every main session makes a query, as of a working bot
                        self.create_task(bot.make_request(HttpClient(self.server.api_port, bot.token),
                                                          bot.request_setMyCommands(bot.random)))
                    for kind in ('user', 'supergroup', 'channel'):
                        peer = bot.telegram.known_peer(kind, bot.random)
                        if kind == 'user' or bot.telegram.is_known_channel(bot.telegram.box_of(peer)) and \
                                bot.telegram.box_of(peer).first is not None:
                            bot.telegram.push(bot.telegram.new_message(peer, peer.id if kind != 'channel' else None,
                                                                       'last %d' % (bot.telegram.update_count + 1)))
            await asyncio.sleep(0.1)
        if self.is_dead():
            await asyncio.sleep(0.1)
            self.is_ended = True
            self.read_log()
            self.violation('crash', 'the server died with the code %s; see the first line of the level 0 in log.txt' %
                           self.server.proc.returncode)
            return
        for bot in self.bots:
            for event in bot.missing_updates():
                bot.write_dc('state %d' % event.number)
            bot.write_dc('events')
        await asyncio.sleep(1)
        self.is_ended = True
        for bot in self.bots:
            for request in bot.active.values():
                if not request.is_reported:
                    bot.violation('request without an answer', '%s has no answer for %.1f s' % (
                        request, time.time() - request.start))
            bot.check_updates()
            bot.check_sends()
            if bot.telegram.active_queries:
                bot.trace('queries without an answer: %s' % bot.telegram.active_queries)
        code = await asyncio.get_event_loop().run_in_executor(None, self.server.stop)
        self.read_log()
        if code != 0:
            self.violation('crash', 'the server exited with the code %s' % code)

    # ---------------------------------------------------------------- the report
    # what must happen in every run
    FAULTS = ('POSTPONED_TIMEOUT', 'POSTPONED_TIMEOUT after the message was created',
              'POSTPONED_TIMEOUT without a message', 'RANDOM_ID_DUPLICATE', 'FLOOD_WAIT', 'answers with pts_count 0',
              'repeated queries of sends', 'slow answers', 'closed connections', 'lost queries',
              'answers lost with their connection', 'forgotten sessions', 'old updates', 'jumps of the seq',
              'late pushes', 'updates left out of getDifference', 'repairs',
              'getDifference', 'getChannelDifference', 'renewals of a key', 'queries of albums', 'uploaded files')

    def report(self, length):
        stats, limits, answers = collections.Counter(), collections.Counter(), collections.Counter()
        for bot in self.bots:
            stats.update(bot.telegram.stats)
            limits.update(bot.limits)
            answers.update(bot.answers)
            answers.update({('all', '', ''): len(bot.latencies)})
        handovers = [handover for bot in self.bots for handover in bot.handovers]
        reasons = collections.Counter(handover['reason'] for handover in handovers)
        cancels = sum((bot.cancels for bot in self.bots), collections.Counter())

        def times(name, first, second):
            values = sorted(handover[second] - handover[first] for handover in handovers) or [0]
            return '%s %.3f / %.3f' % (name, values[len(values) // 2], values[-1])
        latencies = sorted(sum((bot.latencies for bot in self.bots), [])) or [0]
        print('%s, seed %d%s: %.0f s, %d handovers (%s)%s; median / longest: %s, %s, %s' % (
            self.mode, self.seed, ', --local, a webhook' if self.is_local else '', length, len(handovers),
            ', '.join('%s %d' % item for item in sorted(reasons.items())),
            ''.join('; %d cancelled: %s' % (count, reason) for reason, count in sorted(cancels.items())),
            times('wait', 'start', 'pause'), times('cut', 'pause', 'cut'), times('overlap', 'cut', 'close')))
        print('  %d requests, median %.3f s, longest %.1f s; answered at most %.2f s after Telegram; getUpdates late '
              'by at most %.2f s' % (answers[('all', '', '')], latencies[len(latencies) // 2], latencies[-1],
                               max(bot.max_answer_time for bot in self.bots),
                               max(bot.max_poll_delay for bot in self.bots)))
        print('  Telegram: %s' % ', '.join('%s %d' % item for item in sorted(stats.items())))
        print('  sessions: %s' % ', '.join('%s %d' % item for item in sorted(sum(
            (bot.events for bot in self.bots), collections.Counter()).items())))
        print('  log: %s' % ', '.join('%s %d' % item for item in sorted(self.log_counts.items())))
        errors = [(count, method, code, text) for (method, code, text), count in answers.items()
                  if code not in ('', 200)]
        print('  errors: %s' % '; '.join('%d %s %s %s' % item for item in sorted(errors, reverse=True)))
        print('  documented limits: %s' % (', '.join('%s %d' % item for item in sorted(limits.items())) or 'nothing'))
        if 'crash' not in self.violations:
            missing = [fault for fault in self.FAULTS if stats[fault] == 0]
            missing += [] if handovers else ['handovers']
            missing += [reason for reason in ('request', 'bot memory limit') if reasons[reason] == 0]
            if missing:
                self.violation('faults', 'these never happened: %s' % ', '.join(missing))
        ok = not self.violations
        print('  RESULT %s seed %d: %s' % (self.mode, self.seed, 'ok' if ok else ', '.join(
            '%s %d' % item for item in sorted(self.violations.items()))), flush=True)
        return ok

    def kill(self):
        if self.server is not None and self.server.proc is not None and self.server.proc.poll() is None:
            self.server.proc.kill()
            self.server.proc.wait()
        for bot in self.bots:
            if bot.dc is not None and bot.dc.returncode is None:
                bot.dc.kill()

    def run(self):
        loop = asyncio.new_event_loop()
        asyncio.set_event_loop(loop)
        try:
            length = loop.run_until_complete(self.execute())
        except SystemExit:
            self.kill()
            shutil.rmtree(self.work, ignore_errors=True)
            raise
        finally:
            self.kill()
        ok = self.report(length)
        for bot in self.bots:
            bot.trace_file.close()
            bot.request_file.close()
        if ok:
            shutil.rmtree(self.work, ignore_errors=True)
        else:
            path = os.path.join(self.logs, '%s-seed-%d' % (self.mode, self.seed))
            shutil.rmtree(path, ignore_errors=True)
            os.makedirs(self.logs, exist_ok=True)
            shutil.move(self.work, path)
            print('  the logs are in %s' % path)
        return ok


def parse_seeds(text):
    result = []
    for part in text.split(','):
        first, _, last = part.partition('-')
        result += range(int(first), int(last or first) + 1)
    return result


def on_terminated(*_):
    sys.exit(1)


def main():
    signal.signal(signal.SIGTERM, on_terminated)  # the processes of the run are stopped too
    parser = argparse.ArgumentParser(usage=__doc__.rsplit('Usage:\n', 1)[1])
    parser.add_argument('build_dir')
    parser.add_argument('--server')
    parser.add_argument('--mode', choices=['storm', 'day'], default='storm')
    parser.add_argument('--seconds', type=float, default=60)
    parser.add_argument('--hours', type=float, default=24)
    parser.add_argument('--seeds', default='1')
    parser.add_argument('--parallel', type=int, default=3)
    parser.add_argument('--logs', default=os.path.join(tempfile.gettempdir(), 'telegram-bot-api-world'))
    parser.add_argument('options', nargs='*')
    args = parser.parse_args()
    options = {}
    for option in args.options:
        name, value = option.split('=', 1)
        options[name] = type(STORM[name])(float(value))
    build_dir = os.path.abspath(args.build_dir)
    server = os.path.abspath(args.server or os.path.join(build_dir, 'telegram-bot-api'))
    seeds = parse_seeds(args.seeds)
    command = [sys.executable, os.path.abspath(__file__), build_dir, '--server', server, '--mode', args.mode,
               '--seconds', '%g' % args.seconds, '--hours', '%g' % args.hours, '--logs', os.path.abspath(args.logs)]
    command += args.options
    if len(seeds) > 1:
        return run_seeds(command, seeds, args.parallel)
    if args.mode == 'day' and 'WORLD_CLOCK' not in os.environ:
        with tempfile.TemporaryDirectory(prefix='telegram-bot-api-world-clock-') as directory:
            path = os.path.join(directory, 'clock')
            Clock.create(path)
            env = dict(os.environ, WORLD_CLOCK=path, LD_PRELOAD=os.path.join(build_dir,
                                                                             'librestart-test-world-preload.so'))
            process = subprocess.Popen(command + ['--seeds', args.seeds], env=env)
            atexit.register(process.terminate)
            return process.wait()
    run = Run(build_dir, server, args.mode, seeds[0], args.seconds if args.mode == 'storm' else args.hours * 3600,
              options, args.logs)
    if run.run():
        return 0
    print('  repeat it with: %s --seeds %d' % (' '.join(command[1:]), seeds[0]), flush=True)
    return 1


def run_seeds(command, seeds, parallel):
    """Runs every seed in its own process, `parallel` of them at the same time; prints their output one by one."""
    start = time.time()
    waiting, running, failed, handover_count = list(seeds), {}, [], 0
    atexit.register(lambda: [process.terminate() for process, _ in running.values()])
    while waiting or running:
        while waiting and len(running) < parallel:
            seed = waiting.pop(0)
            output = tempfile.TemporaryFile('w+')
            running[seed] = (subprocess.Popen(command + ['--seeds', str(seed)], stdout=output, stderr=output), output)
        for seed, (process, output) in list(running.items()):
            if process.poll() is not None:
                output.seek(0)
                text = output.read()
                print(text, end='', flush=True)
                counts = re.findall(r'(?m)^(?:storm|day), seed .*?: \d+ s, (\d+) handovers', text)
                handover_count += sum(map(int, counts))
                del running[seed]
                if process.returncode != 0:
                    failed.append(seed)
        time.sleep(0.05)
    print('%d of %d seeds passed in %.0f s, %d handovers%s' % (
        len(seeds) - len(failed), len(seeds), time.time() - start, handover_count,
        '; failed: %s' % ' '.join(map(str, sorted(failed))) if failed else ''))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())

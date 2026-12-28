#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Offline end-to-end test of a hot handover (report RC2, 6.7; RESTARTS.md, "Hot handover" and "Session continuation"):
a real server with --tdlib-restart-hot-handover and real TDLib, whose both instances of the bot are served by the fake
DC of handover/fake_dc.h with the MTProto session layer of a server (restart-test-fake-dc --handover). Without
continuation the old instance A prepares the key of the new instance B by the key exchange with a test RSA key, which
TDLib trusts only with the test-only patch handover/0007-test-only-trust-test-rsa-key.patch, so the test needs a build
of the harness of handover/ (handover/README.md, "Offline tests"); with another build it is skipped.

The oracle is the one of report 6.2 at the Bot API: every update, which the fake DC pushes, reaches getUpdates exactly
once by its identity, and the identifiers of all updates of a run (update_id) are consecutive and come in their order.
The identity of a message is its chat and identifier, of an edit its chat, identifier and edit date, of a callback query
its identifier, of a chosen inline result its result identifier, of a poll state its poll, of a channel post its channel
and identifier. The kinds are a message of the private chat (the common message box), an edit of a message, which the
next instance never saw, an edit, whose date Telegram hides from users (edit_hide), a callback query, a chosen inline
result and a poll state (no sequence), a post of a broadcast channel and a message of a supergroup (the PTS of a
channel). The test waits only for facts: lines of the fake DC, lines of the log of the server and of TDLib, and updates;
no check is about time. The steps of a hand-over are held at their boundaries by the fake DC, which holds queries and
pushes to a session when it has no connection.

Scenarios (the default is all of them):
- kinds: A uses the main sessions #0-#2 with the bound temporary keys of the database (k0-k2), B continues them.
  Every kind is pushed to A's sessions in the normal phase; in the pause, while A holds a message after a PTS gap and
  its getDifference is held, so that the clean point of the relay waits (W1); in the cut, when A's sessions have no
  connection (queued for A's #1 and #2, and for the released #0, which B continues); in the overlap, while B's first
  getDifference is held (W7), to A's #1 and #2 and to B's continued #0; right after A's close, when its sessions #1 and
  #2 have no connection (parked for the continuation by B); and to B's continued sessions. Requests held by the fake DC
  keep A online after the switch. Checks: the oracle; the S13 double push across instances; the query ring skips only
  relay copies; B drops the repeats of Q0 and Q1 by msg_id; the relay lines (the clean point with its markers and
  what it waited for, the subscription, the stop, the counters at A's close); the release of #0 before the commit; no
  key is prepared; A never disables its network before its close and is closed with network by its gate; B continues
  A's sessions; no session has two live connections; no missing message; no error is logged.
- lifetime: A is never idle (a held request); its lifetime (the test hook retired_lifetime_seconds) closes it while it
  holds a message after a PTS gap (W10): the close is logged as a failure, "Drop held" lists the message, and B
  delivers it from the copy of the relay.
- cancel_pause: the clean point is never reported (ignore_relay_clean), and the pause is cancelled by its deadline;
  updates of the pause and after the cancel are delivered once by A, which stops the relay.
- cancel_cut: the answer of the saved database is lost (ignore_database_saved), and the cut is cancelled by its
  deadline after #0 was released (W8): A's new #0 continues it, and what was pushed to it meanwhile is delivered once.
- relay_refused: TDLib refuses the relay (fail_relay_updates): the restart is cancelled at once, nothing is lost.
- successor_failure: the next instance fails to start twice (fail_successor_init=2): A gets #0 back and delivers
  everything once; after A's close the bot is created again from the database copied at the cut and gets the messages
  and posts, which A delivered after the cut, again: the documented residue of this emergency path (report 4.8, row 7,
  "as today"), checked exactly; nothing is lost.
- successor_takeover: the next instance continues the released #0, receives a callback query there and fails before
  its authorization, and so does its second attempt (the test hook fail_successor_at_query=2; report RC2, 4.8 rows 6
  and 7): the second attempt takes the copy of the first one from the relay, and A takes over the copy of the failed
  attempts, delivers the query once and is closed offline; the server tells only the second attempt, that it is the
  last one, so that TDLib keeps the journal for it after the failure of the first one (review finding E2).
- two_sessions: the server allows the bot 2 main sessions (session_count 2), so that no session can be left to the next
  instance: A uses #0 and #1 (review of v10.3.7, T1), B continues both, also with what was pushed to #1 after A's close,
  and the bot never has a third main session.
- cold_start: the server is stopped and started again: a repeated old update with a PTS up to the start PTS isn't
  delivered (the rule S of td-patch 0005, W27), a new one is.
- slow_query: the fake DC holds the answer to a query in A's main session #0, so that the handover must wait for it. The
  bot gets its updates meanwhile (v10.3.6 and v10.3.7 delayed getUpdates during the whole wait, up to 10 seconds in
  production): a long poll of before the restart isn't cut short, updates of every kind are returned and confirmed,
  while the query is unanswered. Three handovers in a row with different requests of the poller at the end of the wait
  and in the pause (slow_handover): an unconfirmed update, a broken connection and a repeated request with the old
  offset; a confirmation by A and one by B; nobody polls. slow_query_two_sessions: the same with session_count 2;
  slow_query_second_attempt: with a next instance, which fails to start once.
- slow_query_gap: #0 becomes idle, but the relay isn't clean: updates are delivered until its clean point.
- slow_query_allowed_updates: getUpdates changes the list of allowed updates, while #0 is waited for.
- slow_query_webhook: a webhook receives updates, while #0 is waited for; it is deleted and set again meanwhile.
- webhook_changes: the webhook is changed during the wait and around its end in a series of restarts.
- cancel_wait: #0 stays busy until the deadline of the wait: a cancel, then a second handover.
- close_in_wait: the method close and a stop of the server during the wait.
- random_polls: handovers under random pushes and requests of the poller; CONTINUATION_TEST_SEED is the seed.
- old_updates: the bot received a message, a callback query and a chosen inline result in every main session, but
  Telegram didn't get the acknowledgements, and then so many newer ones, that TDLib doesn't remember them. Telegram sends
  them again on every new connection: at the cut to A's #1 and #2, and to B's #0. They are skipped and logged, the
  sessions go on, and the updates of the overlap and after the close of A are delivered. In v10.3.8 A failed both
  sessions and opened new ones, which get no updates, and Telegram went on sending the updates to the failed ones: they
  were lost.

- cut_answers: requests of the bot about chats and users, which the instance doesn't know yet, or whose title or name has
  just changed, are in flight at the cut, and TDLib, which read the answers of Telegram before its network was disabled,
  gives them to the server after the cut, before the commit: the thread, which read them, is held by
  test/restart/hold_read.cpp. Every answer is the same as without a handover, and the updates, which come with them, are
  delivered once. Until v10.3.8 the server kept every update until the commit, but not the answers, so that a CHECK of
  an answer about an unknown chat crashed it. cut_answers_cancel: the same, and the cut is cancelled.
- sends: the bot sends messages to the user and to a supergroup in every phase: while the first getDifference of a cold
  start isn't answered, in the normal phase, with the answers in flight at the cut, in the overlap and after the close
  of A. The fake DC creates every message at once, but answers a part of the queries with the error 500
  POSTPONED_TIMEOUT, as Telegram does, and the query, which TDLib repeats, with the message with pts_count 0; the
  differences return the messages with updateMessageID, then without it. Every request returns its message, and every
  message is created once. Until v10.3.8 the request in the first getDifference and the first one to the supergroup
  weren't answered.

With --without-continuation (the test hook disable_session_continuation) only kinds runs: B opens new sessions, A is
closed with network as before, and nothing is pushed to A's sessions after its close (an update, which Telegram pushes
to them then, is lost; continuation-test C7 shows it).

Usage:
  python3 test/restart/continuation_test.py <build dir with telegram-bot-api and restart-test-fake-dc>
      [--without-continuation] [--fail-if-skipped] [<scenario> ...]
--fail-if-skipped makes a build without the test-only patch a failure (test/run_all.sh with a harness build).
"""
import http.client
import http.server
import json
import os
import random
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import testlib  # noqa: E402
from testlib import BOT_ID, TOKEN, metric_by_label, metric_sum, wait_for  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCHEME = os.path.join(ROOT, 'td', 'td', 'generate', 'scheme')
SCENARIOS = ['kinds', 'lifetime', 'cancel_pause', 'cancel_cut', 'relay_refused', 'successor_failure',
             'successor_takeover', 'two_sessions', 'cold_start', 'slow_query', 'slow_query_two_sessions',
             'slow_query_second_attempt', 'slow_query_gap', 'slow_query_allowed_updates', 'slow_query_webhook',
             'webhook_changes', 'cancel_wait', 'close_in_wait', 'random_polls', 'old_updates', 'cut_answers',
             'cut_answers_cancel', 'sends']
USER_CHAT = 5000001
CHANNEL_CHAT = -1001000000001
SUPERGROUP_CHAT = -1001000000002
TAG_A = '%d.1' % BOT_ID
TAG_B = '%d.2' % BOT_ID
checks = []


def log(*args):
    print('[%.3f]' % (time.time() % 1000), *args, flush=True)


def check(condition, what):
    log('%s: %s' % ('OK' if condition else 'FAILED', what))
    checks.append((bool(condition), what))
    return condition


class FakeDc:
    """The process of restart-test-fake-dc --handover: commands to its stdin, events from its stdout; the pushes, which
    the fake DC makes later, can come between the lines of the answer to a command, so every line is claimed once."""

    def __init__(self, build_dir, bot_dir, key_file, session_count):
        self.proc = subprocess.Popen(
            [os.path.join(build_dir, 'restart-test-fake-dc'), bot_dir, str(BOT_ID),
             os.path.join(SCHEME, 'telegram_api.tl'), os.path.join(SCHEME, 'mtproto_api.tl'), '--handover', key_file,
             str(session_count)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.events = []  # (time, line, claimed)
        self.condition = threading.Condition()
        self.command_lock = threading.Lock()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.proc.stdout:
            with self.condition:
                self.events.append([time.time(), line.rstrip('\n'), False])
                self.condition.notify_all()

    def wait(self, prefix, timeout=30):
        """Returns (time, line) of the first unclaimed line, which starts with the prefix, and claims it; the timeout
        only ends a test, which makes no progress."""
        deadline = time.time() + timeout
        with self.condition:
            while True:
                for event in self.events:
                    if not event[2] and event[1].startswith(prefix):
                        event[2] = True
                        return event[0], event[1]
                left = deadline - time.time()
                if left <= 0:
                    raise AssertionError('no progress: no fake DC line %r; last lines: %s' %
                                         (prefix, [e[1] for e in self.events[-10:]]))
                self.condition.wait(left)

    def has(self, prefix):
        with self.condition:
            return any(not event[2] and event[1].startswith(prefix) for event in self.events)

    def claim_all(self, prefix):
        """Claims every line, which starts with the prefix, so far."""
        with self.condition:
            for event in self.events:
                if event[1].startswith(prefix):
                    event[2] = True

    def send(self, command):
        self.proc.stdin.write(command + '\n')
        self.proc.stdin.flush()

    def lines(self, command, end):
        """Sends a listing command and returns the lines of its answer."""
        item = end.split(' ', 1)[0][:-1] + ' '  # 'session ' for 'sessions end'
        with self.command_lock:
            self.send(command)
            self.wait(end)
            with self.condition:
                result = []
                for event in self.events:
                    if not event[2] and event[1].startswith(item) and event[1] != end:
                        event[2] = True
                        result.append(event[1])
                return result

    def sessions(self):
        """Returns [(slot, session_id, is_live, outbox size)]; is_live: the session has a connection, and the updates of
        its key are sent to it."""
        result = []
        for line in self.lines('sessions', 'sessions end'):
            _, slot, session_id, live, outbox, is_chosen = line.split()
            result.append((slot, int(session_id), live == '1' and is_chosen == '1', int(outbox)))
        return result

    def live_slots(self):
        return {slot for slot, _, live, _ in self.sessions() if live}

    def close(self):
        if self.proc.poll() is None:
            try:
                self.send('quit')
                self.proc.wait(10)
            except (OSError, subprocess.TimeoutExpired):
                self.proc.kill()
                self.proc.wait()


class Pushes:
    """Pushes updates of every kind through the fake DC with new identifiers and keeps their identities, which
    getUpdates must return exactly once. The messages of the private chat take consecutive identifiers, as Telegram
    numbers them in the common message box, so that the detector of missing messages of the server sees no gap."""

    KINDS = 'mqipcge'

    def __init__(self, dc):
        self.dc = dc
        self.next_id = {'m': 30, 'q': 1000, 'i': 1, 'p': 7000, 'c': 1, 'g': 1}
        self.edit_date = int(time.time()) + 1000
        self.expected = []
        self.editable = []  # messages of the private chat, which getUpdates returned, and which can be edited
        self.edited = set()

    def not_edited(self):
        return [m for m in self.editable[1:] if m not in self.edited]

    def push(self, kind, slot, offline=False, option='', wait=True):
        """Pushes an update of the kind; returns the event line of the fake DC, or None if wait is False."""
        if kind in 'eh':
            # an edit of a message, which wasn't edited yet, or one more edit of the first message with edit_hide
            message_id = self.not_edited()[0] if kind == 'e' else self.editable[0]
            self.edited.add(message_id)
            self.edit_date += 1
            ident = message_id
            extra = '%d %s' % (self.edit_date, option if kind == 'e' else 'hide')
            identity = ('edited_message', USER_CHAT, message_id, self.edit_date)
            kind = 'e'
        else:
            ident = self.next_id[kind]
            self.next_id[kind] += 1
            extra = option
            identity = {'m': ('message', USER_CHAT, ident), 'q': ('callback_query', ident),
                        'i': ('chosen_inline_result', 'r%d' % ident), 'p': ('poll', str(ident)),
                        'c': ('channel_post', CHANNEL_CHAT, ident), 'g': ('message', SUPERGROUP_CHAT, ident)}[kind]
        is_gap = option.startswith('gap')
        command = '%spush%s %s %d %s' % (kind, '-offline' if offline else ('-gap' if is_gap else ''), slot, ident,
                                        option[4:] if is_gap else extra)
        self.expected.append(identity)
        self.dc.send(command.strip())
        if not wait:
            return ('%spushed %d ' % (kind, ident), identity)
        return self.dc.wait('%spushed %d ' % (kind, ident))[1]

    def push_all(self, slots, kinds=None, offline=False):
        """Pushes every kind to each of the slots; returns the event lines."""
        events = []
        for slot in slots:
            for kind in kinds or self.KINDS:
                if kind == 'e' and not self.not_edited():
                    continue
                events.append(self.push(kind, slot, offline=offline, wait=not offline))
        if offline:
            return events  # (prefix, identity) to wait for, when the sessions have no connection
        return events


class Updates:
    """Receives updates with getUpdates and keeps their identities in their order. An update, which a request with an
    old offset returns again, must be the same as before and isn't received twice."""

    def __init__(self, server):
        self.server = server
        self.offset = 0
        self.received = []
        self.by_id = {}  # update_id -> identity, in the order of the first receipts
        self.lock = threading.Lock()

    def record(self, update):
        with self.lock:
            ident = identity(update)
            if update['update_id'] not in self.by_id:
                self.by_id[update['update_id']] = ident
                self.received.append(ident)
            elif self.by_id[update['update_id']] != ident:
                check(False, 'update_id %d is %s and %s' % (update['update_id'], self.by_id[update['update_id']],
                                                            ident))

    def confirm(self):
        """The next request confirms every received update."""
        self.offset = max(self.by_id) + 1

    def fetch(self, timeout=1):
        answer, _ = self.server.api('getUpdates', offset=self.offset, timeout=timeout)
        if not answer['ok'] and answer.get('error_code') == 429:
            # the bot is being created again, for example after two failures of the next instance: the server says,
            # when to ask again
            time.sleep(answer['parameters']['retry_after'])
            return
        assert answer['ok'], answer
        for update in answer['result']:
            self.offset = update['update_id'] + 1
            self.record(update)

    def wait(self, expected, timeout=60):
        """Fetches until every expected identity is received; the timeout only ends a test, which makes no
        progress."""
        deadline = time.time() + timeout
        while not set(expected) <= set(self.received) and time.time() < deadline:
            self.fetch()
        return set(expected) <= set(self.received)


def identity(update):
    if 'message' in update:
        return 'message', update['message']['chat']['id'], update['message']['message_id']
    if 'edited_message' in update:
        m = update['edited_message']
        return 'edited_message', m['chat']['id'], m['message_id'], m.get('edit_date')
    if 'channel_post' in update:
        return 'channel_post', update['channel_post']['chat']['id'], update['channel_post']['message_id']
    if 'edited_channel_post' in update:
        m = update['edited_channel_post']
        return 'edited_channel_post', m['chat']['id'], m['message_id'], m.get('edit_date')
    if 'callback_query' in update:
        return 'callback_query', int(update['callback_query']['id'])
    if 'chosen_inline_result' in update:
        return 'chosen_inline_result', update['chosen_inline_result']['result_id']
    if 'poll' in update:
        return 'poll', update['poll']['id']
    if 'my_chat_member' in update:
        return 'my_chat_member', update['my_chat_member']['chat']['id']
    return 'other', update['update_id']


def server_lines(server, text):
    with open(os.path.join(server.work, 'log.txt'), errors='replace') as f:
        return [line for line in f.read().splitlines() if text in line]


def get_tag(line):
    match = re.search(r'\]\[#([^\]]*)\]', line)
    return match.group(1) if match else None


def text_of(lines):
    return [line.split('\t')[-1] for line in lines]


class Run:
    """A run of a scenario: the fake DC, the server and the received updates."""

    def __init__(self, build_dir, name, with_continuation=True, hooks='', args=(), session_count=4):
        self.build_dir = build_dir
        self.name = name
        self.with_continuation = with_continuation
        self.work = tempfile.mkdtemp(prefix='telegram-bot-api-continuation-test-%s-' % name)
        bot_dir = os.path.join(self.work, TOKEN)
        os.makedirs(bot_dir)
        key_file = os.path.join(self.work, 'fake-dc-rsa.pem')
        self.dc = FakeDc(build_dir, bot_dir, key_file, session_count)
        self.dc.wait('port ')
        with open(key_file) as f:
            self.public_key = f.read()
        if not with_continuation:
            hooks = ','.join(h for h in ('disable_session_continuation=1', hooks) if h)
        self.hooks = hooks
        self.args = ['--tdlib-restart-hot-handover', '--tdlib-restart-cooldown-seconds=1'] + list(args) + (
            ['-v', os.environ['CONTINUATION_TEST_VERBOSITY']] if 'CONTINUATION_TEST_VERBOSITY' in os.environ else [])
        self.env = {}  # additional variables of the environment of the server
        self.server = None
        self.updates = None
        self.pushes = Pushes(self.dc)
        self.sessions_a = {}

    def start_server(self):
        env = {'XTEST_RSA_PUBLIC_KEY': self.public_key, 'TELEGRAM_BOT_API_TEST_HOOKS': self.hooks}
        self.server = testlib.Server(os.path.join(self.build_dir, 'telegram-bot-api'), self.work, self.args,
                                     env=dict(env, **self.env))
        self.server.start()
        if self.updates is None:
            self.updates = Updates(self.server)
        self.updates.server = self.server
        check(self.server.api('getMe')[0]['ok'], '%s: getMe' % self.name)
        self.updates.fetch(0)

    def wait_ready(self, line_count=0):
        """Waits for the main sessions #0-#2 and the end of the first synchronization of A: the update state or the
        result of its first getDifference (td-patch 0008), before which a bot drops the received updates; line_count is
        the number of lines of the log before the start of the server."""
        wait_for(lambda: [line for line in self.lines('')[line_count:] if get_tag(line) == TAG_A and (
            'Receive the update state with PTS ' in line or 'Receive the result of getDifference #' in line)], 30,
                 'the first synchronization of A')
        self.wait_new_sessions(['k0', 'k1', 'k2'])
        self.sessions_a = {}
        for slot, sid, live, _ in self.dc.sessions():
            if slot in ('k0', 'k1', 'k2') and live:
                self.sessions_a[slot] = sid

    def wait_new_sessions(self, slots):
        """Waits until the instance uses its main sessions. If the bot had other sessions with their keys before, for
        example until a stop of the server, Telegram goes on sending the updates of a key to the former session, until
        the new one makes its first query (handover/fake_dc.h), so the bot sends requests, as every working bot does."""
        def is_ready():
            if set(slots) <= self.dc.live_slots():
                return True
            self.server.api('setMyCommands', commands=json.dumps([{'command': 'test', 'description': 'test'}]))
            return False
        wait_for(is_ready, 60, 'the main sessions %s' % ' '.join(slots))

    def lines(self, text):
        return server_lines(self.server, text)

    def deliver(self, what, expected=None):
        """Checks that every pushed update is received; the waiting ends only by a test, which makes no progress."""
        expected = self.pushes.expected if expected is None else expected
        ok = self.updates.wait(expected)
        missing = sorted(set(expected) - set(self.updates.received), key=str)
        self.note_editable()
        return check(ok, '%s: %s: every pushed update is delivered%s' % (
            self.name, what, '' if ok else '; missing %s' % missing))

    def note_editable(self):
        for ident in self.updates.received:
            if ident[0] == 'message' and ident[1] == USER_CHAT and ident[2] not in self.pushes.editable:
                self.pushes.editable.append(ident[2])

    def barrier(self, slots):
        """A fact, after which nothing more is received: a message pushed to each of the sessions after the others is
        delivered, so the updates and repeats, which the sessions got before it, were handled (a session and TDLib
        handle them in order)."""
        for slot in slots:
            self.pushes.push('m', slot)
        self.deliver('the barrier messages to %s' % ' '.join(slots))
        self.updates.fetch(0)

    def check_exactly_once(self, expected=None, allowed_duplicates=(), is_ordered=True):
        """Checks the oracle; allowed_duplicates are the documented residue of an emergency path, which may be
        received twice. The identifiers of all updates of the run are consecutive, and the updates were received in
        their order, unless is_ordered is False, because the poller sent concurrent requests."""
        expected = self.pushes.expected if expected is None else expected
        received = self.updates.received
        duplicates = sorted({x for x in received if received.count(x) > 1 and x not in allowed_duplicates}, key=str)
        residue = sorted({x for x in received if received.count(x) > 1 and x in allowed_duplicates}, key=str)
        unexpected = sorted(set(received) - set(expected), key=str)
        missing = sorted(set(expected) - set(received), key=str)
        ids = list(self.updates.by_id)
        ids = ids if is_ordered else sorted(ids)
        check(ids == list(range(ids[0], ids[0] + len(ids))), '%s: the %d values of update_id are consecutive%s' % (
            self.name, len(ids), ' and in the order of the receipts' if is_ordered else ''))
        ok = not duplicates and not unexpected and not missing and all(received.count(x) <= 2 for x in residue)
        return check(ok, '%s: getUpdates returns each of the %d pushed updates exactly once%s%s' % (
            self.name, len(expected), '' if not (duplicates or unexpected or missing) else
            ': duplicates %s, unexpected %s, missing %s' % (duplicates, unexpected, missing),
            '' if not residue else '; the documented residue twice: %s' % residue))

    def check_common(self):
        values = self.server.metrics()
        missing = metric_sum(values, 'tgbotapi_bot_missing_messages_total', bot=BOT_ID)
        checked = metric_sum(values, 'tgbotapi_bot_checked_messages_total', bot=BOT_ID)
        check(missing == 0 and checked > 0, '%s: the detector checked %d messages, none is missing' % (
            self.name, checked))
        events = self.dc.lines('events', 'events end')
        duplicates = [line for line in events if line.startswith('event duplicate ')]
        check(not duplicates, '%s: no session has two live connections: %s' % (self.name, duplicates))
        return values

    def stop(self):
        self.updates.fetch(0)  # confirms the received updates
        code = self.server.stop()
        check(code == 0, '%s: the server exits with the code 0' % self.name)
        errors = [line for line in self.lines('') if line.startswith(('[ 0]', '[ 1]'))]
        check(not errors, '%s: no errors are logged: %s' % (self.name, errors[:5]))

    def close(self, keep):
        if self.server is not None and self.server.proc is not None and self.server.proc.poll() is None:
            self.server.stop()
        self.dc.close()
        if keep:
            with open(os.path.join(self.work, 'fake-dc.txt'), 'w') as f:
                f.write(''.join('%.3f %s\n' % (event[0], event[1]) for event in self.dc.events))
            log('the working directory of %s is kept: %s' % (self.name, self.work))
        else:
            shutil.rmtree(self.work, ignore_errors=True)


def start_held_requests(run, count=3, first_user=USER_CHAT):
    """Requests held by the fake DC keep A online after the switch: requests to different chats are in flight in the
    main sessions with the fewest queries; returns the threads with their slots."""
    run.dc.send('hold messages.sendMessage')
    threads = []
    held = []
    for i in range(count):
        threads.append(threading.Thread(target=lambda chat_id=first_user + i: held.append(run.server.api(
            'sendMessage', chat_id=chat_id, text='held', http_timeout=120)[0]), daemon=True))
        threads[-1].start()
        _, event = run.dc.wait('query messages.sendMessage ')
        threads[-1].slot = event.split()[-1]
    log('the held requests are in flight in %s' % [thread.slot for thread in threads])
    return threads


def release_first_session_request(run, threads):
    """The pause ends only after #0 has no query in flight: a held request in A's #0 is answered after the pause sent no
    new query to #0."""
    if 'k0' in [thread.slot for thread in threads]:
        wait_for(lambda: run.lines('Send no new queries to the first main session'), 30, 'the exclusion of #0')
        run.dc.send('release k0 messages.sendMessage')
        run.dc.wait('released ')


def scenario_kinds(run):
    c = run.with_continuation
    run.start_server()
    run.wait_ready()
    sessions_a = run.sessions_a
    log('A uses the main sessions #0-#2 on the keys k0-k2: %s' % sessions_a)
    b_slot = 'k0' if c else 's'  # B's main session #0: A's #0 continued on k0, or the key, which A prepared
    p = run.pushes

    # the normal phase: every kind to A's sessions; the first message is for the edits with edit_hide; Q0 stays
    # unacknowledged
    p.push('m', 'k1')
    p.push_all(['k1', 'k2'], 'mqipcg')
    q0 = p.next_id['q']
    p.push('q', 'k1', option='lose_acks')
    run.deliver('normal phase')
    p.push_all(['k1'], 'e')
    p.push('h', 'k1')
    run.deliver('normal phase, an edit and an edit with edit_hide')

    threads = start_held_requests(run)
    check(any(t.slot in ('k1', 'k2') for t in threads), 'kinds: a held request is in flight in A\'s #1 or #2')

    if c:
        # the pause: A holds a message after a PTS gap, and its getDifference is held, so the clean point of the relay
        # waits (W1); every kind is pushed to A's sessions meanwhile and copied by the relay
        run.dc.send('hold updates.getDifference')
        gap_event = p.push('m', 'k1', option='gap')
        run.dc.wait('query updates.getDifference ')
        check(int(run.server.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1, 'kinds: restart requested')
        wait_for(lambda: [line for line in run.lines('Relay updates of the bot; wait for ') if get_tag(line) == TAG_A],
                 30, 'the relay of A')
        release_first_session_request(run, threads)
        p.push_all(['k1', 'k2'], 'mqipcg')
        check(not run.lines('Reach the clean point of the relay') and not run.lines('to a new TDLib instance: cut in'),
              'kinds: W1: the pause waits for the clean point, while A holds %s and its getDifference runs' %
              gap_event)
        # the cut: queued for A's sessions #1 and #2, when they have no connection, and for the released #0, which B
        # continues
        offline = p.push_all(['k1', 'k2', 'k0'], 'qicg', offline=True)
        offline.append(p.push('q', 'k1', offline=True, option='lose_acks', wait=False))
        # A's repair and getDifference are answered; the next getDifference, the first one of B, stays held (W7)
        run.dc.send('release-held updates.getDifference')
        run.dc.wait('released ')
        run.dc.claim_all('query updates.getDifference ')
    else:
        offline = [p.push('q', 'k1', offline=True, option='lose_acks', wait=False)]
        check(int(run.server.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1, 'kinds: restart requested')
    for prefix, _ in offline:
        _, event = run.dc.wait(prefix, 30)
        check(event.endswith(' offline'), 'kinds: queued in the cut, when the session has no connection: %s' % event)
    wait_for(lambda: run.lines('to a new TDLib instance: cut in'), 30, 'the switch')
    wait_for(lambda: {'k1', 'k2', b_slot} <= run.dc.live_slots(), 30, 'A online again and B connected')
    check(not run.lines('Disable network of retired TDLib instance'), 'kinds: A never disables its network before its '
                                                                       'close')
    if c:
        # the overlap, while B's first getDifference is held: B postpones the copies of the relay and the pushes to its
        # continued #0 (W7)
        wait_for(lambda: run.dc.has('query updates.getDifference k0'), 30, 'the first getDifference of B')
        p.push_all(['k1', 'k2', 'k0'], 'mqipcg')
        p.push('e', 'k0')  # an edit of a message, which B never saw
        run.dc.send('release k0')
        run.dc.wait('released ')
        run.dc.send('release-query updates.getDifference')
        run.dc.wait('released ')
    # the overlap: M3 twice to A under two PTS and once to B (S13)
    m3 = p.next_id['m']
    for slot in ('k1', 'k1', b_slot):
        p.next_id['m'] = m3
        p.expected.append(('message', USER_CHAT, m3))
        run.dc.send('mpush %s %d' % (slot, m3))
        run.dc.wait('mpushed %d ' % m3)
    p.next_id['m'] = m3 + 1
    p.expected = list(dict.fromkeys(p.expected))
    p.push_all(['k1', 'k2', b_slot], 'mqipcg')
    p.push('h', 'k1')
    run.deliver('overlap')
    if c:
        # Q3 to A's released #0: queued for it, B's continued #0 gets it (td-patch 0008)
        event = p.push('q', 'k0')
        check(str(sessions_a['k0']) in event, 'kinds: a query pushed to A\'s #0 after its release reaches B\'s '
                                              'continued #0: %s' % event)
    # Q2 and M2 to A's #2 before the held requests are released: with continuation A copies them to B, and the server
    # delivers each once; getDifference never returns M2
    q2 = p.push('q', 'k2')
    m2 = p.push('m', 'k2', option='omit')
    check(not q2.endswith(' offline') and not m2.endswith(' offline') and str(sessions_a['k2']) in q2 and
          str(sessions_a['k2']) in m2, 'kinds: Q2 and M2 are pushed to A\'s session #2: %s, %s' % (q2, m2))
    run.deliver('overlap, Q2 and M2')
    run.dc.send('release')
    run.dc.wait('released ')
    for thread in threads:
        thread.join(30)
    closes = wait_for(lambda: run.lines('Close retired TDLib instance of bot'), 30, 'the close of A')
    if c:
        # right after A's close its sessions #1 and #2 have no connection: the pushes are parked for B's continuation
        p.push_all(['k1', 'k2'], 'mqic', offline=False)
    offline_lines = run.lines('Disable network of retired TDLib instance of bot')
    check(not offline_lines and len(closes) == 1 and get_tag(closes[0]) == TAG_A and ', offline for ' not in closes[0]
          and 'lifetime' not in closes[0],
          'kinds: A didn\'t disable its network and was closed with network by its gate: %s %s' % (
              offline_lines, text_of(closes)))
    wait_for(lambda: run.lines('Previous TDLib instance of bot'), 30, 'B after the close of A')
    if c:
        wait_for(lambda: {'k0', 'k1', 'k2'} <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
        p.push_all(['k0', 'k1', 'k2'], 'mqipcge')
    # one more edit with edit_hide of the message, which A queued twice: a bot gets the date of such an edit, so the
    # deduplication tells it from the message and from the edits before it (review of v10.3.7, N3, refuted)
    p.push('h', b_slot)
    run.deliver('after the close of A')
    run.barrier(['k1', 'k2', b_slot] if c else [b_slot])
    run.check_exactly_once()

    values = run.check_common()
    skip_lines = run.lines('Skip repeated callback_query ')
    if c:
        skipped = {int(m.group(1)) for m in (re.search(r'Skip repeated callback_query (\d+) ', line)
                                             for line in skip_lines) if m}
        check(q0 not in skipped, 'kinds: B never receives Q0 again, which A received before the relay and didn\'t '
                                 'acknowledge: its continued session #1 drops its msg_id; the query ring skips only '
                                 'relay copies of queries: %s' % sorted(skipped))
        relay = [line for line in run.lines('Relay updates of the bot; wait for ') if get_tag(line) == TAG_A]
        clean = [line for line in run.lines('Reach the clean point of the relay of updates of the bot after ')
                 if get_tag(line) == TAG_A]
        cut = run.lines('to a new TDLib instance: cut in')
        all_lines = run.lines('')
        check(relay and clean and cut and all_lines.index(clean[0]) < all_lines.index(cut[0]) and
              re.search(r'after [1-9]\d* relay markers; it waited for .*(a PTS gap|postponed)', clean[0]),
              'kinds: A relays its pushes from the pause and reaches the clean point before the cut, after its markers '
              'and the held message: %s' % text_of(relay + clean[:1]))
        subscribed = run.lines('Subscribe to the relay of updates of the bot: take ')
        stopped = run.lines('Stop the relay of updates of the bot: ')
        copies = [int(m.group(1)) for m in (re.search(r'take (\d+) copies', line) for line in subscribed) if m]
        check(len(subscribed) == 1 and get_tag(subscribed[0]) == TAG_B and copies and copies[0] > 0 and
              len(stopped) == 1 and get_tag(stopped[0]) == TAG_B,
              'kinds: B subscribed to the relay, took the journal of the pause and the cut, and stopped the relay '
              'after the close of A: %s' % text_of(subscribed + stopped))
        relay_close = [line for line in run.lines('Close the relay of updates of the instance: ') if
                       get_tag(line) == TAG_A]
        published = [int(m.group(1)) for m in (re.search(r': (\d+) copies of its pushes published', line)
                                               for line in relay_close) if m]
        check(len(relay_close) == 1 and published and published[0] > 0,
              'kinds: the relay counters of A at its close: %s' % text_of(relay_close))
        release = run.lines('Release the first main session')
        released = run.lines(', released by the running instance')
        check(len(release) == 1 and len(released) == 1 and get_tag(released[0]) == TAG_A and len(cut) == 1 and
              all_lines.index(released[0]) < all_lines.index(cut[0]),
              'kinds: A released #0 at the cut before the commit: %s' % text_of(released))
        check(not run.lines('Prepared temporary key') and run.lines(': the next instance continues the first main '
                                                                   'session'),
              'kinds: no key is prepared for B, whose #0 continues A\'s #0')
        # B's getDifference isn't attributed to A's sessions: a copy doesn't change the statistics of the sessions
        close_b = run.lines('Previous TDLib instance of bot')
        a_keys = [str(0x7000000001 + i) for i in (1, 2)]
        gap_b = [line for line in run.lines('Filling gap in ') if get_tag(line) == TAG_B and
                 all_lines.index(line) < all_lines.index(close_b[0]) and any(k in line for k in a_keys)]
        check(not gap_b, 'kinds: "Filling gap" of B before the close of A names no key of A\'s sessions #1 and #2: %s'
              % text_of(gap_b))
        repeated = metric_by_label(values, 'tgbotapi_bot_repeated_messages_total', 'phase', bot=BOT_ID)
        messages = len([x for x in run.pushes.expected if x[0] == 'message' and x[1] == USER_CHAT])
        check(repeated.get('overlap', 0) <= messages and repeated.get('normal', 0) == 0,
              'kinds: repeated messages of the overlap are at most the %d messages, none in the normal phase: %s' % (
                  messages, repeated))
        getdiff = [line for line in run.lines('Run getDifference #') if get_tag(line) in (TAG_A, TAG_B)]
        results = [line for line in run.lines('Receive the result of getDifference #') if get_tag(line) in (TAG_A,
                                                                                                           TAG_B)]
        check(getdiff and results, 'kinds: each getDifference is numbered with its source and the kind of its result: '
                                   '%s' % text_of(results[:3]))
    else:
        check(not skip_lines, 'kinds: nothing is repeated without continuation: %s' % text_of(skip_lines))
    outcomes = metric_by_label(values, 'tgbotapi_bot_repeated_message_outcomes_total', 'outcome', bot=BOT_ID)
    check(outcomes.get('already_queued', 0) >= 1, 'kinds: the second copy of M3 in A is skipped as already queued: %s' %
          outcomes)
    hand_over = run.lines('Hand over session_id ')
    continued = run.lines('Continue session_id ')
    sessions = run.dc.sessions()
    for slot in ('k0', 'k1', 'k2'):
        ids = {session_id for s, session_id, _, _ in sessions if s == slot}
        if c:
            check(ids == {sessions_a[slot]}, 'kinds: B continues A\'s session on %s: %s' % (slot, ids))
        elif slot != 'k0':
            check(len(ids) == 2, 'kinds: B opens a new session on %s: %s' % (slot, ids))
    if c:
        check(len(hand_over) >= 2 and all(get_tag(line) == TAG_A for line in hand_over) and
              len(continued) >= 2 and all(get_tag(line) == TAG_B for line in continued),
              'kinds: A hands its sessions over, and B continues them')
    else:
        check(not hand_over and not continued, 'kinds: nothing is handed over without the option')
    check(not run.lines('while closing'), 'kinds: A dropped nothing while closing')
    run.stop()
    if c:
        # B's continued session #1 closed with the server: the line counts the updates dropped as repeated (the
        # repeats of Q0 and Q1, which the duplicate checkers of A's session, handed over to B, know)
        closes1 = run.lines('Close continued main session_id %s ' % sessions_a['k1'])
        repeated1 = [int(m.group(1)) for m in (re.search(r' (\d+) repeated,', line) for line in closes1) if m]
        check(repeated1 and max(repeated1) >= 1,
              'kinds: B\'s continued session #1 dropped repeats by their msg_id: %s' % text_of(closes1))


def scenario_lifetime(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1', 'k2'], 'mqc')
    run.deliver('normal phase')
    threads = start_held_requests(run)
    run.server.stats('?restart=%d' % BOT_ID)
    release_first_session_request(run, threads)
    wait_for(lambda: run.lines('to a new TDLib instance: cut in'), 30, 'the switch')
    wait_for(lambda: {'k1', 'k2', 'k0'} <= run.dc.live_slots(), 30, 'A online again and B connected')
    p.push_all(['k1', 'k2', 'k0'], 'mqipcg')
    run.deliver('overlap')
    # A holds a message after a PTS gap, which getDifference never returns, and every getDifference is held: A is
    # closed by its lifetime meanwhile, so only the copy of the relay gives the message to B
    run.dc.send('hold updates.getDifference')
    gap_event = p.push('m', 'k1', option='gap omit')
    gap_id = int(gap_event.split()[1])
    closes = wait_for(lambda: run.lines('Close retired TDLib instance of bot'), 60, 'the close of A by its lifetime')
    check(len(closes) == 1 and 'because of the lifetime limit' in closes[0] and get_tag(closes[0]) == TAG_A,
          'lifetime: W10: A, which never became idle, is closed by its lifetime, a logged failure: %s' %
          text_of(closes))
    held = wait_for(lambda: [line for line in run.lines('Drop held updates at close') if get_tag(line) == TAG_A], 30,
                    'the line of the held updates')
    check(('server message %d in' % gap_id) in held[0],
          'lifetime: "Drop held" lists the held message %d: %s' % (gap_id, text_of(held)))
    run.dc.send('release-query updates.getDifference')
    run.dc.wait('released ')
    wait_for(lambda: run.lines('Previous TDLib instance of bot'), 30, 'B after the close of A')
    wait_for(lambda: {'k0', 'k1', 'k2'} <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
    p.push_all(['k0', 'k1', 'k2'], 'mqc')
    run.deliver('after the close of A: B delivers the held message from the copy of the relay')
    run.dc.send('release')
    run.barrier(['k0', 'k1', 'k2'])
    run.check_exactly_once()
    run.check_common()
    run.stop()


def scenario_cancel_pause(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1', 'k2'], 'mqipcg')
    run.deliver('normal phase')
    run.server.stats('?restart=%d' % BOT_ID)
    wait_for(lambda: run.lines('Relay updates of the bot; wait for '), 30, 'the relay')
    p.push_all(['k0', 'k1', 'k2'], 'mqipcg')
    cancels = wait_for(lambda: run.lines('Cancel graceful restart of TDLib instance: '), 60, 'the cancel')
    check('the relay of updates didn\'t reach its clean point in time' in cancels[0],
          'cancel_pause: the pause is cancelled by its deadline, a logged failure: %s' % text_of(cancels))
    stopped = wait_for(lambda: [line for line in run.lines('Stop the relay of updates of the bot: ')
                                if get_tag(line) == TAG_A], 30, 'the stop of the relay')
    check(stopped, 'cancel_pause: A stops its relay at the cancel: %s' % text_of(stopped))
    p.push_all(['k0', 'k1', 'k2'], 'mqipcg')
    run.deliver('after the cancel')
    run.barrier(['k0', 'k1', 'k2'])
    run.check_exactly_once()
    check(not run.lines('to a new TDLib instance: cut in'), 'cancel_pause: nothing was handed over')
    run.check_common()
    run.stop()


def scenario_cancel_cut(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1', 'k2'], 'mqipcg')
    run.deliver('normal phase')
    k0 = run.sessions_a['k0']
    # pushed to A's #0, when it has no connection: after its release at the cut, which is cancelled later
    offline = p.push_all(['k0'], 'mqicg', offline=True)
    run.server.stats('?restart=%d' % BOT_ID)
    for prefix, _ in offline:
        run.dc.wait(prefix, 30)
    cancels = wait_for(lambda: run.lines('Cancel graceful restart of TDLib instance: '), 60, 'the cancel')
    check('the cut wasn\'t finished in time' in cancels[0] and run.lines(', released by the running instance'),
          'cancel_cut: W8: the cut is cancelled by its deadline after #0 was released: %s' % text_of(cancels))
    wait_for(lambda: 'k0' in run.dc.live_slots(), 30, 'A\'s new #0')
    p.push_all(['k0', 'k1', 'k2'], 'mqipcg')
    run.deliver('after the cancel: A\'s new #0 continues the released one')
    ids = {sid for slot, sid, _, _ in run.dc.sessions() if slot == 'k0'}
    check(ids == {k0}, 'cancel_cut: A\'s new #0 continues the session_id of the released one: %s' % ids)
    run.barrier(['k0', 'k1', 'k2'])
    run.check_exactly_once()
    run.check_common()
    run.stop()


def scenario_relay_refused(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1', 'k2'], 'mqipcg')
    run.server.stats('?restart=%d' % BOT_ID)
    cancels = wait_for(lambda: run.lines('Cancel graceful restart of TDLib instance: '), 60, 'the cancel')
    check('failed to relay updates' in cancels[0], 'relay_refused: the restart is cancelled at once: %s' %
          text_of(cancels))
    p.push_all(['k0', 'k1', 'k2'], 'mqipcg')
    run.deliver('after the cancel')
    run.barrier(['k0', 'k1', 'k2'])
    run.check_exactly_once()
    run.check_common()
    run.stop()


def scenario_successor_failure(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1', 'k2'], 'mqipcg')
    run.deliver('normal phase')
    run.server.stats('?restart=%d' % BOT_ID)
    back = wait_for(lambda: run.lines('Send queries to the first main session of the old TDLib instance'), 60,
                    'the failures of B')
    check(len(back) == 1 and get_tag(back[0]) == TAG_A and run.lines('(reason successor_failed)'),
          'successor_failure: A gets #0 back after the second failure of B (4.8, row 7): %s' % text_of(back))
    # A delivers what is pushed to its sessions, also to its new #0, which continues the one, which the failed
    # instances handed back
    wait_for(lambda: {'k0', 'k1', 'k2'} <= run.dc.live_slots(), 30, 'the sessions of A')
    before = len(p.expected)
    p.push_all(['k0', 'k1', 'k2'], 'mqipcg')
    run.deliver('after the failures of B')
    # A doesn't save its update state after the commit, so the bot, which is created again from the database copied at
    # the cut, gets the messages and posts, which A delivered after the cut, again from getDifference: the residue of
    # this emergency path, as in v10.3.5 (report RC2, 4.8, row 7: "as today, logged"); nothing is lost
    residue = [x for x in p.expected[before:] if x[0] in ('message', 'channel_post')]
    # A is closed, when it is idle, and the bot is created again at its next request: a new instance with a cold start
    closed = wait_for(lambda: run.lines('Close retired TDLib instance of bot'), 60, 'the close of A')
    line_count = run.lines('').index(closed[0])
    wait_for(lambda: run.server.api('getMe')[0]['ok'], 60, 'the bot created again')
    wait_for(lambda: [line for line in run.lines('')[line_count:] if
                      'Receive the update state with PTS ' in line or 'Receive the result of getDifference #' in line],
             30, 'the first synchronization of the new instance')
    run.wait_new_sessions(['k0', 'k1', 'k2'])
    p.push_all(['k0', 'k1', 'k2'], 'mqipcg')
    run.deliver('after the bot was created again')
    run.barrier(['k0', 'k1', 'k2'])
    run.check_exactly_once(allowed_duplicates=residue)
    run.check_common()
    run.stop()


def scenario_successor_takeover(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1', 'k2'], 'mqipcg')
    run.deliver('normal phase')
    run.server.stats('?restart=%d' % BOT_ID)
    # Q is pushed to the released #0 of A, which B continues; B gets Q before it is authorized, and the test hook closes
    # it; B' takes the copy of Q, which B published, and is closed too
    released = wait_for(lambda: [line for line in run.lines('released by the running instance')
                                 if get_tag(line) == TAG_A], 60, 'the release of #0')
    query_id = p.next_id['q']
    p.push('q', 'k0')
    failures = wait_for(lambda: run.lines('Close the new TDLib instance after a callback query because of a test hook'),
                        60, 'the failures of B')
    wait_for(lambda: len(run.lines('Close the new TDLib instance after a callback query')) >= 2, 60, 'B\' fails')
    back = wait_for(lambda: run.lines('Send queries to the first main session of the old TDLib instance'), 60,
                    'the second failure of B')
    take = wait_for(lambda: [line for line in run.lines('copies of the pushes of the failed next instance')
                             if get_tag(line) == TAG_A], 60, 'the takeover by A')
    subscribed = run.lines('Subscribe to the relay of updates of the bot: take ')
    check(released and failures and back and len(subscribed) == 2 and 'take 1 copies' in subscribed[1],
          'successor_takeover: B and B\' failed after the callback query %d, B\' took the copy of B: %s' % (
              query_id, text_of(subscribed)))
    check(len(take) == 1 and 'Take 1 copies' in take[0],
          'successor_takeover: T1: A took over the copy of the query, which the failed attempts received: %s' %
          text_of(take))
    last = run.lines('No other next instance of the bot is created, if this one fails')
    check(len(last) == 1 and get_tag(last[0]) not in (TAG_A, TAG_B) and
          run.lines('').index(last[0]) > run.lines('').index(failures[0]),
          'successor_takeover: E2: only the second attempt was told by the server, that it is the last one: %s' %
          text_of(last))
    run.deliver('after the failures of B')
    closed = wait_for(lambda: run.lines('Close retired TDLib instance of bot'), 60, 'the close of A')
    offline_failed = run.lines('Failed to disable network of the old TDLib instance of bot')
    check(len(closed) == 1 and 'lifetime' not in closed[0] and not offline_failed,
          'successor_takeover: A was closed offline after the takeover: %s' % text_of(closed))
    # the bot is created again at its next request from the database copied at the cut: the cut state, which the
    # failed attempts didn't change; it continues the sessions of A
    line_count = run.lines('').index(closed[0])
    wait_for(lambda: run.server.api('getMe')[0]['ok'], 60, 'the bot created again')
    wait_for(lambda: [line for line in run.lines('')[line_count:] if
                      'Receive the update state with PTS ' in line or 'Receive the result of getDifference #' in line],
             30, 'the first synchronization of the new instance')
    run.wait_new_sessions(['k0', 'k1', 'k2'])
    p.push_all(['k0', 'k1', 'k2'], 'mq')
    run.deliver('after the bot was created again')
    run.barrier(['k0', 'k1', 'k2'])
    run.check_exactly_once()
    run.check_common()
    run.stop()


def scenario_two_sessions(run):
    run.start_server()
    wait_for(lambda: [line for line in run.lines('') if get_tag(line) == TAG_A and (
        'Receive the update state with PTS ' in line or 'Receive the result of getDifference #' in line)], 30,
             'the first synchronization of A')
    try:
        wait_for(lambda: {'k0', 'k1'} <= run.dc.live_slots(), 10, 'the main sessions #0 and #1')
    except AssertionError:
        pass
    live = run.dc.live_slots()
    check(live == {'k0', 'k1'}, 'two_sessions: A uses both main sessions, which the server allows: %s' % sorted(live))
    p = run.pushes
    p.push_all(sorted(live), 'mqipcg')
    run.deliver('normal phase')
    threads = start_held_requests(run, 1)
    run.server.stats('?restart=%d' % BOT_ID)
    release_first_session_request(run, threads)
    wait_for(lambda: run.lines('to a new TDLib instance: cut in'), 30, 'the switch')
    wait_for(lambda: {'k0', 'k1'} <= run.dc.live_slots(), 30, 'A online again and B connected')
    p.push_all(['k0', 'k1'], 'mqipcg')
    run.deliver('overlap')
    # A is closed, when its request is answered; what is pushed to its #1, when it has no connection anymore, is parked
    if not [thread for thread in threads if thread.is_alive()]:
        log('two_sessions: the held request was answered in the pause, so A can be closed already')
    parked = p.push_all(['k1'], 'mqic', offline=True)
    run.dc.send('release')
    wait_for(lambda: run.lines('Close retired TDLib instance of bot'), 30, 'the close of A')
    for prefix, _ in parked:
        run.dc.wait(prefix)
    wait_for(lambda: run.lines('Previous TDLib instance of bot'), 30, 'B after the close of A')
    run.deliver('parked in A\'s #1 after its close')
    wait_for(lambda: {'k0', 'k1'} <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
    p.push_all(['k0', 'k1'], 'mqipcg')
    run.deliver('after the close of A')
    run.barrier(['k0', 'k1'])
    run.check_exactly_once()
    sessions = run.dc.sessions()
    slots = sorted(slot for slot, _, _, _ in sessions if slot != '-')
    check(slots == ['k0', 'k1'], 'two_sessions: the bot never had more than 2 main sessions, B continued both of A: %s' %
          sessions)
    check(not run.lines('which no main session is going to continue'), 'two_sessions: no session was dropped')
    for thread in threads:
        thread.join(30)
    run.check_common()
    run.stop()


def scenario_cold_start(run):
    run.start_server()
    run.wait_ready()
    p = run.pushes
    p.push_all(['k1'], 'mc')
    run.deliver('before the restart')
    old = p.expected[0][2]
    run.stop()
    log('cold start: the server is started again on the same database')
    line_count = len(run.lines(''))
    run.start_server()
    run.wait_ready(line_count)
    run.dc.send('rpush k1 %d' % old)
    run.dc.wait('rpushed %d ' % old)
    p.push_all(['k1'], 'mc')
    run.barrier(['k1', 'k2'])
    run.check_exactly_once()
    skipped = wait_for(lambda: run.lines('Don\'t deliver skipped updateNewMessage with server message %d ' % old), 30,
                       'the line of the repeated old message')
    check('of the cold start' in skipped[0], 'cold_start: W27: the repeated old message isn\'t delivered by the rule '
                                             'S: %s' % text_of(skipped))
    run.check_common()
    run.stop()


def poll_in_thread(run, **params):
    """A getUpdates request in a thread; the thread gets the answer and its identities, when it is answered."""
    def poll():
        thread.answer = run.server.api('getUpdates', http_timeout=120, **params)[0]
        thread.identities = [identity(update) for update in thread.answer.get('result') or []]
        for update in thread.answer.get('result') or []:
            run.updates.record(update)

    thread = threading.Thread(target=poll, daemon=True)
    thread.answer = None
    thread.identities = None
    thread.start()
    return thread


def send_broken_poll(run, **params):
    """Sends a getUpdates request over a connection, which the caller closes before the answer is read."""
    connection = socket.create_connection(('127.0.0.1', run.server.api_port))
    body = json.dumps(params).encode()
    connection.sendall(b'POST /bot%s/getUpdates HTTP/1.1\r\nHost: test\r\nContent-Type: application/json\r\n'
                       b'Content-Length: %d\r\n\r\n%s' % (TOKEN.encode(), len(body), body))
    return connection


def restart_facts(run):
    """(the state of the restart on the statistics page or None, the number of the delayed requests)"""
    stats = run.server.stats()
    return stats.get('tdlib_restart_state'), int(stats.get('tdlib_restart_delayed_query_count', 0))


def occupy_first_session(run, slots, first_user=USER_CHAT):
    """Requests, which the fake DC holds, are in flight in every main session; returns the threads, the first one is the
    one of #0."""
    threads = start_held_requests(run, len(slots), first_user)
    while len(threads) < 10 and 'k0' not in [thread.slot for thread in threads]:
        threads += start_held_requests(run, 1, first_user)
    check('k0' in [thread.slot for thread in threads], '%s: a request is in flight in A\'s #0' % run.name)
    return sorted(threads, key=lambda thread: thread.slot)


def request_restart(run):
    """Requests a restart, returns the number of the lines of the log before it."""
    since = len(run.lines(''))
    # the cooldown applies to requested restarts too, so the request is only noted here
    check(int(run.server.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1,
          '%s: restart requested' % run.name)
    return since


def lines_since(run, since, text):
    return [line for line in run.lines('')[since:] if text in line]


def wait_line(run, since, text, what=None):
    return wait_for(lambda: lines_since(run, since, text), 60, what or 'the line "%s"' % text)[0]


EXCLUDED = 'Send no new queries to the first main session'
CLEAN = 'Reach the clean point of the relay of updates of the bot after '
IDLE = 'The first main session of bot %d has no queries in flight after ' % BOT_ID
PAUSED = 'Start graceful restart of TDLib instance after '
CUT = 'to a new TDLib instance: cut in'
CANCEL = 'Cancel graceful restart of TDLib instance: '


def updates_during_wait(run, slots, threads):
    """The point of the test: #0 of A has a query in flight, whose answer the fake DC holds, and the bot gets its
    updates as if there was no restart. Every check is about facts, which hold while the query is unanswered. Returns
    the number of the lines of the log before the restart. v10.3.7 fails: it answered the long poll at the start of the
    wait and delayed the next ones until its end."""
    p = run.pushes
    run.updates.fetch(0)
    # a long poll, which waits at A since before the restart
    poll = poll_in_thread(run, offset=run.updates.offset, timeout=50)
    active = len([thread for thread in threads if thread.is_alive()]) + 1
    wait_for(lambda: metric_sum(run.server.metrics(), 'tgbotapi_bot_active_requests', bot=BOT_ID) == active, 30,
             'the long poll')
    since = request_restart(run)
    wait_line(run, since, EXCLUDED)
    wait_line(run, since, CLEAN)
    p.push('m', 'k1')
    poll.join(60)
    check(poll.identities == [p.expected[-1]],
          '%s: the long poll of before the restart isn\'t cut short: it returns the next update: %s' % (
              run.name, poll.answer if poll.identities != [p.expected[-1]] else poll.identities))
    run.updates.confirm()
    # updates of every kind created during the wait, also in A's #0, which only gets no new queries
    for round_slots in ([slots[1]], slots):
        p.push_all(round_slots)
        run.deliver('while #0 is waited for')
    run.updates.fetch(0)
    state, delayed = restart_facts(run)
    check(threads[0].is_alive() and state == 'preparing' and delayed == 0 and not lines_since(run, since, CANCEL) and
          not lines_since(run, since, PAUSED) and not lines_since(run, since, IDLE),
          '%s: getUpdates returned and confirmed all of them, while the request in A\'s #0 was unanswered: state %s, '
          'delayed %d, %s' % (run.name, state, delayed, text_of(lines_since(run, since, CANCEL))))
    return since


def check_switch_order(run, since, delayed=None):
    """The order of the facts of a switch: #0 is excluded and idle and the relay is clean, before the delivery is
    paused; the cut follows; the log names the number of the delayed getUpdates requests."""
    all_lines = run.lines('')[since:]

    def pos(text):
        return next((i for i, line in enumerate(all_lines) if text in line), -1)

    order = [pos(EXCLUDED), pos(IDLE), pos(PAUSED), pos(CUT)]
    check(-1 not in order and order == sorted(order) and -1 < pos(CLEAN) < pos(PAUSED),
          '%s: the delivery is paused only after #0 is idle and the relay is clean: %s, the clean point %d' % (
              run.name, order, pos(CLEAN)))
    waiting = lines_since(run, since, 'Wait for the queries of the first main session of bot ')
    check(len(waiting) == 1 and re.search(r'active requests: .*\bsendmessage \d', waiting[0]),
          '%s: the log names the methods of the active requests at the start of the wait: %s' % (
              run.name, text_of(waiting)))
    line = wait_line(run, since, 'Delayed getUpdates of bot ')
    match = re.search(r'for [\d.e+-]+ seconds until the new TDLib instance was authorized; delayed (\d+) requests',
                      line)
    check(match and (delayed is None or int(match.group(1)) == delayed),
          '%s: the log has the number of the delayed getUpdates requests%s: %s' % (
              run.name, '' if delayed is None else ' (%d)' % delayed, text_of([line])))


def finish_overlap(run, slots, since, threads):
    """The overlap, the close of A and updates after it."""
    p = run.pushes
    p.push_all(slots)
    run.deliver('overlap')
    check(any(thread.is_alive() for thread in threads), '%s: A still has a request' % run.name)
    run.dc.send('release')
    run.dc.wait('released ')
    for thread in threads:
        thread.join(30)
    wait_line(run, since, 'Previous TDLib instance of bot', 'B after the close of A')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
    p.push_all(slots)
    run.deliver('after the close of A')


def release_first_session(run):
    run.dc.send('release k0 messages.sendMessage')
    run.dc.wait('released ')


def slow_handover(run, slots, variant):
    """A handover, whose wait for #0 lasts, until the test has checked the delivery. The variants are the requests of
    the poller at the end of the wait and in the pause, which the test hook restart_continue_delay_seconds widens, so
    that they arrive, when the ClientManager delays them, and before the cut:
    - repeat: A returns updates right before the pause, whose offset isn't confirmed; in the pause a request with the
      old offset comes over a connection, which is closed before the answer, and the same request again: B returns the
      same updates with the same identifiers and the ones, which came in the pause, and then confirms them;
    - confirm: A confirms an offset right before the pause and returns an update, B confirms it with the request, which
      came in the pause and becomes a long poll at B, and which returns the next update of B;
    - nobody: nobody polls from the wait until the end of the switch."""
    p = run.pushes
    threads = occupy_first_session(run, slots)
    since = updates_during_wait(run, slots, threads)
    delayed = 0
    offset = run.updates.offset
    other_slots = slots[1:]
    if variant == 'repeat':
        p.push_all(other_slots, 'mq')
        wait_for(lambda: int(run.server.stats().get('pending_update_count', 0)) == 2 * len(other_slots), 30,
                 'the pending updates')
        early = poll_in_thread(run, offset=offset, limit=1, timeout=50)
        early.join(60)
        check(threads[0].is_alive() and len(early.identities) == 1, '%s: A returned an update right before the pause' %
              run.name)
    elif variant == 'confirm':
        p.push('m', 'k1')
        run.deliver('A confirms the offset right before the pause')
    else:
        p.push_all(slots)
    release_first_session(run)
    wait_line(run, since, 'Continue the restart of bot ', 'the pause')
    poll = None
    if variant == 'repeat':
        broken = send_broken_poll(run, offset=offset, timeout=50)
        wait_for(lambda: restart_facts(run) == ('pausing', 1) or lines_since(run, since, CUT), 30,
                 'the delayed request')
        broken.close()
        poll = poll_in_thread(run, offset=offset, timeout=50)
        delayed = 2
    elif variant == 'confirm':
        poll = poll_in_thread(run, offset=run.updates.offset, timeout=50)
        delayed = 1
    if delayed:
        wait_for(lambda: restart_facts(run)[1] == delayed or lines_since(run, since, CUT), 30, 'the delayed requests')
        check(restart_facts(run) == ('pausing', delayed) and not lines_since(run, since, CUT),
              '%s: getUpdates is delayed from the pause on, before the cut: %s' % (run.name, restart_facts(run)))
    if variant != 'confirm':
        p.push_all(slots)  # in the pause
    wait_line(run, since, CUT, 'the switch')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'A online again and B connected')
    if variant == 'confirm':
        p.push('m', 'k0')  # to B
        poll.join(60)
        check(poll.identities == [p.expected[-1]],
              '%s: the request of the pause became a long poll of B, which returns the update of B: %s' % (
                  run.name, poll.answer if poll.identities != [p.expected[-1]] else poll.identities))
        run.updates.confirm()
    elif variant == 'repeat':
        poll.join(60)
        if run.name == 'slow_query_second_attempt':
            # the first next instance got the delayed requests and failed: they fail, as any request to an instance,
            # which is closed, and the poller asks again
            check(not poll.answer['ok'] and poll.answer['error_code'] in (429, 500),
                  '%s: the delayed request failed with the first next instance: %s' % (run.name, poll.answer))
            poll = poll_in_thread(run, offset=offset, timeout=50)
            poll.join(60)
        ids = [update['update_id'] for update in poll.answer.get('result') or []]
        check(ids and ids[0] == offset and poll.identities[0] == early.identities[0],
              '%s: B returns the unconfirmed update of A again with the same identifier: %s' % (run.name, ids))
        run.updates.confirm()
    else:
        p.push_all(slots)
    check_switch_order(run, since, delayed)
    finish_overlap(run, slots, since, threads)
    check(not lines_since(run, since, CANCEL), '%s: the restart wasn\'t cancelled' % run.name)
    log('%s: handover "%s" is finished' % (run.name, variant))


def finish_slow_run(run, slots):
    run.barrier(slots)
    run.check_exactly_once()
    check(int(run.server.stats().get('pending_update_count', 0)) == 0, '%s: every update is confirmed' % run.name)
    run.check_common()
    run.stop()


def scenario_slow_query(run):
    run.start_server()
    run.wait_ready()
    slots = ['k0', 'k1', 'k2']
    run.pushes.push_all(slots)
    run.deliver('normal phase')
    for variant in ('repeat', 'confirm', 'nobody'):
        slow_handover(run, slots, variant)
    finish_slow_run(run, slots)


def scenario_slow_query_two_sessions(run):
    run.start_server()
    slots = ['k0', 'k1']
    wait_for(lambda: [line for line in run.lines('') if 'Receive the update state with PTS ' in line or
                      'Receive the result of getDifference #' in line], 30, 'the first synchronization of A')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'the main sessions #0 and #1')
    run.pushes.push_all(slots)
    run.deliver('normal phase')
    for variant in ('confirm', 'repeat'):
        slow_handover(run, slots, variant)
    finish_slow_run(run, slots)


def scenario_slow_query_second_attempt(run):
    """The first next instance fails to start: the delayed getUpdates requests are answered by the second attempt."""
    run.start_server()
    run.wait_ready()
    slots = ['k0', 'k1', 'k2']
    run.pushes.push_all(slots)
    run.deliver('normal phase')
    slow_handover(run, slots, 'repeat')
    check(len(run.lines('Create the new TDLib instance of bot ')) == 1,
          '%s: the next instance was created twice' % run.name)
    finish_slow_run(run, slots)


def scenario_slow_query_gap(run):
    """The relay isn't clean, because A holds a post after a gap in the PTS of the channel, after #0 became idle:
    updates are delivered until the clean point too, and nothing is paused before it."""
    run.start_server()
    run.wait_ready()
    p = run.pushes
    # the first posts of the channels alone: an update of a channel older than its first one is one of a cold start
    p.push_all(['k1'], 'cg')
    run.deliver('the first posts')
    p.push_all(['k1', 'k2'])
    run.deliver('normal phase')
    # only #0 is busy, so that getChannelDifference, which fills the gap, is sent in another session
    threads = occupy_first_session(run, ['k0'])
    run.dc.send('hold updates.getChannelDifference')
    p.push('c', 'k1', option='gap')
    gap = p.expected[-1]
    event = run.dc.wait('query updates.getChannelDifference ')[1]
    check(not event.endswith(' k0'), '%s: the difference of the channel is requested in another session: %s' % (
        run.name, event))
    since = request_restart(run)
    wait_line(run, since, EXCLUDED)
    release_first_session(run)
    wait_line(run, since, IDLE)
    threads = start_held_requests(run, 1)  # it keeps A after the switch; #0 gets no new queries
    check(threads[0].slot != 'k0', '%s: a new query isn\'t sent in #0: %s' % (run.name, threads[0].slot))
    run.updates.fetch(0)
    poll = poll_in_thread(run, offset=run.updates.offset, timeout=50)
    p.push('q', 'k1')
    poll.join(60)
    check(poll.identities == [p.expected[-1]], '%s: a long poll returns the next update, while the relay isn\'t clean: '
                                               '%s' % (run.name, poll.identities))
    run.updates.confirm()
    p.push_all(['k0', 'k1', 'k2'], 'mqip')
    for slot in ['k0', 'k1', 'k2']:
        # one after another: posts of the supergroup, which the threads of a busy machine handled in another order, would
        # wait for a getChannelDifference, and this test holds it
        p.push('g', slot)
        run.deliver('while the clean point is waited for, %s' % slot, [x for x in p.expected if x != gap])
    state, delayed = restart_facts(run)
    check(state == 'preparing' and delayed == 0 and not lines_since(run, since, CLEAN) and
          not lines_since(run, since, PAUSED), '%s: nothing is paused before the clean point: %s' % (run.name, state))
    run.dc.send('release-query updates.getChannelDifference')
    run.dc.wait('released ')
    wait_line(run, since, CUT, 'the switch')
    check_switch_order(run, since)
    clean = lines_since(run, since, CLEAN)
    check('held updates of channels' in clean[0], '%s: the clean point waited for the held post: %s' % (
        run.name, text_of(clean)))
    finish_overlap(run, ['k0', 'k1', 'k2'], since, threads)
    finish_slow_run(run, ['k0', 'k1', 'k2'])


def scenario_slow_query_allowed_updates(run):
    """getUpdates changes the list of allowed updates, while #0 is waited for: the next instance has the new list, also
    for the copies of the relay, so that it returns none of the chosen inline results and polls, which the old one
    dropped. (The server handles these kinds at once, so the messages of a barrier come after them.)"""
    run.start_server()
    run.wait_ready()
    p = run.pushes
    slots = ['k0', 'k1', 'k2']
    p.push_all(slots)
    run.deliver('normal phase')
    threads = occupy_first_session(run, slots)
    since = request_restart(run)
    wait_line(run, since, EXCLUDED)
    wait_line(run, since, CLEAN)
    run.updates.fetch(0)

    def push_not_allowed():
        for slot in slots:
            for kind in 'ip':
                p.push(kind, slot)
                p.expected.pop()

    allowed = ['message', 'edited_message', 'channel_post', 'edited_channel_post', 'callback_query']
    answer = run.server.api('getUpdates', offset=run.updates.offset, allowed_updates=allowed)[0]
    check(answer['ok'] and threads[0].is_alive() and restart_facts(run) == ('preparing', 0),
          '%s: the list was changed during the wait: %s' % (run.name, answer))
    push_not_allowed()
    p.push_all(slots, 'mqcg')
    run.deliver('while #0 is waited for')
    push_not_allowed()
    release_first_session(run)
    push_not_allowed()
    wait_line(run, since, CUT, 'the switch')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'A online again and B connected')
    push_not_allowed()
    p.push_all(slots, 'mqcg')
    run.deliver('overlap')
    run.dc.send('release')
    run.dc.wait('released ')
    wait_line(run, since, 'Previous TDLib instance of bot', 'B after the close of A')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
    push_not_allowed()
    run.barrier(slots)
    answer = run.server.api('getUpdates', offset=run.updates.offset,
                            allowed_updates=allowed + ['chosen_inline_result', 'poll'])[0]
    check(answer['ok'] and not answer['result'], '%s: the other kinds are allowed again: %s' % (run.name, answer))
    p.push_all(slots)
    run.deliver('after the close of A')
    finish_slow_run(run, slots)


class WebhookReceiver:
    """The webhook of the bot: records the updates; while its gate is closed, the answers to the server wait."""

    def __init__(self, updates):
        self.gate = threading.Event()
        self.gate.set()
        self.waiting = 0
        receiver = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def do_POST(self):
                updates.record(json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0)))))
                receiver.waiting += 1
                receiver.gate.wait(120)
                receiver.waiting -= 1
                self.send_response(200)
                self.send_header('Content-Length', '0')
                self.end_headers()

            def log_message(self, *args):
                pass

        self.http_server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.http_server.daemon_threads = True
        self.url = 'http://127.0.0.1:%d/hook' % self.http_server.server_address[1]
        threading.Thread(target=self.http_server.serve_forever, daemon=True).start()

    def close(self):
        self.gate.set()
        self.http_server.shutdown()
        self.http_server.server_close()


def deliver_by_webhook(run, what):
    expected = list(run.pushes.expected)
    ok = True
    try:
        wait_for(lambda: set(expected) <= set(run.updates.received), 60, 'the updates')
    except AssertionError:
        ok = False
    run.note_editable()
    return check(ok, '%s: %s: every pushed update is sent to the webhook%s' % (
        run.name, what, '' if ok else '; missing %s' % sorted(set(expected) - set(run.updates.received), key=str)))


def scenario_slow_query_webhook(run):
    """A webhook keeps receiving, while #0 is waited for; it can be set and deleted meanwhile, which doesn't cancel the
    restart (until v10.3.7 it did); the pause waits for the answer of the webhook to the update being sent."""
    run.start_server()
    run.wait_ready()
    p = run.pushes
    slots = ['k0', 'k1', 'k2']
    p.push_all(slots)
    run.deliver('normal phase')
    receiver = WebhookReceiver(run.updates)

    def call(method, **params):
        answer = run.server.api(method, **params)[0]
        check(answer['ok'], '%s: %s: %s' % (run.name, method, answer))

    try:
        # the webhook is set before the restart
        run.updates.fetch(0)
        call('setWebhook', url=receiver.url, max_connections=1)
        p.push_all(slots)
        deliver_by_webhook(run, 'normal phase')
        for number in (1, 2):
            threads = occupy_first_session(run, slots)
            since = request_restart(run)
            wait_line(run, since, EXCLUDED)
            wait_line(run, since, CLEAN)
            p.push_all(slots)
            deliver_by_webhook(run, 'while #0 is waited for')
            if number == 2:
                # the webhook is deleted and set again during the wait
                call('deleteWebhook')
                p.push_all(slots)
                run.deliver('the webhook was deleted during the wait')
                run.updates.fetch(0)
                call('setWebhook', url=receiver.url, max_connections=1)
                p.push_all(slots)
                deliver_by_webhook(run, 'the webhook was set during the wait')
            check(threads[0].is_alive() and restart_facts(run) == ('preparing', 0) and
                  not lines_since(run, since, CANCEL) and not lines_since(run, since, PAUSED),
                  '%s: the webhook received all of them, while the request in A\'s #0 was unanswered: %s' % (
                      run.name, restart_facts(run)))
            # the webhook doesn't answer an update, when the pause starts
            receiver.gate.clear()
            p.push('m', 'k1')
            wait_for(lambda: receiver.waiting == 1, 30, 'the update being sent')
            p.push_all(slots)
            release_first_session(run)
            wait_line(run, since, PAUSED)
            check(restart_facts(run)[0] == 'pausing' and not lines_since(run, since, CUT),
                  '%s: the pause waits for the answer of the webhook' % run.name)
            receiver.gate.set()
            wait_line(run, since, CUT, 'the switch')
            wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'A online again and B connected')
            check_switch_order(run, since, 0)
            p.push_all(slots)
            deliver_by_webhook(run, 'overlap')
            run.dc.send('release')
            run.dc.wait('released ')
            wait_line(run, since, 'Previous TDLib instance of bot', 'B after the close of A')
            wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
            p.push_all(slots)
            deliver_by_webhook(run, 'after the close of A')
            check(not lines_since(run, since, CANCEL), '%s: the restart wasn\'t cancelled' % run.name)
        call('deleteWebhook')
    finally:
        receiver.close()
    run.updates.offset = max(run.updates.by_id) + 1
    finish_slow_run(run, slots)


def scenario_webhook_changes(run):
    """The webhook is changed in every restart of a series: during the wait for #0, which doesn't cancel the restart,
    and at a random moment around the end of the wait, which cancels it, if the change comes in the pause or is still
    being processed at its start. Whatever comes first, no update is lost or gets another identifier."""
    rnd = random.Random(int(os.environ.get('CONTINUATION_TEST_SEED', '1')))
    run.start_server()
    run.wait_ready()
    p = run.pushes
    slots = ['k0', 'k1', 'k2']
    p.push_all(slots)
    run.deliver('normal phase')
    receivers = [WebhookReceiver(run.updates), WebhookReceiver(run.updates)]
    urls = [receiver.url for receiver in receivers] + ['']
    outcomes = {}
    for number in range(8):
        threads = occupy_first_session(run, ['k0'])
        since = request_restart(run)
        wait_line(run, since, EXCLUDED)
        p.push_all(slots, 'mqicg')
        # the server allows one change of the webhook in a second
        wait_for(lambda: run.server.api('setWebhook', url=urls[number % 3], max_connections=1)[0]['ok'], 30,
                 'the change of the webhook')
        check(threads[0].is_alive() and restart_facts(run) == ('preparing', 0) and not lines_since(run, since, CANCEL),
              '%s: a change of the webhook doesn\'t end the wait' % run.name)
        delay = rnd.uniform(0, 0.03)
        time.sleep(1.01)

        def change():
            time.sleep(delay)
            while not run.server.api('setWebhook', url=urls[(number + 1) % 3], max_connections=1)[0]['ok']:
                time.sleep(0.1)

        changer = threading.Thread(target=change, daemon=True)
        changer.start()
        time.sleep(0.01)
        release_first_session(run)
        p.push_all(slots, 'mqicg')
        failure = 'Failed to restart TDLib instance of bot '
        wait_for(lambda: lines_since(run, since, CUT) or lines_since(run, since, failure), 60, 'the end of the restart')
        failed = lines_since(run, since, failure)
        outcome = re.search(r'\(reason (\w+)\)', failed[0]).group(1) if failed else 'finished'
        outcomes[outcome] = outcomes.get(outcome, 0) + 1
        if failed:
            wait_line(run, since, 'Send queries to the first main session again')
            wait_line(run, since, 'Stop the relay of updates of the bot: ')
        else:
            wait_line(run, since, 'Previous TDLib instance of bot', 'B after the close of A')
            wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
        changer.join(60)
        for thread in threads:
            thread.join(30)
    check(not set(outcomes) - {'finished', 'not_restartable', 'webhook_changed'},
          '%s: the outcomes of the restarts: %s' % (run.name, outcomes))
    wait_for(lambda: run.server.api('deleteWebhook')[0]['ok'], 60, 'deleteWebhook')
    for receiver in receivers:
        receiver.close()
    run.dc.send('release')
    quick_handover(run, slots)
    run.barrier(slots)
    run.check_exactly_once(is_ordered=False)
    run.check_common()
    run.stop()


def quick_handover(run, slots):
    """A handover without a held request, while updates are pushed."""
    p = run.pushes
    since = request_restart(run)
    p.push_all(slots)
    wait_line(run, since, CUT, 'the switch')
    p.push_all(slots)
    wait_line(run, since, 'Previous TDLib instance of bot', 'B after the close of A')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'B continues A\'s sessions')
    p.push_all(slots)
    run.deliver('a handover after it')
    check(not lines_since(run, since, CANCEL), '%s: the handover after it wasn\'t cancelled' % run.name)


def scenario_cancel_wait(run):
    """#0 stays busy until the deadline of the wait: the restart is cancelled, a logged failure; the bot gets its
    updates before, at and after the cancel, #0 gets queries again and the relay is stopped; then a second handover
    works."""
    run.start_server()
    run.wait_ready()
    p = run.pushes
    slots = ['k0', 'k1', 'k2']
    p.push_all(slots)
    run.deliver('normal phase')
    threads = occupy_first_session(run, slots)
    run.updates.fetch(0)
    # a long poll, which nothing answers before the cancel and which returns the first update after it
    poll = poll_in_thread(run, offset=run.updates.offset, timeout=50)
    since = request_restart(run)
    cancel = wait_line(run, since, CANCEL)
    check('the first main session didn\'t finish its queries in time' in cancel and threads[0].is_alive() and
          not lines_since(run, since, PAUSED),
          '%s: the wait is cancelled by its deadline, a logged failure, before anything is paused: %s' % (
              run.name, text_of([cancel])))
    wait_line(run, since, 'Send queries to the first main session again')
    wait_line(run, since, 'Stop the relay of updates of the bot: ')
    check(poll.is_alive(), '%s: the long poll isn\'t cut short by the wait and its cancel' % run.name)
    p.push('m', 'k1')
    poll.join(60)
    check(poll.identities == [p.expected[-1]], '%s: it returns the next update: %s' % (run.name, poll.identities))
    run.updates.confirm()
    p.push_all(slots)
    run.deliver('after the cancel')
    run.dc.send('release')
    run.dc.wait('released ')
    for thread in threads:
        thread.join(30)
    quick_handover(run, slots)
    finish_slow_run(run, slots)


def scenario_close_in_wait(run):
    """The method close and then a stop of the server, while #0 is waited for: the restart is cancelled and the relay
    stopped; the bot, which is created again, delivers every update once, also in a handover after it."""
    run.start_server()
    run.wait_ready()
    p = run.pushes
    slots = ['k0', 'k1', 'k2']
    p.push_all(slots)
    run.deliver('normal phase')
    for method in ('close', 'stop'):
        occupy_first_session(run, slots)
        since = request_restart(run)
        wait_line(run, since, EXCLUDED)
        wait_line(run, since, CLEAN)
        p.push_all(slots)
        run.deliver('while #0 is waited for')
        run.updates.fetch(0)
        # received by A, but not returned by getUpdates before the close; what A receives, when it is closing, a bot can
        # lose, as in vanilla TDLib: it isn't handed over by close
        p.push_all(slots, 'mq')
        wait_for(lambda: int(run.server.stats().get('pending_update_count', 0)) == 2 * len(slots), 30, 'the updates')
        if method == 'close':
            answer = run.server.api('close')[0]
            check(answer['ok'], '%s: close: %s' % (run.name, answer))
        else:
            check(run.server.stop() == 0, '%s: the server exits with the code 0' % run.name)
        check('closing' in wait_line(run, since, CANCEL), '%s: %s cancels the restart' % (run.name, method))
        # the journal of the relay, which has copies of what A delivered, is erased by the next handover at the latest;
        # otherwise the callback queries of this wait would be received twice after quick_handover
        wait_line(run, since, 'Close the relay of updates of the instance: ' if method == 'close' else
                  'Stop the relay of updates of the bot: ')
        check(not lines_since(run, since, PAUSED) and not lines_since(run, since, CUT),
              '%s: nothing was handed over' % run.name)
        run.dc.send('release')
        run.dc.wait('released ')
        created = len(run.lines(''))
        if method == 'stop':
            run.server.start()
        wait_for(lambda: run.server.api('getMe')[0]['ok'], 60, 'the bot created again')
        # at a cold start vanilla TDLib drops the updates, which it receives during its first getDifference
        wait_for(lambda: lines_since(run, created, 'Receive the update state with PTS ') +
                 lines_since(run, created, 'Receive the result of getDifference #'), 60, 'the first synchronization')
        run.wait_new_sessions(slots)
        p.push_all(slots)
        run.deliver('after the bot was created again')
        quick_handover(run, slots)
    finish_slow_run(run, slots)


def scenario_random_polls(run):
    """Handovers with a request in flight in #0 for a random time, while updates of random kinds are pushed to random
    sessions and a poller asks at random moments with random limits and timeouts, repeats requests with the old offset,
    breaks its connections before or after the answer and sends concurrent requests. The seed is CONTINUATION_TEST_SEED
    or 1."""
    seed = int(os.environ.get('CONTINUATION_TEST_SEED', '1'))
    handover_count = int(os.environ.get('CONTINUATION_TEST_HANDOVERS', '3'))
    rnd = random.Random(seed)
    poll_rnd = random.Random(seed + 1000000)
    run.start_server()
    run.wait_ready()
    p = run.pushes
    slots = ['k0', 'k1', 'k2']
    # the first posts of the channels alone: an update of a channel older than its first one is one of a cold start
    p.push_all(['k1'])
    run.deliver('normal phase')
    stop = threading.Event()
    counts = {'answered': 0, 'broken': 0, 'refused': 0}
    errors = []

    def poll_loop():
        # the only unconfirmed updates, which a request can repeat, are those of the last answer
        confirmed = run.updates.offset
        while not stop.is_set():
            is_repeated = poll_rnd.random() < 0.2
            params = {'offset': confirmed if is_repeated else run.updates.offset,
                      'limit': poll_rnd.choice([1, 2, 5, 100]), 'timeout': poll_rnd.choice([0, 0, 1, 1, 2])}
            confirmed = params['offset']
            kind = poll_rnd.random()
            if kind < 0.25:
                # the connection is broken at once, after a while or after the answer came, which is lost
                connection = send_broken_poll(run, **params)
                connection.settimeout(poll_rnd.choice([0.001, 0.02, 3]))
                try:
                    connection.recv(1)
                except OSError:
                    pass
                connection.close()
                counts['broken'] += 1
                continue
            concurrent = poll_in_thread(run, **params) if kind < 0.35 else None
            answer = run.server.api('getUpdates', **params)[0]
            if concurrent is not None:
                concurrent.join(60)
            if not answer['ok']:
                # another request of the poller is still active: "terminated by other getUpdates request"
                counts['refused'] += 1
                if answer.get('error_code') != 409:
                    errors.append(answer)
                continue
            counts['answered'] += 1
            for update in answer['result']:
                run.updates.record(update)
                run.updates.offset = max(run.updates.offset, update['update_id'] + 1)

    def push_random(count):
        for _ in range(count):
            run.note_editable()
            kind = rnd.choice('mqipcge')
            if kind != 'e' or p.not_edited():
                p.push(kind, rnd.choice(slots))
            time.sleep(rnd.choice([0, 0, 0.001, 0.005, 0.02]))

    poller = threading.Thread(target=poll_loop, daemon=True)
    poller.start()
    for number in range(handover_count):
        push_random(rnd.randrange(1, 20))
        threads = occupy_first_session(run, slots)
        since = request_restart(run)
        wait_line(run, since, EXCLUDED)
        push_random(rnd.randrange(0, 30))
        check(threads[0].is_alive() and not lines_since(run, since, PAUSED),
              '%s: handover %d: nothing is paused, while #0 is waited for' % (run.name, number + 1))
        release_first_session(run)
        while not lines_since(run, since, CUT):
            push_random(1)
        push_random(rnd.randrange(0, 40))
        run.dc.send('release')
        run.dc.wait('released ')
        while not lines_since(run, since, 'Previous TDLib instance of bot'):
            push_random(1)
        push_random(rnd.randrange(0, 10))
        check(not lines_since(run, since, CANCEL), '%s: handover %d is finished' % (run.name, number + 1))
    stop.set()
    poller.join(60)
    check(not errors and not poller.is_alive(), '%s: seed %d: the poller got only answers and conflicts: %s, %s' % (
        run.name, seed, counts, errors[:3]))
    run.deliver('seed %d' % seed)
    log('random_polls: seed %d: getUpdates was delayed for %s seconds' % (seed, ', '.join(re.findall(
        r'Delayed getUpdates of bot \d+ for ([\d.e+-]+) seconds', '\n'.join(run.lines('Delayed getUpdates of bot '))))))
    run.barrier(slots)
    run.check_exactly_once(is_ordered=False)
    run.check_common()
    run.stop()


def scenario_old_updates(run):
    slots = ['k0', 'k1', 'k2']
    run.start_server()
    run.wait_ready()
    p = run.pushes
    for slot in slots:
        for kind in 'mqi':
            p.push(kind, slot, option='lose_acks')
    run.deliver('the updates, which Telegram sends again later')
    old = list(p.expected)
    for slot in slots:
        run.dc.send('newer ' + slot)
        run.dc.wait('newer sent ')
    run.barrier(slots)
    before = {slot: session_id for slot, session_id, _, _ in run.dc.sessions() if slot in slots}
    threads = start_held_requests(run)
    run.server.stats('?restart=%d' % BOT_ID)
    release_first_session_request(run, threads)
    wait_for(lambda: run.lines('to a new TDLib instance: cut in'), 30, 'the switch')

    def skipped(tag):
        return [line for line in run.lines('Skip too old pushed updates of 1: ') if get_tag(line) == tag]
    # or, in a server without the fix, the failures of the sessions
    wait_for(lambda: len(skipped(TAG_A) + skipped(TAG_B)) >= len(old) or run.lines('Session failed: '), 60,
             'the old updates on the new connections')
    wait_for(lambda: set(slots) <= run.dc.live_slots(), 30, 'A online again and B connected')
    p.push_all(slots, 'mqipcg')
    run.deliver('overlap')
    run.dc.send('release')
    wait_for(lambda: run.lines('Previous TDLib instance of bot'), 60, 'B after the close of A')
    p.push_all(slots, 'mqipcg')
    run.deliver('after the close of A')
    run.barrier(slots)
    run.check_exactly_once()
    check(len(skipped(TAG_A)) == 6 and len(skipped(TAG_B)) == 3,
          'old_updates: A skipped the old updates of #1 and #2, and B those of #0, each of them once: %s' %
          text_of(skipped(TAG_A) + skipped(TAG_B)))
    texts = ' '.join(text_of(skipped(TAG_A)))
    check(all(texts.count(kind) == 2 for kind in ('updateNewMessage with server message ', 'updateBotCallbackQuery ',
                                                 'updateBotInlineSend ')) and str(USER_CHAT) not in texts,
          'old_updates: they are logged with their type, without the user')
    check(not run.lines('Session failed: '), 'old_updates: no session failed')
    after = {slot: session_id for slot, session_id, _, _ in run.dc.sessions() if slot in slots}
    check(before == after and len(before) == 3, 'old_updates: the bot still has its three sessions: %s' % after)
    closes = [line for line in run.lines(' main session_id ') if get_tag(line) == TAG_A and ' too old, ' in line]
    check(len([line for line in closes if ', 3 too old, ' in line]) == 2,
          'old_updates: the lines about the close of #1 and #2 have the number of them: %s' % text_of(closes))
    for thread in threads:
        thread.join(30)
    run.check_common()
    run.stop()


# the first identifiers of the chats, which the fake DC knows (fake_dc.cpp, ChatIds)
UNKNOWN_USER, UNKNOWN_BOT, UNKNOWN_GROUP, UNKNOWN_SUPERGROUP, UNKNOWN_CHANNEL = 6000000000, 7000000000, 8000000, \
    1100000000, 1200000000


def chat_id_of(ident):
    """The identifier of the chat in the Bot API."""
    if ident >= UNKNOWN_USER:
        return ident
    return -ident if ident < UNKNOWN_SUPERGROUP else -1000000000000 - ident


# the requests of cut_answers: (the query of TDLib, whose answer comes in the window, the method, the parameters by the
# identifier, the identifier, what the instance knows before it: nothing, the chat, or the chat before its new title)
CUT_REQUESTS = [
    ('users.getUsers', 'sendChatAction', lambda i: {'chat_id': i, 'action': 'typing'}, UNKNOWN_USER + 100, None),
    ('messages.getChats', 'sendChatAction', lambda i: {'chat_id': -i, 'action': 'typing'}, UNKNOWN_GROUP + 100, None),
    ('channels.getChannels', 'sendChatAction', lambda i: {'chat_id': chat_id_of(i), 'action': 'typing'},
     UNKNOWN_SUPERGROUP + 100, None),
    ('channels.getChannels', 'sendMessage', lambda i: {'chat_id': chat_id_of(i), 'text': 'text'},
     UNKNOWN_SUPERGROUP + 120, None),
    ('channels.getChannels', 'getChat', lambda i: {'chat_id': chat_id_of(i)}, UNKNOWN_CHANNEL + 100, None),
    ('contacts.resolveUsername', 'sendChatAction', lambda i: {'chat_id': '@name%d' % i, 'action': 'typing'},
     UNKNOWN_SUPERGROUP + 140, None),
    ('contacts.resolveUsername', 'sendChatAction', lambda i: {'chat_id': '@name%dbot' % i, 'action': 'typing'},
     UNKNOWN_BOT + 100, None),
    ('contacts.resolveUsername', 'getChat', lambda i: {'chat_id': '@name%d' % i}, UNKNOWN_USER + 120, None),
    ('channels.getChannels', 'copyMessage', lambda i: {'chat_id': USER_CHAT, 'from_chat_id': chat_id_of(i),
                                                       'message_id': 1}, UNKNOWN_CHANNEL + 120, None),
    ('users.getUsers', 'getUserProfilePhotos', lambda i: {'user_id': i}, UNKNOWN_USER + 140, None),
    ('channels.getParticipants', 'getChatAdministrators', lambda i: {'chat_id': chat_id_of(i)},
     UNKNOWN_SUPERGROUP + 160, 'chat'),
    ('contacts.resolveUsername', 'sendChatAction', lambda i: {'chat_id': '@name%d' % i, 'action': 'typing'},
     UNKNOWN_SUPERGROUP + 189, 'title'),
    ('channels.getParticipant', 'getChatMember', lambda i: {'chat_id': SUPERGROUP_CHAT, 'user_id': i},
     UNKNOWN_USER + 160, 'title')]


def cut_answers(run, is_cancelled):
    """All answers of CUT_REQUESTS and an update of every kind in one window between the cut and the commit. The bot has
    two main sessions, so that all queries are sent in #1, while #0 is excluded."""
    run.env = {'LD_PRELOAD': os.path.join(run.build_dir, 'librestart-test-hold-read.so'),
               'RESTART_TEST_HOLD_READ': run.work}
    run.start_server()
    wait_for(lambda: [line for line in run.lines('') if get_tag(line) == TAG_A and (
        'Receive the update state with PTS ' in line or 'Receive the result of getDifference #' in line)], 30,
             'the first synchronization of A')
    run.wait_new_sessions(['k0', 'k1'])
    p = run.pushes
    p.push('m', 'k1')
    run.deliver('normal phase')
    run.dc.send('chats')

    def ask(method, params):
        try:
            return run.server.api(method, **params)[0]
        except (OSError, http.client.HTTPException) as e:
            return {'ok': False, 'description': 'the server closed the connection: %r' % e}

    def normalize(answer, ident):
        # the creator of a supergroup is known from its identifier (fake_dc.cpp, chat_answer)
        return json.dumps(answer, sort_keys=True).replace(str(UNKNOWN_USER + 500000 + ident % 100000), 'CREATOR').replace(
            str(ident), 'ID')

    # the answers without a handover: the same requests about other chats
    expected = []
    for number, (query, method, get_params, ident, known) in enumerate(CUT_REQUESTS):
        for i in (ident, ident + 10):
            if known is not None:
                check(ask('sendChatAction', {'chat_id': chat_id_of(i), 'action': 'typing'})['ok'],
                      '%s: the instance knows %d' % (run.name, i))
            if known == 'title':
                run.dc.send('title %d New%d' % (i, i))
                run.dc.wait('titled %d' % i)
        expected.append(normalize(ask(method, get_params(ident + 10)), ident + 10))
    threads = occupy_first_session(run, ['k0', 'k1'])
    since = request_restart(run)
    wait_line(run, since, EXCLUDED)
    for query in sorted({request[0] for request in CUT_REQUESTS}):
        run.dc.send('hold %s' % query)
        run.dc.claim_all('query %s ' % query)
    answers = {}
    requests = []
    for number, (query, method, get_params, ident, _) in enumerate(CUT_REQUESTS):
        requests.append(threading.Thread(target=lambda number=number, method=method, params=get_params(ident):
                                         answers.__setitem__(number, ask(method, params)), daemon=True))
        requests[-1].start()
        event = run.dc.wait('query %s ' % query)[1]
        check(event.endswith(' k1'), '%s: the query of %s about %d is in flight in A\'s #1' % (run.name, method, ident))
    release_first_session(run)
    wait_line(run, since, 'Continue the restart of bot ')
    run.dc.send('port k1')
    port = run.dc.wait('port k1 ')[1].split()[-1]
    with open(os.path.join(run.work, 'arm.tmp'), 'w') as f:
        f.write(port)
    os.rename(os.path.join(run.work, 'arm.tmp'), os.path.join(run.work, 'arm'))
    # an update of every kind, the first message of a supergroup and a new user among them, then the answers
    stopped_user = UNKNOWN_USER + 1
    run.dc.send('kpush k1 %d 1' % stopped_user)
    run.dc.wait('kpushed ')
    p.push_all(['k1'], 'mgqipc')
    p.expected.append(('my_chat_member', stopped_user))
    run.dc.send('bpush k1 %d' % stopped_user)
    run.dc.wait('bpushed ')
    run.dc.send('release k1')
    run.dc.wait('released ')
    wait_for(lambda: os.path.exists(os.path.join(run.work, 'held')), 30, 'the held thread of the Sessions')
    # sent by the server, when it got the cut
    cut_line = 'name = "xrelease_first_main_session"'
    wait_line(run, since, cut_line)
    open(os.path.join(run.work, 'go'), 'w').close()
    end_line = CANCEL if is_cancelled else CUT
    wait_for(lambda: lines_since(run, since, end_line) or run.server.proc.poll() is not None, 30, 'the end of the cut')
    failed = run.lines('Check `')
    if not check(not failed and run.server.proc.poll() is None, '%s: the server works: %s' % (run.name, failed[:1])):
        return
    lines = run.lines('')[since:]
    cut = next(i for i, line in enumerate(lines) if cut_line in line)
    end = next(i for i, line in enumerate(lines) if end_line in line)
    count = len([line for line in lines[cut:end] if re.search(r'Sending result for request \d+: (?!ok )', line)])
    check(count >= len(CUT_REQUESTS), '%s: TDLib gave %d answers to the server between the cut and its end' % (
        run.name, count))
    for thread in requests:
        thread.join(30)
    for number, (query, method, _, ident, _) in enumerate(CUT_REQUESTS):
        answer = normalize(answers.get(number), ident)
        check(answer == expected[number], '%s: the answer to %s about %d after %s is the one without a handover%s' % (
            run.name, method, ident, query, '' if answer == expected[number] else ': %s, expected %s' % (
                answer, expected[number])))
    run.dc.send('release')
    for thread in threads:
        thread.join(30)
    if not is_cancelled:
        wait_for(lambda: run.lines('Previous TDLib instance of bot'), 60, 'B after the close of A')
    slots = ['k0', 'k1']
    run.wait_new_sessions(slots)
    p.push_all(slots, 'mgqipc')
    run.barrier(slots)
    run.check_exactly_once()
    run.check_common()
    run.stop()


def scenario_cut_answers(run):
    cut_answers(run, False)


def scenario_cut_answers_cancel(run):
    cut_answers(run, True)


class Send:
    """A request sendMessage, whose message the fake DC creates."""

    def __init__(self, run, chat_id, options='', what=''):
        self.run = run
        self.chat_id = chat_id
        self.what = '%s: a message to %s %s%s' % (
            run.name, 'the user' if chat_id == USER_CHAT else 'the supergroup', what, ', ' + options if options else '')
        # Telegram numbers all messages of a message box, so the detector of missing messages sees no gap
        kind = 'm' if chat_id == USER_CHAT else 'g'
        self.message_id = run.pushes.next_id[kind]
        run.pushes.next_id[kind] += 1
        self.text = 'text %d' % self.message_id
        self.answer = None
        run.dc.send(('send %d %s' % (self.message_id, options)).strip())
        self.thread = threading.Thread(target=self.request, daemon=True)
        self.thread.start()
        run.dc.wait('sent %d ' % self.message_id)

    def request(self):
        self.answer = self.run.server.api('sendMessage', chat_id=self.chat_id, text=self.text, http_timeout=60)[0]

    def finish(self):
        """The request is answered; the timeout only ends a test, which makes no progress."""
        self.thread.join(20)
        result = (self.answer or {}).get('result') or {}
        check(result.get('message_id') == self.message_id and result.get('text') == self.text and
              result.get('chat', {}).get('id') == self.chat_id,
              '%s is returned to the request%s' % (self.what, '' if result else ': %s' % self.answer))


def scenario_sends(run):
    slots = ['k0', 'k1', 'k2']
    p = run.pushes
    chats = [USER_CHAT, SUPERGROUP_CHAT]
    run.start_server()
    run.wait_ready()
    p.push('m', 'k1')
    run.deliver('before the cold start')
    run.updates.fetch(0)
    check(run.server.stop() == 0, '%s: the server was stopped' % run.name)
    run.dc.send('chats')  # the fake DC knows the supergroup, when the bot asks for it
    run.dc.send('hold updates.getDifference')
    run.dc.claim_all('query updates.getDifference ')
    line_count = len(run.lines(''))
    run.start_server()
    run.dc.wait('query updates.getDifference ')
    # the answer of Telegram is the only one, which can end the send: getDifference doesn't return the message
    send = Send(run, USER_CHAT, 'omit', 'during the first getDifference')
    send.finish()
    run.dc.send('release-query updates.getDifference')
    run.dc.wait('released ')
    run.wait_ready(line_count)
    since = len(run.lines(''))
    send = Send(run, SUPERGROUP_CHAT, 'postpone', 'whose PTS isn\'t known')
    send.finish()
    lines = lines_since(run, since, 'Confirm the send of server message ')
    check(len(lines) == 1 and re.search(
        r'Confirm the send of server message %d in a supergroup by a repeated answer with pts_count 0, PTS \d+, '
        r'current PTS 0, from ' % send.message_id, lines[0]),
          '%s: the log shows, that the repeated answer ended the send: %s' % (run.name, text_of(lines)))
    for options in ('', 'postpone'):
        for chat_id in chats:
            Send(run, chat_id, options, 'in the normal phase').finish()
            p.push_all(slots, 'mg')
    run.deliver('normal phase')
    count = len([event for event in run.dc.events if event[1].startswith('sent again ')])
    check(count == 3, '%s: TDLib repeated the %d postponed queries' % (run.name, count))

    # the answers are in flight at the cut: the messages exist, but A gets the answers only after the switch
    threads = occupy_first_session(run, slots, USER_CHAT + 1)
    since = request_restart(run)
    wait_line(run, since, EXCLUDED)
    sends = [Send(run, chat_id, '', 'with the answer in flight at the cut') for chat_id in chats]
    release_first_session(run)
    wait_line(run, since, CUT, 'the switch')
    p.push_all(slots, 'mg')
    run.dc.send('release-query messages.sendMessage')
    run.dc.wait('released ')
    for send in sends:
        send.finish()
    for thread in threads:
        thread.join(30)
    # B, whose getDifference and the repairs of whose PTS return the messages of both instances
    for options in ('postpone', ''):
        for chat_id in chats:
            Send(run, chat_id, options, 'in the overlap').finish()
            p.push_all(slots, 'mg')
    run.deliver('overlap')
    wait_line(run, since, 'Previous TDLib instance of bot', 'B after the close of A')
    run.dc.send('message-ids off')
    for options in ('postpone', ''):
        for chat_id in chats:
            Send(run, chat_id, options, 'after the close of A').finish()
            p.push_all(['k0'], 'mg')
    run.barrier(slots)
    run.check_exactly_once()
    run.check_common()
    run.stop()


def main():
    args = [arg for arg in sys.argv[1:] if not arg.startswith('--')]
    options = [arg for arg in sys.argv[1:] if arg.startswith('--')]
    if not args or any(arg not in ('--without-continuation', '--fail-if-skipped') for arg in options) or \
            any(name not in SCENARIOS for name in args[1:]):
        print(__doc__)
        sys.exit(2)
    with_continuation = '--without-continuation' not in options
    build_dir = os.path.abspath(args[0])
    binary = os.path.join(build_dir, 'telegram-bot-api')
    with open(binary, 'rb') as f:
        if b'XTEST_RSA_PUBLIC_KEY' not in f.read():
            print('SKIPPED: %s isn\'t built with the test-only patch handover/0007-test-only-trust-test-rsa-key.patch; '
                  'build the harness of handover/ (handover/README.md, "Offline tests")' % binary)
            sys.exit(1 if '--fail-if-skipped' in options else 0)
    names = args[1:] or (SCENARIOS if with_continuation else ['kinds'])
    settings = {
        'kinds': ('', []),
        'lifetime': ('retired_lifetime_seconds=3', []),
        'cancel_pause': ('ignore_relay_clean=1', ['--tdlib-restart-drain-timeout-seconds=3']),
        'cancel_cut': ('ignore_database_saved=1,cut_timeout_seconds=2', []),
        'relay_refused': ('fail_relay_updates=1', []),
        'successor_failure': ('fail_successor_init=2', []),
        'successor_takeover': ('fail_successor_at_query=2', []),
        'two_sessions': ('', []),
        'cold_start': ('', []),
        'slow_query': ('restart_continue_delay_seconds=3', []),
        'slow_query_two_sessions': ('restart_continue_delay_seconds=3', []),
        'slow_query_second_attempt': ('restart_continue_delay_seconds=3,fail_successor_init=1', []),
        'slow_query_gap': ('', []),
        'slow_query_allowed_updates': ('', []),
        'slow_query_webhook': ('', []),
        'webhook_changes': ('', []),
        'cancel_wait': ('', ['--tdlib-restart-drain-timeout-seconds=5']),
        'close_in_wait': ('', []),
        'random_polls': ('', []),
        'old_updates': ('', []),
        # the log of TDLib shows the order of its answers and of the steps of the cut
        'cut_answers': ('restart_continue_delay_seconds=1,cut_timeout_seconds=60', ['-v', '3']),
        'cut_answers_cancel': ('restart_continue_delay_seconds=1,cut_timeout_seconds=3,ignore_database_saved=1',
                               ['-v', '3']),
        'sends': ('', []),
    }
    two_session_scenarios = ('two_sessions', 'cut_answers', 'cut_answers_cancel')
    failed_scenarios = []
    for name in names:
        hooks, extra = settings[name]
        if not with_continuation and name != 'kinds':
            continue
        log('run scenario %s %s continuation' % (name, 'with' if with_continuation else 'without'))
        before = len([ok for ok, _ in checks if not ok])
        run = Run(build_dir, name, with_continuation, hooks, extra, 2 if name.endswith(two_session_scenarios) else 4)
        finished = False
        try:
            globals()['scenario_' + name](run)
            finished = True
        except Exception as e:  # noqa: B902
            check(False, '%s: %r' % (name, e))
        finally:
            failed = len([ok for ok, _ in checks if not ok]) > before or not finished
            run.close(keep=failed)
        if failed:
            failed_scenarios.append(name)
    failed = [what for ok, what in checks if not ok]
    print('\nALL %d CHECKS PASSED' % len(checks) if not failed else '\n%d CHECKS FAILED in %s' % (
        len(failed), ' '.join(failed_scenarios)))
    sys.exit(0 if not failed else 1)


if __name__ == '__main__':
    main()

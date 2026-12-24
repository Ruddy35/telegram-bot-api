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
once by its identity: a message by its chat and identifier, an edit by its chat, identifier and edit date, a callback
query by its identifier, a chosen inline result by its result identifier, a poll state by its poll, a channel post by
its channel and identifier. The kinds are a message of the private chat (the common message box), an edit of a message,
which the next instance never saw, an edit, whose date Telegram hides from users (edit_hide), a callback query, a chosen
inline result and a poll state (no sequence), a post of a broadcast channel and a message of a supergroup (the PTS of a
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

With --without-continuation (the test hook disable_session_continuation) only kinds runs: B opens new sessions, A is
closed with network as before, and nothing is pushed to A's sessions after its close (an update, which Telegram pushes
to them then, is lost; continuation-test C7 shows it).

Usage:
  python3 test/restart/continuation_test.py <build dir with telegram-bot-api and restart-test-fake-dc>
      [--without-continuation] [--fail-if-skipped] [<scenario> ...]
--fail-if-skipped makes a build without the test-only patch a failure (test/run_all.sh with a harness build).
"""
import os
import re
import shutil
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
             'successor_takeover', 'two_sessions', 'cold_start']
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
        """Returns [(slot, session_id, is_live, outbox size)]."""
        result = []
        for line in self.lines('sessions', 'sessions end'):
            _, slot, session_id, live, outbox = line.split()
            result.append((slot, int(session_id), live == '1', int(outbox)))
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
    """Receives updates with getUpdates and keeps their identities in their order."""

    def __init__(self, server):
        self.server = server
        self.offset = 0
        self.received = []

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
            self.received.append(identity(update))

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
        self.server = None
        self.updates = None
        self.pushes = Pushes(self.dc)
        self.sessions_a = {}

    def start_server(self):
        self.server = testlib.Server(os.path.join(self.build_dir, 'telegram-bot-api'), self.work, self.args,
                                     env={'XTEST_RSA_PUBLIC_KEY': self.public_key,
                                          'TELEGRAM_BOT_API_TEST_HOOKS': self.hooks})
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
        wait_for(lambda: {'k0', 'k1', 'k2'} <= self.dc.live_slots(), 30, 'the main sessions #0-#2')
        self.sessions_a = {}
        for slot, sid, live, _ in self.dc.sessions():
            if slot in ('k0', 'k1', 'k2') and live:
                self.sessions_a[slot] = sid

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

    def check_exactly_once(self, expected=None, allowed_duplicates=()):
        """Checks the oracle; allowed_duplicates are the documented residue of an emergency path, which may be
        received twice."""
        expected = self.pushes.expected if expected is None else expected
        received = self.updates.received
        duplicates = sorted({x for x in received if received.count(x) > 1 and x not in allowed_duplicates}, key=str)
        residue = sorted({x for x in received if received.count(x) > 1 and x in allowed_duplicates}, key=str)
        unexpected = sorted(set(received) - set(expected), key=str)
        missing = sorted(set(expected) - set(received), key=str)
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


def start_held_requests(run, count=3):
    """Requests held by the fake DC keep A online after the switch: requests to different chats are in flight in the
    main sessions with the fewest queries; returns the threads with their slots."""
    run.dc.send('hold messages.sendMessage')
    threads = []
    held = []
    for i in range(count):
        threads.append(threading.Thread(target=lambda chat_id=5000001 + i: held.append(run.server.api(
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
    wait_for(lambda: {'k0', 'k1', 'k2'} <= run.dc.live_slots(), 30, 'the sessions of the new instance')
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
    wait_for(lambda: {'k0', 'k1', 'k2'} <= run.dc.live_slots(), 30, 'the sessions of the new instance')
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
    }
    failed_scenarios = []
    for name in names:
        hooks, extra = settings[name]
        if not with_continuation and name != 'kinds':
            continue
        log('run scenario %s %s continuation' % (name, 'with' if with_continuation else 'without'))
        before = len([ok for ok, _ in checks if not ok])
        run = Run(build_dir, name, with_continuation, hooks, extra, 2 if name == 'two_sessions' else 4)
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

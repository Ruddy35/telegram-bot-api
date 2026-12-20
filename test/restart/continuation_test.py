#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Offline end-to-end test of a hot handover with session continuation (td-patch 0008; RESTARTS.md, "Session
continuation"): a real server with --tdlib-restart-hot-handover and real TDLib, whose both instances of the bot are
served by the fake DC of handover/fake_dc.h with the MTProto session layer of a server (restart-test-fake-dc
--handover). Without continuation the old instance A prepares the key of the new instance B by the key exchange with a
test RSA key, which TDLib trusts only with the test-only patch handover/0007-test-only-trust-test-rsa-key.patch, so
the test needs a build of the harness of handover/ (handover/README.md, "Offline tests"); with another build it is
skipped.

A uses the main sessions #0-#2 with the bound temporary keys of the database (k0-k2). With continuation the pause of
the server sends no new query to A's #0 and ends, when #0 has no query in flight (xfirst_main_session_idle); the cut
releases #0 (xrelease_first_main_session) before the database is copied, and B's main session #0 continues A's #0 on
k0 with its session_id; without continuation B's #0 uses the prepared key. B grows to 3 main sessions, when A is closed.
Three requests, which the fake DC holds, are sent before the restart; one of them in A's #0 is answered only after
the pause excluded #0 (the cut waits for it), the others keep A online after the switch. The fake DC pushes:
- M0 (message 30) and Q0 (callback query 1000) to A's session #1; A delivers both; the acknowledgements of Q0 are lost,
  as if A hadn't acknowledged it before its close;
- Q1 (1001) to A's session #1 during the cut, while A is offline; A gets it after the cut; its acknowledgements are lost;
- M1 (31) to A's session #1 after the switch; B's getDifference returns it too;
- M3 (33) twice to A's session #1, under two PTS, and once to B's session #0 (the S13 double push across instances);
- Q3 (1003) to A's session #0 after its release (with continuation), queued for it, and B's continued #0 gets it;
- Q2 (1002) and M2 (32) to A's session #2 in the overlap, while A is online; getDifference never returns M2; with
  continuation A copies them to B through the relay of td-patch 0008 (report RC2, step 3), so both instances get them,
  and the server delivers each once.
A request held by the fake DC keeps A online after the switch, until the pushes of the overlap are made. Then A is
closed with its network on (the gate of report RC2), B continues A's sessions #1 and #2, and the fake DC sends again
what A didn't acknowledge (Q0, Q1). Checks: getUpdates returns every message and query exactly once; B's continued
session #1 drops the repeats of Q0 and Q1, which A received, by their msg_id (td-patch 0008 hands over the duplicate
checkers of A's session), and B's line about its continued session #1 counts at least 2 repeated updates; the query ring
of the server skips only the relay copies of the queries, which A received after the relay started (Q1, Q2), never Q0;
the relay lines of TDLib: A relays and reaches the clean point before the cut, B subscribes and stops the relay after
A's close; A never disables its network before its close; the log lines of the hand-over and the continuation; the fake
DC sees no second live connection of a session (the model of AUTH_KEY_DUPLICATED) and B keeps the session_ids of A's
sessions #1 and #2; no error is logged.

With --without-continuation (the test hook disable_session_continuation) B opens new sessions, A is closed with network
as before (an update, which Telegram pushes to A's sessions after its close, is lost; continuation-test C7 shows it),
and nothing is repeated.

Usage:
  python3 test/restart/continuation_test.py <build dir with telegram-bot-api and restart-test-fake-dc>
      [--without-continuation] [--fail-if-skipped]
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
from testlib import BOT_ID, TOKEN, metric_by_label, wait_for  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCHEME = os.path.join(ROOT, 'td', 'td', 'generate', 'scheme')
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

    def __init__(self, build_dir, bot_dir, key_file):
        self.proc = subprocess.Popen(
            [os.path.join(build_dir, 'restart-test-fake-dc'), bot_dir, str(BOT_ID),
             os.path.join(SCHEME, 'telegram_api.tl'), os.path.join(SCHEME, 'mtproto_api.tl'), '--handover', key_file],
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
        """Returns (time, line) of the first unclaimed line, which starts with the prefix, and claims it."""
        deadline = time.time() + timeout
        with self.condition:
            while True:
                for event in self.events:
                    if not event[2] and event[1].startswith(prefix):
                        event[2] = True
                        return event[0], event[1]
                left = deadline - time.time()
                if left <= 0:
                    raise AssertionError('timeout waiting for the fake DC line %r; last lines: %s' %
                                         (prefix, [e[1] for e in self.events[-10:]]))
                self.condition.wait(left)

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


class Updates:
    """Receives updates with getUpdates and keeps them as (kind, identifier) in their order."""

    def __init__(self, server):
        self.server = server
        self.offset = 0
        self.received = []

    def fetch(self, timeout=1):
        answer, _ = self.server.api('getUpdates', offset=self.offset, timeout=timeout)
        assert answer['ok'], answer
        for update in answer['result']:
            self.offset = update['update_id'] + 1
            if 'message' in update:
                self.received.append(('message', update['message']['message_id']))
            elif 'callback_query' in update:
                self.received.append(('callback_query', int(update['callback_query']['id'])))
            else:
                self.received.append(('other', update['update_id']))

    def wait(self, expected, timeout=30):
        """Fetches until every expected (kind, identifier) is received or the timeout expires."""
        deadline = time.time() + timeout
        while not set(expected) <= set(self.received) and time.time() < deadline:
            self.fetch()
        return set(expected) <= set(self.received)


def server_lines(server, text):
    with open(os.path.join(server.work, 'log.txt'), errors='replace') as f:
        return [line for line in f.read().splitlines() if text in line]


def get_tag(line):
    match = re.search(r'\]\[#([^\]]*)\]', line)
    return match.group(1) if match else None


def line_time(line):
    return float(line.split('][')[2])


def main():
    args = [arg for arg in sys.argv[1:] if not arg.startswith('--')]
    if len(args) != 1 or any(arg not in ('--without-continuation', '--fail-if-skipped')
                             for arg in sys.argv[1:] if arg.startswith('--')):
        print(__doc__)
        sys.exit(2)
    with_continuation = '--without-continuation' not in sys.argv
    build_dir = os.path.abspath(args[0])
    binary = os.path.join(build_dir, 'telegram-bot-api')
    with open(binary, 'rb') as f:
        if b'XTEST_RSA_PUBLIC_KEY' not in f.read():
            print('SKIPPED: %s isn\'t built with the test-only patch handover/0007-test-only-trust-test-rsa-key.patch; '
                  'build the harness of handover/ (handover/README.md, "Offline tests")' % binary)
            sys.exit(1 if '--fail-if-skipped' in sys.argv else 0)
    work = tempfile.mkdtemp(prefix='telegram-bot-api-continuation-test-')
    bot_dir = os.path.join(work, TOKEN)
    os.makedirs(bot_dir)
    key_file = os.path.join(work, 'fake-dc-rsa.pem')
    dc = FakeDc(build_dir, bot_dir, key_file)
    tag_a = '%d.1' % BOT_ID
    tag_b = '%d.2' % BOT_ID
    finished = False
    try:
        dc.wait('port ')
        with open(key_file) as f:
            public_key = f.read()
        hooks = 'disable_session_continuation=1' if not with_continuation else ''
        server = testlib.Server(binary, work, ['--tdlib-restart-hot-handover', '--tdlib-restart-cooldown-seconds=1'],
                                env={'XTEST_RSA_PUBLIC_KEY': public_key, 'TELEGRAM_BOT_API_TEST_HOOKS': hooks})
        with server:
            log('server started in %s, %s continuation' % (work, 'with' if with_continuation else 'without'))
            check(server.api('getMe')[0]['ok'], 'getMe')
            updates = Updates(server)
            updates.fetch(0)
            wait_for(lambda: {'k0', 'k1', 'k2'} <= dc.live_slots(), 30, 'the main sessions #0-#2 of A')
            sessions_a = {slot: session_id for slot, session_id, _, _ in dc.sessions() if slot in ('k0', 'k1', 'k2')}
            log('A uses the main sessions #0-#2 on the keys k0-k2: %s' % sessions_a)
            # B's main session #0: A's #0 continued on k0, or without continuation the key, which A prepared
            b_slot = 'k0' if with_continuation else 's'

            # a bot drops the updates, which it receives during its first synchronization after its start
            dc.wait('query updates.getState')
            time.sleep(1)

            # M0 and Q0 to A's session #1; A delivers both; Q0 stays unacknowledged
            dc.send('mpush k1 30')
            dc.wait('mpushed 30 ')
            dc.send('qpush k1 1000 lose_acks')
            dc.wait('qpushed 1000 ')
            check(updates.wait([('message', 30), ('callback_query', 1000)]), 'A delivers M0 and Q0: %s' %
                  updates.received)

            # active requests keep A online after the switch: three requests to three chats are in flight in the main
            # sessions with the fewest queries; Q1 is pushed, when A's session #1 is offline in the cut
            dc.send('hold messages.sendMessage')
            held = []
            threads = []
            for i in range(3):
                threads.append(threading.Thread(target=lambda chat_id=5000001 + i: held.append(server.api(
                    'sendMessage', chat_id=chat_id, text='held', http_timeout=120)[0]), daemon=True))
                threads[-1].start()
                _, event = dc.wait('query messages.sendMessage ')
                threads[-1].slot = event.split()[-1]
            held_slots = [thread.slot for thread in threads]
            log('the held requests are in flight in %s' % held_slots)
            check(any(slot in ('k1', 'k2') for slot in held_slots), 'a held request is in flight in A\'s #1 or #2')
            dc.send('qpush-offline k1 1001 lose_acks')
            check(int(server.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1, 'restart requested')
            if with_continuation and 'k0' in held_slots:
                # the pause ends only after #0 has no query in flight: the request in #0 is answered after the pause
                # sent no new query to #0
                wait_for(lambda: server_lines(server, 'Send no new queries to the first main session'), 30,
                         'the exclusion of #0')
                dc.send('release k0')
                dc.wait('released ')
            _, event = dc.wait('qpushed 1001 ', 30)
            check(event.endswith(' offline') and str(sessions_a['k1']) in event,
                  'Q1 is queued for A\'s session #1 in the cut: %s' % event)
            wait_for(lambda: server_lines(server, 'to a new TDLib instance: cut in'), 30, 'the switch')
            wait_for(lambda: {'k1', 'k2', b_slot} <= dc.live_slots(), 30, 'A online again and B connected')
            check(not server_lines(server, 'Disable network of retired TDLib instance'),
                  'A never disables its network before its close')

            # the overlap: M1 to A; M3 twice to A under two PTS and once to B
            dc.send('mpush k1 31')
            dc.wait('mpushed 31 ')
            for _ in range(2):
                dc.send('mpush k1 33')
                dc.wait('mpushed 33 ')
            dc.send('mpush %s 33' % b_slot)
            _, event = dc.wait('mpushed 33 ')
            log('M3 to B: %s' % event)
            check(updates.wait([('callback_query', 1001), ('message', 31), ('message', 33)]),
                  'Q1, M1 and M3 are delivered: %s' % updates.received)

            if with_continuation:
                # Q3 to A's released #0: queued for it, B's continued #0 gets it (td-patch 0008)
                dc.send('qpush k0 1003')
                _, event = dc.wait('qpushed 1003 ')
                check(str(sessions_a['k0']) in event and updates.wait([('callback_query', 1003)]),
                      'Q3, pushed to A\'s #0 after its release, reaches B\'s continued #0: %s' % event)
            # A stays online until its close: Q2 and M2 are pushed to A's session #2 before the held request is
            # released; with continuation A copies them to B through the relay, and the server delivers each once
            dc.send('qpush k2 1002')
            dc.send('mpush k2 32 omit')
            if not with_continuation:
                check(updates.wait([('callback_query', 1002), ('message', 32)]),
                      'A delivers Q2 and M2: %s' % updates.received)
            dc.send('release')
            dc.wait('released ')
            for thread in threads:
                thread.join(30)
            log('the held requests were answered: %s' % held)
            q2_time, q2 = dc.wait('qpushed 1002 ', 30)
            _, m2 = dc.wait('mpushed 32 ', 30)
            check(not q2.endswith(' offline') and not m2.endswith(' offline') and str(sessions_a['k2']) in q2 and
                  str(sessions_a['k2']) in m2, 'Q2 and M2 are pushed to A\'s session #2: %s, %s' % (q2, m2))
            closes = wait_for(lambda: server_lines(server, 'Close retired TDLib instance of bot'), 30, 'the close of A')
            offline = server_lines(server, 'Disable network of retired TDLib instance of bot')
            check(not offline and len(closes) == 1 and get_tag(closes[0]) == tag_a and
                  ', offline for ' not in closes[0] and 'lifetime' not in closes[0],
                  'A didn\'t disable its network and was closed with network by its gate: %s %s' % (offline, closes))
            log('Q2 was pushed %.3f seconds before A closed' % (line_time(closes[0]) - q2_time))
            wait_for(lambda: server_lines(server, 'Previous TDLib instance of bot'), 30, 'B after the close of A')

            queries = (1000, 1001, 1002, 1003) if with_continuation else (1000, 1001, 1002)
            expected = [('message', m) for m in (30, 31, 32, 33)] + [('callback_query', q) for q in queries]
            delivered = updates.wait(expected, 20)
            time.sleep(2)  # repeats would come now
            updates.fetch(1)
            received = updates.received
            check(delivered and sorted(received) == sorted(expected),
                  'getUpdates returns every message and query exactly once: %s' % received)

            values = server.metrics()
            repeated = metric_by_label(values, 'tgbotapi_bot_repeated_queries_total', 'type', bot=BOT_ID)
            total = metric_by_label(values, 'tgbotapi_repeated_queries_total', 'type')
            skip_lines = server_lines(server, 'Skip repeated callback_query ')
            if with_continuation:
                skipped = {int(m.group(1)) for m in (re.search(r'Skip repeated callback_query (\d+) ', line)
                                                     for line in skip_lines) if m}
                check(skipped <= {1001, 1002} and 1000 not in skipped,
                      'B never receives Q0 again, which A received before the relay and didn\'t acknowledge: its '
                      'continued session #1 drops its msg_id; the query ring skips only the relay copies of Q1 and Q2, '
                      'which A received after the relay started: %s' % sorted(skipped))
                relay = server_lines(server, 'Relay updates of the bot; wait for ')
                clean = server_lines(server, 'Reach the clean point of the relay of updates of the bot')
                subscribed = server_lines(server, 'Subscribe to the relay of updates of the bot: take ')
                stopped = server_lines(server, 'Stop the relay of updates of the bot: ')
                cut = server_lines(server, 'to a new TDLib instance: cut in')
                all_lines = server_lines(server, '')
                check(relay and clean and get_tag(relay[0]) == tag_a and cut and
                      all_lines.index(clean[0]) < all_lines.index(cut[0]),
                      'A relays its pushes from the pause and reaches the clean point before the cut: %s' %
                      [line.split('\t')[-1] for line in relay + clean[:1]])
                check(len(subscribed) == 1 and get_tag(subscribed[0]) == tag_b and len(stopped) == 1 and
                      get_tag(stopped[0]) == tag_b,
                      'B subscribed to the relay and stopped it after the close of A: %s' %
                      [line.split('\t')[-1] for line in subscribed + stopped])
            else:
                check(not repeated and not skip_lines, 'nothing is repeated without continuation: %s' % repeated)
            outcomes = metric_by_label(values, 'tgbotapi_bot_repeated_message_outcomes_total', 'outcome', bot=BOT_ID)
            check(outcomes.get('already_queued', 0) >= 1,
                  'the second copy of M3 in A is skipped as already queued: %s' % outcomes)

            hand_over = server_lines(server, 'Hand over session_id ')
            continued = server_lines(server, 'Continue session_id ')
            log('%d "Hand over" lines of A, %d "Continue" lines of B' % (len(hand_over), len(continued)))
            sessions = dc.sessions()
            for slot in ('k0', 'k1', 'k2'):
                ids = {session_id for s, session_id, _, _ in sessions if s == slot}
                if with_continuation:
                    check(ids == {sessions_a[slot]}, 'B continues A\'s session on %s: %s' % (slot, ids))
                elif slot != 'k0':
                    check(len(ids) == 2, 'B opens a new session on %s: %s' % (slot, ids))
            if with_continuation:
                release = server_lines(server, 'Release the first main session')
                released = server_lines(server, ', released by the running instance')
                cut = server_lines(server, 'to a new TDLib instance: cut in')
                check(len(release) == 1 and len(released) == 1 and get_tag(released[0]) == tag_a and len(cut) == 1 and
                      server_lines(server, '').index(released[0]) < server_lines(server, '').index(cut[0]),
                      'A released #0 at the cut before the commit: %s' % [line.split('\t')[-1] for line in released])
                check(not server_lines(server, 'Prepared temporary key') and
                      server_lines(server, ': the next instance continues the first main session'),
                      'no key is prepared for B, whose #0 continues A\'s #0')
            if with_continuation:
                check(len(hand_over) >= 2 and all(get_tag(line) == tag_a for line in hand_over) and
                      len(continued) >= 2 and all(get_tag(line) == tag_b for line in continued),
                      'A hands its sessions over, and B continues them')
            else:
                check(not hand_over and not continued, 'nothing is handed over without the option')
            events = dc.lines('events', 'events end')
            duplicates = [line for line in events if line.startswith('event duplicate ')]
            check(not duplicates, 'no session has two live connections: %s' % duplicates)
            check(not server_lines(server, 'while closing'), 'A dropped nothing while closing')
        check(server.proc.returncode == 0, 'the server exits with the code 0')
        if with_continuation:
            # B's continued session #1 closed with the server: the line counts the updates dropped as repeated
            closes1 = server_lines(server, 'Close continued main session_id %s ' % sessions_a['k1'])
            repeated1 = [int(m.group(1)) for m in (re.search(r' (\d+) repeated,', line) for line in closes1) if m]
            check(repeated1 and max(repeated1) >= 2,
                  'B\'s continued session #1 dropped the repeats of Q0 and Q1 by their msg_id: %s' %
                  [line.split('\t')[-1] for line in closes1])
        errors = [line for line in server_lines(server, '') if line.startswith(('[ 0]', '[ 1]'))]
        check(not errors, 'no errors are logged: %s' % errors[:5])
        finished = True
    finally:
        dc.close()
        if finished and all(ok for ok, _ in checks):
            shutil.rmtree(work, ignore_errors=True)
        else:
            log('the working directory is kept: %s' % work)
    failed = [what for ok, what in checks if not ok]
    print('\nALL %d CHECKS PASSED' % len(checks) if not failed else '\n%d CHECKS FAILED' % len(failed))
    sys.exit(0 if not failed else 1)


if __name__ == '__main__':
    main()

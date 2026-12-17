#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Offline end-to-end test of the log lines and counters of repeated and recovered messages (METRICS.md, "Repeated
and recovered messages") and of the log tag of TDLib instances (RESTARTS.md, "Log messages"): a real server with real
TDLib receives updates from the fake DC of handover/fake_dc.h (restart-test-fake-dc), which writes the database of the
test bot with fake keys and is its SOCKS5 proxy.

The fake DC pushes the update with PTS 103 of message 31 twice and the update with PTS 102 never, so that TDLib applies
both copies, because the sum of their pts_count is the span from the local PTS 101 (the mechanism of td-patch 0005's
warning "Apply <n> updates ... which repeat ..."; handover/wire_test.cpp, S13), and gives the server the message twice.
The test checks that the server logs the repeat with its first receipt and its outcome "queued as update <id>", where
<id> is the update_id of the second copy, which getUpdates returns, and counts the outcome. 11 more copies of the
message must be counted, but only 9 of them logged with their outcomes, because a bot logs at most 10 such lines in 60
seconds, and the next logged line must report the 2 suppressed ones. Then a message, which is missing for 60 seconds
and received later, must be logged as recovered; the bot's own message, which TDLib gives again as updateNewMessage of
an outgoing message, must be logged with the first receipt send_succeeded and the outcome "skipped: outgoing"; after a
restart the new TDLib instance must have the number 2 in its log tag and log a repeat of a message received by instance
1 with that first receipt; and a repeat, whose update allowed_updates excludes, must get the outcome "not queued". It
takes about 70 seconds.

Usage:
  cmake --build <build dir> --target telegram-bot-api restart-test-fake-dc
  python3 test/restart/repeated_message_test.py <build dir>
"""
import os
import queue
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
OUTCOMES = ['queued', 'not_queued', 'skipped', 'deduplicated', 'not_update', 'dropped', 'unknown']
checks = []


def log(*args):
    print('[%.3f]' % (time.time() % 1000), *args, flush=True)


def check(condition, what):
    log('%s: %s' % ('OK' if condition else 'FAILED', what))
    checks.append((bool(condition), what))
    return condition


class FakeDc:
    """The process of restart-test-fake-dc: commands to its stdin, events from its stdout."""

    def __init__(self, build_dir, bot_dir):
        self.proc = subprocess.Popen(
            [os.path.join(build_dir, 'restart-test-fake-dc'), bot_dir, str(BOT_ID),
             os.path.join(SCHEME, 'telegram_api.tl'), os.path.join(SCHEME, 'mtproto_api.tl')],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self.events = queue.Queue()
        self.history = []
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.proc.stdout:
            self.events.put(line.rstrip('\n'))

    def wait(self, prefix, timeout=30):
        """Returns the first event since the last wait, which starts with the prefix."""
        deadline = time.time() + timeout
        while True:
            try:
                event = self.events.get(timeout=max(0.0, deadline - time.time()))
            except queue.Empty:
                raise AssertionError('timeout waiting for the fake DC event %r' % prefix)
            self.history.append(event)
            if event.startswith(prefix):
                return event

    def send(self, command):
        self.proc.stdin.write(command + '\n')
        self.proc.stdin.flush()

    def push(self, message_id, pts, command='push'):
        self.send('%s %d %d' % (command, message_id, pts))
        event = self.wait('push')
        assert event == 'pushed %d %d' % (message_id, pts), (event, self.history[-20:])

    def close(self):
        if self.proc.poll() is None:
            try:
                self.send('quit')
                self.proc.wait(10)
            except (OSError, subprocess.TimeoutExpired):
                self.proc.kill()
                self.proc.wait()


def get_message_updates(server, offset, count, timeout=15):
    """Returns at least count updates after offset with messages, as [(update_id, message_id)]."""
    result = []
    deadline = time.time() + timeout
    while len(result) < count and time.time() < deadline:
        answer, _ = server.api('getUpdates', offset=offset, timeout=1)
        assert answer['ok'], answer
        for update in answer['result']:
            result.append((update['update_id'], update['message']['message_id']))
            offset = update['update_id'] + 1
    return result


def bot_lines(server, text):
    """Returns the log lines of the server, which contain the text."""
    with open(os.path.join(server.work, 'log.txt'), errors='replace') as f:
        return [line for line in f.read().splitlines() if text in line]


def get_tag(line):
    match = re.search(r'\]\[#([^\]]*)\]', line)
    return match.group(1) if match else None


def seconds_before(line, text):
    """Returns the number before the last occurrence of the text in the line."""
    return float(line[:line.rfind(text)].rsplit(' ', 1)[-1])


def wait_line(server, text, timeout=15):
    return wait_for(lambda: bot_lines(server, text), timeout, 'the log line %r' % text)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    build_dir = os.path.abspath(sys.argv[1])
    work = tempfile.mkdtemp(prefix='telegram-bot-api-repeated-message-test-')
    bot_dir = os.path.join(work, TOKEN)
    os.makedirs(bot_dir)
    dc = FakeDc(build_dir, bot_dir)
    tag1 = '%d.1' % BOT_ID
    tag2 = '%d.2' % BOT_ID
    finished = False
    try:
        dc.wait('port ')
        with testlib.Server(os.path.join(build_dir, 'telegram-bot-api'), work) as server:
            log('server started in %s' % work)
            answer, _ = server.api('getMe')
            check(answer['ok'], 'getMe: %s' % answer)
            dc.wait('query updates.getState')
            answer, _ = server.api('getUpdates', timeout=0)
            check(answer['ok'] and answer['result'] == [], 'no updates before the first push: %s' % answer)

            # message 30 sets the starting number of the detector
            dc.push(30, 101)
            updates = get_message_updates(server, 0, 1)
            check([m for _, m in updates] == [30], 'message 30 is delivered: %s' % updates)
            offset = updates[-1][0] + 1 if updates else 0

            # the update with PTS 103 twice, the one with PTS 102 never: TDLib applies both copies
            dc.push(31, 103)
            dc.push(31, 103)
            updates = get_message_updates(server, offset, 2)
            check([m for _, m in updates] == [31, 31], 'message 31 is delivered twice: %s' % updates)
            chain = wait_line(server, 'Apply 2 updates with PTS from 101 to 103 in process_all_pending_pts_updates, '
                                      'which repeat 1 PTS: 103 (server message 31) and miss 1 PTS: 102')
            check(len(chain) == 1 and get_tag(chain[0]) == tag1,
                  'TDLib logs the inexact chain with the tag of instance 1: %s' % chain)
            repeat = wait_line(server, 'Bot %d received message 31 again: ' % BOT_ID)
            expected = re.compile(r'\tBot %d received message 31 again: source new_incoming, instance 1 \(active\), '
                                  r'incoming, phase normal, highest message 31; first receipt: source new_incoming, '
                                  r'instance 1, \d+\.\d{3} seconds ago$' % BOT_ID)
            check(len(repeat) == 1 and expected.search(repeat[0]) and get_tag(repeat[0]) == tag1 and
                  repeat[0].startswith('[ 2]'), 'the repeat is logged as a warning of instance 1: %s' % repeat)
            outcome = wait_line(server, 'Bot %d handled message 31 received again by instance 1: ' % BOT_ID)
            second_id = updates[1][0] if len(updates) == 2 else None
            check(len(outcome) == 1 and outcome[0].endswith(': queued as update %s' % second_id) and
                  get_tag(outcome[0]) == tag1,
                  'the outcome is the update_id %s of the second copy: %s' % (second_id, outcome))
            values = server.metrics()
            check(metric_by_label(values, 'tgbotapi_bot_repeated_message_outcomes_total', 'outcome', bot=BOT_ID) ==
                  {'queued': 1}, 'the outcome of the bot is counted')
            check(metric_by_label(values, 'tgbotapi_repeated_message_outcomes_total', 'outcome') ==
                  {outcome_name: 1 if outcome_name == 'queued' else 0 for outcome_name in OUTCOMES},
                  'the server totals of outcomes')
            check(metric_by_label(values, 'tgbotapi_bot_repeated_messages_total', 'phase', bot=BOT_ID) ==
                  {'normal': 1} and metric_by_label(values, 'tgbotapi_bot_checked_messages_total', 'source',
                                                    bot=BOT_ID) == {'new_incoming': 3},
                  'the repeat is counted in the phase normal')
            if updates:
                offset = updates[-1][0] + 1

            # 11 more copies with new PTS: the period of 60 seconds of the limit of 10 lines of a bot started with the
            # repeat above, so the repeats of 9 copies and their outcomes are logged and 2 repeats are only counted
            for pts in range(104, 115):
                dc.push(31, pts)
            updates = get_message_updates(server, offset, 11)
            check([m for _, m in updates] == [31] * 11, 'the 11 copies of message 31 are delivered: %s' % updates)
            offset = updates[-1][0] + 1 if updates else offset
            repeat_text = 'Bot %d received message 31 again: source new_incoming, instance 1 ' % BOT_ID
            outcome_text = 'Bot %d handled message 31 received again by instance 1: ' % BOT_ID
            wait_for(lambda: len(bot_lines(server, outcome_text)) >= 10, 15, '10 outcome lines')
            values = server.metrics()  # the outcomes are counted, before getUpdates returns the copies
            repeats = bot_lines(server, repeat_text)
            outcomes = bot_lines(server, outcome_text)
            check(len(repeats) == 10 and not any('suppressed' in line for line in repeats) and
                  [line.rsplit(' ', 1)[-1] for line in outcomes[1:]] == [str(u) for u, _ in updates[:9]],
                  'the repeats of the first 9 copies are logged with their outcomes: %d repeat lines, %s' %
                  (len(repeats), [line.rsplit(': ', 1)[-1] for line in outcomes]))
            check(metric_by_label(values, 'tgbotapi_bot_repeated_message_outcomes_total', 'outcome', bot=BOT_ID) ==
                  {'queued': 12} and
                  metric_by_label(values, 'tgbotapi_bot_repeated_messages_total', 'phase', bot=BOT_ID) ==
                  {'normal': 12}, 'all 12 repeats and their outcomes are counted')

            # message 32 is missing for 60 seconds after message 33, then it is received: recovered
            dc.push(33, 115)
            updates = get_message_updates(server, offset, 1)
            check([m for _, m in updates] == [33], 'message 33 is delivered: %s' % updates)
            offset = updates[-1][0] + 1 if updates else offset
            missing = wait_line(server, 'Bot %d is missing 1 message 32 of private chats and basic groups: phase '
                                        'normal, cause unseen' % BOT_ID, 75)
            time.sleep(1.5)  # the recovered line tells the time since the declaration
            dc.push(32, 116)
            updates = get_message_updates(server, offset, 1)
            check(len(missing) == 1 and [m for _, m in updates] == [32],
                  'message 32 is declared missing and delivered later: %s' % updates)
            offset = updates[-1][0] + 1 if updates else offset
            recovered = wait_line(server, 'Bot %d received message 32 declared missing: ' % BOT_ID)
            expected = re.compile(r'\tBot %d received message 32 declared missing: phase normal, cause unseen, '
                                  r'declared \d+\.\d{3} seconds ago; source new_incoming, instance 1 \(active\); 2 '
                                  r'earlier lines about repeated or recovered messages were suppressed$' % BOT_ID)
            check(len(recovered) == 1 and expected.search(recovered[0]) and get_tag(recovered[0]) == tag1 and
                  1.5 <= seconds_before(recovered[0], ' seconds ago;') < 30,
                  'the recovered message is logged in the next period with the 2 suppressed lines: %s' % recovered)
            values = server.metrics()
            check(metric_sum(values, 'tgbotapi_bot_missing_messages_total', bot=BOT_ID, phase='normal',
                             cause='unseen') == 1 and
                  metric_sum(values, 'tgbotapi_bot_recovered_messages_total', bot=BOT_ID, phase='normal',
                             cause='unseen') == 1, 'the missing and the recovered message are counted')

            # the bot's own message: updateMessageSendSucceeded, then updateNewMessage of the same outgoing message
            dc.send('sent 34 117')
            answer, _ = server.api('sendMessage', chat_id=5000001, text='message 34')  # the text of the fake DC
            check(answer['ok'] and answer['result']['message_id'] == 34, 'the bot sends message 34: %s' % answer)
            dc.push(34, 118, 'outgoing')
            repeat = wait_line(server, 'Bot %d received message 34 again: ' % BOT_ID)
            check(len(repeat) == 1 and repeat[0].endswith(
                '\tBot %d received message 34 again: source new_outgoing, instance 1 (active), outgoing, phase normal, '
                'highest message 34; first receipt: source send_succeeded, instance 1, %s seconds ago' %
                (BOT_ID, repeat[0].rsplit(', ', 1)[-1].split()[0])),
                'the bot\'s own message received again is logged: %s' % repeat)
            outcome = wait_line(server, 'Bot %d handled message 34 received again by instance 1: ' % BOT_ID)
            check(len(outcome) == 1 and outcome[0].endswith(': skipped: outgoing'),
                  'the outcome of the own message is "skipped: outgoing": %s' % outcome)

            # a restart: the new TDLib instance has the number 2; a message received by instance 1 is received again
            check(int(server.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1, 'restart requested')
            dc.wait('query updates.getDifference')
            logged_in = wait_line(server, 'Logged in as @GroupAnonymousBot')
            check([get_tag(line) for line in logged_in] == [tag1, tag2],
                  'each instance logs in with its tag: %s' % logged_in)
            dc.push(31, 119)
            updates = get_message_updates(server, offset, 1)
            check([m for _, m in updates] == [31], 'message 31 is delivered again by instance 2: %s' % updates)
            repeat = wait_line(server, 'Bot %d received message 31 again: source new_incoming, instance 2' % BOT_ID)
            expected = re.compile(r'\tBot %d received message 31 again: source new_incoming, instance 2 \(active\), '
                                  r'incoming, phase restart, highest message 34; first receipt: source new_incoming, '
                                  r'instance 1, \d+\.\d{3} seconds ago$' % BOT_ID)
            check(len(repeat) == 1 and expected.search(repeat[0]) and get_tag(repeat[0]) == tag2 and
                  60 <= seconds_before(repeat[0], ' seconds ago') < 300,
                  'the repeat by instance 2 has the first receipt of instance 1: %s' % repeat)
            outcome = wait_line(server, 'Bot %d handled message 31 received again by instance 2: ' % BOT_ID)
            check(len(outcome) == 1 and updates and outcome[0].endswith(': queued as update %d' % updates[0][0]),
                  'the outcome of the repeat by instance 2: %s' % outcome)
            offset = updates[-1][0] + 1 if updates else offset

            # a repeat, whose update allowed_updates excludes, isn't queued; then the default allowed_updates again
            answer, _ = server.api('getUpdates', offset=offset, timeout=0, allowed_updates=['callback_query'])
            check(answer['ok'] and answer['result'] == [], 'allowed_updates excludes messages: %s' % answer)
            dc.push(31, 120)
            outcome = wait_line(server, 'Bot %d handled message 31 received again by instance 2: not ' % BOT_ID)
            repeat = bot_lines(server, 'Bot %d received message 31 again: source new_incoming, instance 2' % BOT_ID)
            check(len(outcome) == 1 and outcome[0].endswith(': not queued: filtered by allowed_updates or failed') and
                  len(repeat) == 2, 'the outcome of the excluded repeat is "not queued": %s' % outcome)
            last_phase = repeat[-1].split(', phase ', 1)[-1].split(',', 1)[0] if len(repeat) == 2 else None
            answer, _ = server.api('getUpdates', offset=offset, timeout=0, allowed_updates=[])
            check(answer['ok'] and answer['result'] == [], 'the excluded repeat isn\'t an update: %s' % answer)
            dc.push(35, 121)
            updates = get_message_updates(server, offset, 1)
            check([m for _, m in updates] == [35], 'with the default allowed_updates message 35 is delivered: %s' %
                  updates)

            values = server.metrics()
            outcomes = {'queued': 13, 'not_queued': 1, 'skipped': 1}
            check(metric_by_label(values, 'tgbotapi_bot_repeated_message_outcomes_total', 'outcome', bot=BOT_ID) ==
                  outcomes, 'the outcomes of the bot: %s' % metric_by_label(
                      values, 'tgbotapi_bot_repeated_message_outcomes_total', 'outcome', bot=BOT_ID))
            check(metric_by_label(values, 'tgbotapi_repeated_message_outcomes_total', 'outcome') ==
                  {outcome_name: outcomes.get(outcome_name, 0) for outcome_name in OUTCOMES},
                  'the server totals of outcomes')
            phases = {'normal': 13, 'restart': 1}
            if last_phase in phases:
                phases[last_phase] += 1
            check(metric_by_label(values, 'tgbotapi_bot_repeated_messages_total', 'phase', bot=BOT_ID) == phases,
                  'the repeats by phase: %s' % phases)
            tags = set()
            for line in bot_lines(server, '[#'):
                tags.add(get_tag(line))
            check(tags == {tag1, tag2}, 'every line of the bot has the tag of its instance: %s' % sorted(tags))
        check(server.proc.returncode == 0, 'the server exits with the code 0')
        errors = [line for line in bot_lines(server, '') if line.startswith(('[ 0]', '[ 1]'))]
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

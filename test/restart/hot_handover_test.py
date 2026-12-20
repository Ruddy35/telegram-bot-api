#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Offline integration tests of hot handovers of bots to a new TDLib instance during graceful restarts
(--tdlib-restart-hot-handover; RESTARTS.md, "Hot handover").

With the option every restart is a hot handover. The databases of the test bots are marked as databases of bots, for
which the Telegram server allows 4 main sessions (restart-test-fake-auth with session_count), so that the old instance
prepares the temporary key of the new one; hot_one_session tests bots with 1 main session, which use no temporary
keys. Without network access the old instance can't prepare the key, so every handover continues without it after the
timeout of the key step, which the test hook successor_key_timeout_seconds of TELEGRAM_BOT_API_TEST_HOOKS shortens; a
prepared key is tested only live. Offline the new instance never connects to Telegram, so after the switch requests go to the
old instance until the timeout of the test hook successor_connect_timeout_seconds. Every scenario also has the checks of
restart_test.TestServer: the server exits with the code 0 and logs no errors.

Usage:
  cmake --build <build dir> --target telegram-bot-api restart-test-fake-auth restart-test-fake-updates
  python3 test/restart/hot_handover_test.py <build dir> [scenario]...
"""
import http.client
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import traceback

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import restart_test  # noqa: E402
import testlib  # noqa: E402
from restart_test import (Hook, Load, call_in_thread, check_no_missing_messages, log,  # noqa: E402
                          server_failed_reasons, start_hanging_request)
from testlib import BOT2_ID, BOT_ID, TOKEN, TOKEN2, metric_by_label, metric_sum, wait_for  # noqa: E402

# log lines of a hot handover (RESTARTS.md, "Hot handover")
L0 = 'Start graceful restart of TDLib instance of bot'
L1 = 'Prepared temporary key for the next TDLib instance of bot'
L2 = 'Failed to prepare temporary key for the next TDLib instance of bot'
L3 = 'to a new TDLib instance: cut in'
L4 = 'to a new TDLib instance for restart in'
L5 = 'Close retired TDLib instance of bot'
L6 = 'Previous TDLib instance of bot'
# the line of a restart, which was decided to be a usual one; with the option it must never appear
L7 = 'without hot handover: '
L8 = 'Skip temporary key for the next TDLib instance of bot'
ROUTE = 'Route requests of bot'
COLD = 'Closed TDLib instance of bot'
OPTION_ERROR = 'Failed to set an option of hot handovers'
RECREATED = 'Create the new TDLib instance of bot'
CLOSED_OLD = 'Close the old TDLib instance of bot'
SUCCESSOR_FAILED = ('Failed to restart TDLib instance of bot %d: the new TDLib instance failed to start '
                    '(reason successor_failed)' % BOT_ID)
# the close of the old instance: network off, a quiet wait, the close (RESTARTS.md, "Phases", Drain)
RETIRED_OFFLINE = 'Disable network of retired TDLib instance of bot'
RETIRED_ONLINE = 'Enable network of retired TDLib instance of bot'
RETIRED_FAILED = 'Failed to disable network of retired TDLib instance of bot'
RETIRED_BUSY_HOOK = 'Take retired TDLib instance for busy because of a test hook'

KEY_TIMEOUT_HOOK = 'successor_key_timeout_seconds=0.5'
# the key step of td-patch 0004 runs only without session continuation: with it the next instance continues the main
# session #0 of the old one, which the cut releases (td-patch 0008), so the step is skipped; the scenarios of the key
# step disable continuation with this test hook
NO_CONTINUATION_HOOK = 'disable_session_continuation=1'
# the line of the key step skipped, because the next instance continues the first main session
L8_FIRST_SESSION = ': the next instance continues the first main session'
# the new instance never connects offline, so requests go to the old instance until this timeout after the switch
HOOKS = KEY_TIMEOUT_HOOK + ',successor_connect_timeout_seconds=1'


def line_time(line):
    return float(line.split('][')[2])


def offline_seconds(line):
    """Returns the time, for which the old instance was offline before its close, or None."""
    match = re.search(r', offline for ([0-9.e-]+) seconds', line)
    return float(match.group(1)) if match else None


def line_tag(line):
    return restart_test.LOG_TAG.match(line).group(1)


def route_seconds(line):
    """Returns the time from the switch to the routing of requests to the new instance."""
    return float(re.search(r' ([0-9.e-]+) seconds after the switch: (connected|timeout)$', line).group(1))


def failed_reasons(values, bot_id=BOT_ID):
    """Returns {reason: count} of the cancelled restarts of the bot."""
    return metric_by_label(values, 'tgbotapi_bot_tdlib_failed_restarts_total', 'reason', bot=bot_id)


def key_steps(values, bot_id=BOT_ID):
    """Returns {result: count} of the key steps of hot handovers of the bot."""
    return metric_by_label(values, 'tgbotapi_bot_handover_key_steps_total', 'result', bot=bot_id)


def retired_age(values, bot_id=BOT_ID):
    """Returns the age of the old instance of the bot, or None if the bot has no old instance."""
    return values.get(('tgbotapi_bot_retired_instance_age_seconds', frozenset({('bot', str(bot_id))})))


def check_no_retired(values):
    """Checks that no old instance is alive."""
    assert metric_sum(values, 'tgbotapi_tdlib_retired_instances') == 0
    assert not [key for key in values if key[0] == 'tgbotapi_bot_retired_instance_age_seconds'], values


def saved_options(binlog):
    """Returns the names of the options saved in the database of a stopped server."""
    result = subprocess.run([os.path.join(restart_test.BUILD_DIR, 'restart-test-fake-auth'), binlog, '--print-options'],
                            check=True, capture_output=True, text=True)
    return set(result.stdout.split())


class HotServer(restart_test.TestServer):
    """A server with --tdlib-restart-hot-handover and test bots, which may open 4 main sessions."""

    def __init__(self, name, args=(), update_count=0, hooks=HOOKS, session_count=4, hot=True, **kwargs):
        env = dict(kwargs.pop('env', None) or {})
        if hooks:
            env['TELEGRAM_BOT_API_TEST_HOOKS'] = hooks
        args = (['--tdlib-restart-hot-handover'] if hot else []) + ['--tdlib-restart-cooldown-seconds=1'] + list(args)
        super().__init__(name, args, update_count, env=env, session_count=session_count, **kwargs)
        self.hot = hot
        self.killed = False

    def __exit__(self, *exc):
        if self.killed and exc[0] is None:
            return  # the test killed the server
        super().__exit__(*exc)
        if exc[0] is None and self.hot:
            # with the option a restart is never a usual one
            assert self.count(COLD) == 0 and self.count(L7) == 0, (self.lines(COLD), self.lines(L7))
        if exc[0] is None:
            # every commit is followed by the switch, unless the server was stopped
            assert self.count(L4) <= self.count(L3), (self.count(L3), self.count(L4))
            # requests are routed to the new instance once per switch, offline after the timeout, and the old instance
            # isn't closed by itself before
            routes = self.lines(ROUTE)
            assert len(routes) <= self.count(L4) and all(line.endswith(': timeout') for line in routes), routes
            assert self.count(L5) <= len(routes), (self.lines(L5), routes)

    def lines(self, text):
        return [line for line in self.log_lines() if text in line]

    def count(self, text):
        return len(self.lines(text))

    def wait_handovers(self, count, timeout=60):
        wait_for(lambda: self.count(L4) >= count and self.restart_count() >= count, timeout, '%d handovers' % count)

    def wait_retired_closed(self, count, timeout=60):
        wait_for(lambda: self.count(L6) >= count, timeout, '%d closed old instances' % count)

    def bot_dir(self, token=TOKEN):
        return os.path.join(self.work, token)

    def pointer(self, token=TOKEN):
        path = os.path.join(self.bot_dir(token), 'db')
        if not os.path.isfile(path):
            return None
        with open(path) as f:
            return f.read()

    def cut_times(self):
        return [float(re.search(r'cut in ([0-9.e-]+) seconds', line).group(1)) for line in self.lines(L3)]

    def wait_preparing(self):
        wait_for(lambda: self.stats().get('tdlib_restart_state') == 'preparing', 30, 'the key step')


def get_updates_once(server, first, count, timeout=60):
    """Receives updates from first by small requests until count updates are received."""
    received = []
    offset = first
    deadline = time.time() + timeout
    while len(received) < count and time.time() < deadline:
        result, _ = server.api('getUpdates', offset=offset, limit=3, timeout=1)
        assert result['ok'], result
        received.extend(u['update_id'] for u in result['result'])
        if result['result']:
            offset = result['result'][-1]['update_id'] + 1
    return received


def scenario_hot_key_timeout():
    """The key step with the production timeout of 10 seconds doesn't pause the bot: requests are answered at once and a
    long polling request isn't answered early; then the handover continues without the key. Without session
    continuation, the only case of the key step."""
    with HotServer('hot_key_timeout', hooks=NO_CONTINUATION_HOOK) as server:
        assert server.api('getMe')[0]['ok']
        thread, holder = call_in_thread(server.api, 'getUpdates', timeout=3)
        time.sleep(0.2)
        start_time = time.time()
        assert server.request_restart() == 1
        server.wait_preparing()
        assert metric_sum(server.metrics(), 'tgbotapi_bot_tdlib_restart_in_progress') == 1
        latencies = []
        while time.time() < start_time + 6:
            result, latency = server.api('getMe')
            assert result['ok'], result
            latencies.append(latency)
            time.sleep(0.05)
        assert server.stats().get('tdlib_restart_state') == 'preparing'
        thread.join(10)
        result, latency = holder['result']
        log('getMe during the key step: %d requests, max latency %.3f; long polling answered in %.2f seconds' %
            (len(latencies), max(latencies), latency))
        assert result['ok'] and result['result'] == [] and 2.5 < latency < 4.5, (result, latency)
        assert max(latencies) < 0.5, max(latencies)
        server.wait_handovers(1, 30)
        # the old instance is alive until requests are routed to the new one 5 seconds after the switch
        values = server.metrics()
        assert metric_sum(values, 'tgbotapi_tdlib_retired_instances') == 1
        assert 0 <= retired_age(values) < 4.9, retired_age(values)
        line = server.lines(L2)[0]
        key_time = float(re.search(r' in ([0-9.e-]+) seconds: timeout$', line).group(1))
        log('the key step timed out in %.2f seconds' % key_time)
        assert 9.9 < key_time < 11, line
        assert server.count(L1) == 0 and server.count(L7) == 0 and server.count(L8) == 0
        server.wait_retired_closed(1)
        check_no_retired(server.metrics())
        route = server.lines(ROUTE)[0]
        log('requests were routed to the new instance %.2f seconds after the switch' % route_seconds(route))
        assert 4.9 < route_seconds(route) < 6 and line_time(server.lines(L5)[0]) >= line_time(route), route
        assert server.pointer() == '1' and os.path.isfile(os.path.join(server.bot_dir(), '1', 'td.binlog'))
        assert server.api('getMe')[0]['ok']
        values = server.check_request_metrics()
        assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 1
        assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 0
        assert metric_sum(values, 'tgbotapi_bot_tdlib_restart_in_progress') == 0
        assert key_steps(values) == {'timeout': 1} and failed_reasons(values) == {}, values


def scenario_hot_key_cancel():
    """close, logOut and the server shutdown cancel the key step with the reason closing; setWebhook during it
    doesn't. Without session continuation, the only case of the key step."""
    with HotServer('hot_key_cancel_close', hooks='successor_key_timeout_seconds=5,' + NO_CONTINUATION_HOOK) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_preparing()
        result, _ = server.api('close')
        assert result['ok'], result
        wait_for(lambda: server.failed_restart_count() >= 1, 30, 'cancelled restart')
        assert server.count('Failed to restart TDLib instance of bot %d: closing (reason closing)' % BOT_ID) == 1
        assert server.restart_count() == 0 and server.count(L3) == 0
        wait_for(lambda: server.api('getMe')[0]['ok'], 30, 'getMe after close')
        # the failure is counted for the bot with the reason closing, but the closed bot is removed with its metrics
        # milliseconds later, so the failure stays only in the metric of the server
        values = server.metrics()
        assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 1
        assert failed_reasons(values) == {} and key_steps(values) == {}, values
        assert server_failed_reasons(values) == {'closing': 1}, server_failed_reasons(values)

    with HotServer('hot_key_cancel_logout', hooks='successor_key_timeout_seconds=5,' + NO_CONTINUATION_HOOK) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_preparing()
        # offline TDLib can't send auth.logOut, so the request isn't answered and the bot keeps its metrics until the
        # server is stopped
        call_in_thread(server.api, 'logOut', http_timeout=120)
        wait_for(lambda: server.failed_restart_count() >= 1, 30, 'cancelled restart')
        assert server.count('Failed to restart TDLib instance of bot %d: logging out (reason closing)' % BOT_ID) == 1
        # a cancelled key step has no result
        time.sleep(5.5)
        values = server.metrics()
        assert server.restart_count() == 0 and server.count(L3) == 0 and server.count(L2) == 0
        assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 1
        assert failed_reasons(values) == {'closing': 1} and key_steps(values) == {}, values
        assert server_failed_reasons(values) == {'closing': 1}, server_failed_reasons(values)

    hook = Hook()
    try:
        with HotServer('hot_key_cancel_webhook', hooks='successor_key_timeout_seconds=3,' + NO_CONTINUATION_HOOK,
                       update_count=5) as server:
            assert server.api('getMe')[0]['ok']
            server.request_restart()
            server.wait_preparing()
            assert server.api('setWebhook', url=hook.url, secret_token='secret')[0]['ok']
            server.wait_handovers(1)
            wait_for(lambda: len(hook.received) >= 5, 30, 'updates delivered by the new instance')
            assert all(count == 1 for count in hook.received.values()), hook.received
            info = server.api('getWebhookInfo')[0]['result']
            assert info['url'] == hook.url and info['pending_update_count'] == 0, info
            assert hook.secret_tokens == {'secret'}, hook.secret_tokens
            assert server.failed_restart_count() == 0
            values = server.metrics()
            assert key_steps(values) == {'timeout': 1} and failed_reasons(values) == {}, values
    finally:
        hook.close()

    with HotServer('hot_key_cancel_shutdown', hooks='successor_key_timeout_seconds=30,' + NO_CONTINUATION_HOOK) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_preparing()
        start_time = time.time()
        assert server.stop() == 0
        log('the server was stopped in %.2f seconds' % (time.time() - start_time))
        assert time.time() - start_time < 15


def scenario_hot_inflight():
    """An active request is finished by the old instance, which is closed by its lifetime limit, while requests are
    served by the old instance until the routing timeout and then by the new one; a second handover of the bot starts
    only after the old instance is closed."""
    with HotServer('hot_inflight', hooks=HOOKS + ',retired_lifetime_seconds=4') as server:
        assert server.api('getMe')[0]['ok']
        thread, holder = call_in_thread(server.api, 'sendMessage', http_timeout=300, chat_id=123456789, text='test')
        time.sleep(1)
        load = Load(server, ['getMe'], threads=4)
        assert server.request_restart() == 1
        server.wait_handovers(1)
        assert server.pointer() == '1' and os.path.isfile(os.path.join(server.bot_dir(), '1', 'td.binlog'))
        time.sleep(0.5)
        assert server.count(L5) == 0, 'the old instance was closed with an active request'
        assert server.request_restart() == 1
        wait_for(lambda: server.count(L5) >= 1, 15, 'the lifetime limit')
        assert 'because of the lifetime limit' in server.lines(L5)[0], server.lines(L5)
        # the network of the old instance is disabled only when it is idle, so never before its active request is
        # finished
        assert server.count(RETIRED_OFFLINE) == 0 and offline_seconds(server.lines(L5)[0]) is None, \
            server.lines(RETIRED_OFFLINE)
        thread.join(30)
        result = holder['result'][0]
        log('the active request was finished with', result)
        assert not result['ok'] and 'error_code' in result, result
        server.wait_retired_closed(1)
        server.wait_handovers(2)
        starts = server.lines(L0)
        assert line_time(starts[1]) >= line_time(server.lines(L5)[0]), 'one handover of a bot at a time'
        server.wait_retired_closed(2)
        assert server.pointer() == '0'
        assert 'because of the lifetime limit' not in server.lines(L5)[1]
        # the second old instance was idle: offline, then closed
        offline = server.lines(RETIRED_OFFLINE)
        assert len(offline) == 1 and line_tag(offline[0]) == '%d.2' % BOT_ID, offline
        assert line_time(offline[0]) <= line_time(server.lines(L5)[1]) and offline_seconds(server.lines(L5)[1]) >= 0.1
        load.finish()
        assert max(load.latencies) < 1.0, max(load.latencies)
        assert server.failed_restart_count() == 0
        log('cuts took %s seconds' % ', '.join('%.3f' % t for t in server.cut_times()))
        time.sleep(0.5)
        server.check_request_metrics()


def scenario_hot_retired_close():
    """The old instance is closed as an ordinary restart closes an instance: when requests go to the new instance and
    the old one is idle, it disables its network, waits 0.1 seconds without TDLib updates and closes, so that TDLib never
    acknowledges an update to the server, which it drops at the close. If it is busy after the wait, it enables the
    network again, at most twice; the third round closes it with the network disabled. If the network can't be
    disabled, it is closed with network as before; if TDLib answers after the timeout, the network is enabled again.
    Without session continuation it is closed with network as before."""
    with HotServer('hot_retired_close') as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        server.wait_retired_closed(1)
        offline, closes, routes = server.lines(RETIRED_OFFLINE), server.lines(L5), server.lines(ROUTE)
        assert len(offline) == 1 and len(closes) == 1 and len(routes) == 1, (offline, closes, routes)
        log(offline[0].split('\t')[-1])
        log(closes[0].split('\t')[-1])
        assert line_tag(offline[0]) == line_tag(closes[0]) == '%d.1' % BOT_ID, (offline, closes)
        assert offline[0].endswith(', round 1'), offline
        assert line_time(routes[0]) <= line_time(offline[0]) <= line_time(closes[0]), (routes, offline, closes)
        seconds = offline_seconds(closes[0])
        assert seconds is not None and 0.1 <= seconds < 1.0, closes
        assert line_time(closes[0]) - line_time(offline[0]) >= 0.1, (offline, closes)
        assert 'busy' not in closes[0] and 'lifetime' not in closes[0], closes
        for text in (RETIRED_ONLINE, RETIRED_FAILED, RETIRED_BUSY_HOOK):
            assert server.count(text) == 0, server.lines(text)
        assert server.api('getMe')[0]['ok']

    # busy after the quiet wait: the network is enabled again after the first rounds, and the last round closes offline
    for rounds in (1, 3):
        with HotServer('hot_retired_close_busy_%d' % rounds, hooks=HOOKS + ',retired_busy_rounds=%d' % rounds) as server:
            assert server.api('getMe')[0]['ok']
            server.request_restart()
            server.wait_handovers(1)
            server.wait_retired_closed(1)
            steps = [line for line in server.log_lines()
                     if RETIRED_OFFLINE in line or RETIRED_ONLINE in line or L5 in line]
            kinds = ['off' if RETIRED_OFFLINE in line else 'on' if RETIRED_ONLINE in line else 'close' for line in steps]
            expected = ['off', 'on'] * min(rounds, 2) + ['off', 'close']
            log('busy rounds %d: %s' % (rounds, kinds))
            assert kinds == expected, (kinds, steps)
            assert [line.rsplit(' ', 1)[-1] for line in steps if RETIRED_OFFLINE in line] == \
                [str(i + 1) for i in range(len(expected) // 2)], steps
            assert server.count(RETIRED_BUSY_HOOK) == rounds, server.lines(RETIRED_BUSY_HOOK)
            close = steps[-1]
            assert offline_seconds(close) >= 0.1, close
            assert ('busy after the last round offline' in close) == (rounds >= 3), close
            assert server.count(RETIRED_FAILED) == 0 and 'lifetime' not in close, close

    # the network isn't disabled: closed with network, as before
    with HotServer('hot_retired_close_fallback', hooks=HOOKS + ',fail_disable_retired_network=1') as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        server.wait_retired_closed(1)
        offline, failed, closes = server.lines(RETIRED_OFFLINE), server.lines(RETIRED_FAILED), server.lines(L5)
        assert len(offline) == 1 and len(failed) == 1 and len(closes) == 1, (offline, failed, closes)
        assert failed[0].endswith(': test hook; close it with network'), failed
        assert line_time(offline[0]) <= line_time(failed[0]) <= line_time(closes[0]), (offline, failed, closes)
        assert offline_seconds(closes[0]) is None and 'lifetime' not in closes[0], closes
        assert server.api('getMe')[0]['ok']

    # the answer comes after the timeout: the network is enabled again, and the instance is closed with network
    with HotServer('hot_retired_close_late', hooks=HOOKS + ',late_retired_network_answer=1') as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        server.wait_retired_closed(1)
        steps = [line for line in server.log_lines()
                 if RETIRED_OFFLINE in line or RETIRED_FAILED in line or RETIRED_ONLINE in line or L5 in line]
        log('late answer: %s' % [line.split('\t')[-1] for line in steps])
        assert len(steps) == 4 and RETIRED_OFFLINE in steps[0] and RETIRED_FAILED in steps[1] and \
            RETIRED_ONLINE in steps[2] and L5 in steps[3], steps
        assert re.search(r': no answer in 5(\.0*)? seconds; close it with network$', steps[1]), steps
        assert steps[2].endswith(' back, because it was disabled after the timeout'), steps
        assert offline_seconds(steps[3]) is None and 'lifetime' not in steps[3], steps
        assert server.api('getMe')[0]['ok']

    # without session continuation the old instance is closed with network, as before: the updates, which the Telegram
    # server queued for its sessions while it was offline, would be lost
    with HotServer('hot_retired_close_without_continuation', hooks=HOOKS + ',disable_session_continuation=1') as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        server.wait_retired_closed(1)
        closes = server.lines(L5)
        log(closes[0].split('\t')[-1])
        assert len(closes) == 1 and offline_seconds(closes[0]) is None and 'lifetime' not in closes[0], closes
        for text in (RETIRED_OFFLINE, RETIRED_ONLINE, RETIRED_FAILED):
            assert server.count(text) == 0, server.lines(text)
        assert server.api('getMe')[0]['ok']


def scenario_hot_continuation_option():
    """The option xcontinue_main_sessions of td-patch 0008, with which the new instance continues the main sessions
    of the old one, is set at every start of an instance with --tdlib-restart-hot-handover, unless
    --tdlib-restart-no-session-continuation or the test hook disable_session_continuation is given; otherwise it is
    reset, because TDLib saves options in its database."""
    server = HotServer('hot_continuation_option')
    with server:
        assert server.api('getMe')[0]['ok']
    binlog = os.path.join(server.bot_dir(), 'td.binlog')
    assert 'xcontinue_main_sessions' in saved_options(binlog), saved_options(binlog)
    cases = [(['--tdlib-restart-hot-handover', '--tdlib-restart-no-session-continuation'], HOOKS),
             (['--tdlib-restart-hot-handover'], HOOKS + ',disable_session_continuation=1'),
             (['--tdlib-restart-hot-handover'], HOOKS),
             ([], HOOKS)]
    for args, hooks in cases:
        expected = '--tdlib-restart-hot-handover' in args and 'disable' not in hooks and len(args) == 1
        restarted = testlib.Server(server.binary, server.work, args + ['--tdlib-restart-cooldown-seconds=1'],
                                   env={'TELEGRAM_BOT_API_TEST_HOOKS': hooks})
        with restarted:
            assert restarted.api('getMe')[0]['ok']
        options = saved_options(binlog)
        log('options %s, hooks %s: xcontinue_main_sessions %s' % (args, hooks, 'xcontinue_main_sessions' in options))
        assert ('xcontinue_main_sessions' in options) == expected, (args, hooks, options)
        assert restarted.proc.returncode == 0


def scenario_hot_routing():
    """After the switch ordinary requests go to the old instance until the new one is connected, offline until the
    timeout, and then to the new one; the requests of the update delivery go to the new instance at once. A request,
    which can't finish without network, stays in the instance, which got it, so it fails, when the old instance is
    closed, only if the old instance got it."""
    hook = Hook()
    try:
        hooks = KEY_TIMEOUT_HOOK + ',successor_connect_timeout_seconds=5,retired_lifetime_seconds=1'
        with HotServer('hot_routing', hooks=hooks) as server:
            assert server.api('getMe')[0]['ok']
            server.request_restart()
            server.wait_handovers(1)
            old_thread, old_holder = call_in_thread(server.api, 'sendMessage', http_timeout=300, chat_id=123456789,
                                                    text='old')
            assert server.api('getMe')[0]['ok']
            # the statistics show the webhook of the new instance; the old instance has none
            assert server.api('setWebhook', url=hook.url)[0]['ok']
            wait_for(lambda: server.stats().get('webhook') == hook.url, 2, 'the webhook of the new instance')
            assert server.api('getWebhookInfo')[0]['result']['url'] == hook.url
            result, _ = server.api('getUpdates', timeout=0)
            assert not result['ok'] and result['error_code'] == 409, result
            assert server.api('deleteWebhook')[0]['ok']
            wait_for(lambda: 'webhook' not in server.stats(), 2, 'no webhook in the new instance')
            assert server.api('getUpdates', timeout=0)[0]['ok']
            assert server.api('getMe')[0]['ok']
            assert server.count(ROUTE) == 0 and server.count(L5) == 0, 'requests were routed to the new instance early'
            wait_for(lambda: server.count(ROUTE) >= 1, 15, 'requests routed to the new instance')
            route = server.lines(ROUTE)[0]
            log(route.split('\t')[-1])
            assert 4.9 < route_seconds(route) < 6, route
            new_thread, new_holder = call_in_thread(server.api, 'sendMessage', http_timeout=300, chat_id=123456789,
                                                    text='new')
            # the old instance isn't closed before, though its lifetime has expired
            wait_for(lambda: server.count(L5) >= 1, 15, 'the old instance closed')
            closed = server.lines(L5)[0]
            assert 'because of the lifetime limit' in closed and line_time(closed) >= line_time(route), closed
            old_thread.join(15)
            assert 'result' in old_holder, 'the request of the old instance is still active'
            result = old_holder['result'][0]
            log('the request sent before the routing was finished with', result)
            assert not result['ok'] and 'error_code' in result, result
            time.sleep(1)
            assert new_thread.is_alive() and 'result' not in new_holder, new_holder
            assert server.api('getMe')[0]['ok']
            server.wait_retired_closed(1)
            assert server.failed_restart_count() == 0
    finally:
        hook.close()


def scenario_hot_delayed_uploads():
    """Without --local, the instance, which gets a burst of multipart uploads of files of the same size above 100000
    bytes, delays all but about the first 6 of them, each by 0.2 seconds more than the previous one (Client::on_cmd).
    Such uploads, which the old instance got after the switch, keep it open after the routing of requests to the new
    instance until they are handled: each of them is answered by the old instance with the error of the request and
    doesn't fail, because the old instance was closed."""
    count = 20
    body, headers = restart_test.multipart('document', b'u' * 150000, chat_id=123456789)
    hooks = KEY_TIMEOUT_HOOK + ',successor_connect_timeout_seconds=2'
    with HotServer('hot_delayed_uploads', hooks=hooks, local=False) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        sent = [None] * count
        answers = [None] * count

        def send(index):
            # the file isn't a photo, so every instance fails the request after its delay without network
            connection = http.client.HTTPConnection('127.0.0.1', server.api_port, timeout=60)
            try:
                connection.request('POST', '/bot%s/sendPhoto' % TOKEN, body, headers)
                sent[index] = time.time()
                answers[index] = (json.loads(connection.getresponse().read()), time.time())
            finally:
                connection.close()

        threads = [threading.Thread(target=send, args=(index,)) for index in range(count)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(30)
        server.wait_retired_closed(1)
        route = server.lines(ROUTE)[0]
        closed = server.lines(L5)[0]
        delays = sorted(answer_time - sent_time for sent_time, (_, answer_time) in zip(sent, answers))
        log('%d uploads sent %.2f-%.2f seconds before the routing were answered in %.2f-%.2f seconds; the old instance '
            'was closed %.2f seconds after the routing' %
            (count, line_time(route) - max(sent), line_time(route) - min(sent), delays[0], delays[-1],
             line_time(closed) - line_time(route)))
        assert max(sent) < line_time(route) - 0.2, 'the uploads were sent after the routing'
        for result, _ in answers:
            assert not result['ok'] and result['error_code'] == 400, result
            assert 'there is no photo in the request' in result['description'].lower(), result
        last_answer_time = max(answer_time for _, answer_time in answers)
        assert last_answer_time > line_time(route) + 0.2, 'no upload was delayed beyond the routing'
        assert line_time(closed) > last_answer_time - 0.1 and 'lifetime' not in closed, closed


def scenario_hot_polling_pending():
    """Updates, which weren't confirmed before handovers, and getUpdates requests delayed by them are served by the new
    instances: every update is received exactly once and in order; the new instance uses all main sessions except the
    reserved one after the old instance is closed."""
    with HotServer('hot_polling_pending', update_count=50) as server:
        result, _ = server.api('getUpdates', limit=10)  # the updates aren't confirmed
        first = result['result'][0]['update_id']
        received = []
        stop = [False]

        def poll():
            offset = first
            while not stop[0]:
                result, _ = server.api('getUpdates', offset=offset, limit=2, timeout=1)
                assert result['ok'], result
                received.extend(u['update_id'] for u in result['result'])
                if result['result']:
                    offset = result['result'][-1]['update_id'] + 1
                time.sleep(0.2)

        thread, _ = call_in_thread(poll)
        time.sleep(0.5)
        for i in range(2):
            server.request_restart()
            server.wait_handovers(i + 1)
            server.wait_retired_closed(i + 1)
        restart_received = len(received)
        wait_for(lambda: len(received) >= 50, 60, 'all updates')
        stop[0] = True
        thread.join(10)
        log('%d of 50 updates were received before the end of the handovers' % restart_received)
        assert restart_received < 50, 'the handovers were too late'
        assert received == list(range(first, first + 50)), received
        assert server.failed_restart_count() == 0
        # the new instance starts with one main session and uses 3 of 4 after the old one is closed (td-patch 0003)
        changes = [line_time(line) for line in server.lines('Change session_count from 1 to 3')]
        closed = [line_time(line) for line in server.lines(L6)]
        assert len(changes) == len(closed) == 2 and all(c > l for c, l in zip(changes, closed)), (changes, closed)
        time.sleep(0.5)
        server.check_request_metrics()


def scenario_hot_long_poll():
    """An active long polling request is answered after the key step, when requests are paused, and the next one is
    served by the new instance. Without session continuation, the only case of the key step."""
    with HotServer('hot_long_poll', hooks='successor_key_timeout_seconds=2,' + NO_CONTINUATION_HOOK) as server:
        assert server.api('getMe')[0]['ok']
        thread, holder = call_in_thread(server.api, 'getUpdates', timeout=50)
        time.sleep(0.5)
        server.request_restart()
        thread.join(30)
        result, latency = holder['result']
        log('the long polling request was answered in %.2f seconds' % latency)
        assert result['ok'] and result['result'] == [] and 1.5 < latency < 10, (result, latency)
        server.wait_handovers(1)
        result, latency = server.api('getUpdates', timeout=1)
        assert result['ok'] and result['result'] == [] and latency > 0.5, (result, latency)
        server.check_request_metrics()


def scenario_hot_webhook():
    """Handovers while webhook updates are being delivered and the webhook handler calls API methods before answering:
    no duplicates, no losses, no failed requests; the webhook is kept."""
    update_count = 300
    hook = Hook(delay=0.3)
    try:
        with HotServer('hot_webhook', ['--tdlib-restart-drain-timeout-seconds=10'], update_count) as server:
            hook.server = server
            result, _ = server.api('setWebhook', url=hook.url, max_connections=10, secret_token='secret',
                                   allowed_updates=['message'])
            assert result['ok'], result
            info = server.api('getWebhookInfo')[0]['result']
            wait_for(lambda: sum(hook.received.values()) >= 20, 30, 'first updates')
            load = Load(server, ['getMe', 'getWebhookInfo'])
            for i in range(3):
                log('request handover %d after %d delivered updates' % (i + 1, sum(hook.received.values())))
                assert server.request_restart() == 1
                server.wait_handovers(i + 1)
                server.wait_retired_closed(i + 1)
                new_info = server.api('getWebhookInfo')[0]['result']
                for key in ['url', 'max_connections', 'allowed_updates']:
                    assert new_info.get(key) == info.get(key), (key, info, new_info)
                time.sleep(1.5)
            wait_for(lambda: len(hook.received) >= update_count, 120, 'all updates')
            time.sleep(2)
            load.finish()
            assert not hook.api_errors, hook.api_errors[:5]
            assert hook.secret_tokens == {'secret'}, hook.secret_tokens
            assert server.failed_restart_count() == 0
            log('cuts took %s seconds' % ', '.join('%.3f' % t for t in server.cut_times()))
            assert max(server.cut_times()) < 1.0, server.cut_times()
            duplicates = {k: v for k, v in hook.received.items() if v != 1}
            log('delivered %d unique updates, duplicates: %s' % (len(hook.received), duplicates))
            assert not duplicates, duplicates
            ids = sorted(hook.received)
            assert ids == list(range(ids[0], ids[0] + update_count)), 'lost updates'
            assert server.api('getWebhookInfo')[0]['result']['pending_update_count'] == 0
            time.sleep(0.5)
            values = server.check_request_metrics()
            assert metric_sum(values, 'tgbotapi_bot_webhook_deliveries_total', result='ok') == update_count
            assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 3
            assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 0
    finally:
        hook.close()


def scenario_hot_cut_failures():
    """A failed copy, a failed switch of the database and an expired cut deadline cancel the handover: the old
    instance works on as before, its database keeps no option of the handover, and after the obstacle is removed the
    next handover succeeds."""
    for name, reason in [('copy', 'failed to copy the database'), ('switch', 'failed to switch the database')]:
        server = HotServer('hot_cut_failures_' + name, update_count=20)
        with server:
            result, _ = server.api('getUpdates', limit=5)  # the updates aren't confirmed
            first = result['result'][0]['update_id']
            obstacle = os.path.join(server.bot_dir(), '1' if name == 'copy' else 'db')
            if name == 'copy':
                with open(obstacle, 'w') as f:
                    f.write('a file instead of the slot')
            else:
                os.makedirs(obstacle)
            server.request_restart()
            wait_for(lambda: server.failed_restart_count() >= 1, 30, 'cancelled handover')
            assert server.count('Cancel graceful restart of TDLib instance: ' + reason) == 1, server.lines('Cancel')
            assert server.restart_count() == 0 and server.count(L4) == 0
            values = server.metrics()
            # the key step is skipped: the next instance continues the main session #0, which the cut released
            assert failed_reasons(values) == {'cut': 1} and key_steps(values) == {'skipped': 1}, values
            assert server.count(L8_FIRST_SESSION) == 1, server.lines(L8)
            assert server_failed_reasons(values) == {'cut': 1}, server_failed_reasons(values)
            check_no_retired(values)
            assert server.api('getMe')[0]['ok']
            received = get_updates_once(server, first, 10)
            server.check_request_metrics()
        # the old instance saves its update state and drops unused keys again
        options = saved_options(os.path.join(server.bot_dir(), 'td.binlog'))
        hot_options = {'xinvoke_without_updates', 'xkeep_temp_auth_keys', 'xprepare_successor_key', 'xfirst_main_session'}
        assert not options & hot_options, options & hot_options
        if name == 'copy':
            os.remove(obstacle)
        else:
            os.rmdir(obstacle)
        line_count = len(server.log_lines())
        restarted = testlib.Server(server.binary, server.work, server.args, env=server.env)
        with restarted:
            assert restarted.api('getMe')[0]['ok']
            assert int(restarted.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1
            wait_for(lambda: sum(L6 in line for line in server.log_lines()[line_count:]) >= 1, 60, 'the handover')
            assert server.pointer() == '1'
            received += get_updates_once(restarted, first + len(received), 20 - len(received))
            assert received == list(range(first, first + 20)), received
        errors = [line for line in server.log_lines()[line_count:] if line.startswith(('[ 0]', '[ 1]'))]
        assert not errors and restarted.proc.returncode == 0, errors[:5]

    with HotServer('hot_cut_failures_deadline', hooks=KEY_TIMEOUT_HOOK + ',cut_timeout_seconds=0.05') as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        wait_for(lambda: server.failed_restart_count() >= 1, 30, 'cancelled handover')
        assert server.count('Cancel graceful restart of TDLib instance: the cut wasn\'t finished in time') == 1
        assert server.restart_count() == 0 and server.pointer() is None
        assert failed_reasons(server.metrics()) == {'cut': 1}
        assert server.api('getMe')[0]['ok']


def move_other_slot(server, is_slot_1):
    """Moves the database of the slot, which isn't in the pointer, away, so that a server, which opened it, couldn't
    authorize the bot without network access."""
    other = os.path.join(server.bot_dir(), 'td.binlog' if is_slot_1 else os.path.join('1', 'td.binlog'))
    if os.path.exists(other):
        os.rename(other, other + '.moved')


def scenario_hot_kill():
    """The server is killed in each phase of a handover: after a restart the bot works from the slot of the pointer,
    no pending update is lost, and the next handover works."""
    for phase in ['key_step', 'commit', 'drain', 'closed']:
        hooks = 'successor_key_timeout_seconds=%s,successor_connect_timeout_seconds=1,retired_lifetime_seconds=30' % (
            5 if phase == 'key_step' else 0.5)
        if phase == 'key_step':
            hooks += ',' + NO_CONTINUATION_HOOK  # the key step runs only without session continuation
        server = HotServer('hot_kill_' + phase, update_count=10, hooks=hooks)
        with server:
            result, _ = server.api('getUpdates', limit=3)
            first = result['result'][0]['update_id']
            assert server.api('getUpdates', offset=first + 3, limit=1, timeout=0)[0]['ok']  # confirms 3 updates
            time.sleep(2)  # the confirmation is written to the update queue binlog
            if phase == 'drain':
                start_hanging_request(server)
            server.request_restart()
            if phase == 'key_step':
                server.wait_preparing()
            elif phase == 'commit':
                wait_for(lambda: server.count(L3) >= 1, 30, 'the commit')
            elif phase == 'drain':
                server.wait_handovers(1)
            else:
                server.wait_retired_closed(1)
            server.proc.send_signal(signal.SIGKILL)
            server.proc.wait()
            server.killed = True
        expected_pointer = None if phase == 'key_step' else '1'
        assert server.pointer() == expected_pointer, (phase, server.pointer())
        move_other_slot(server, expected_pointer == '1')
        line_count = len(server.log_lines())
        restarted = testlib.Server(server.binary, server.work, server.args, env=server.env)
        with restarted:
            assert restarted.api('getMe')[0]['ok'], phase
            received = get_updates_once(restarted, first + 3, 7)
            assert received == list(range(first + 3, first + 10)), (phase, received)
            assert int(restarted.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1
            wait_for(lambda: sum(L6 in line for line in server.log_lines()[line_count:]) >= 1, 60,
                     'handover after the restart')
            assert restarted.api('getMe')[0]['ok']
        new_lines = server.log_lines()[line_count:]
        errors = [line for line in new_lines if line.startswith(('[ 0]', '[ 1]')) or 'Logging out' in line]
        assert not errors, errors[:5]
        assert restarted.proc.returncode == 0
        assert server.pointer() == ('0' if expected_pointer == '1' else '1'), (phase, server.pointer())
        log('phase %s: the bot was restored from the slot %s' % (phase, expected_pointer or '0'))


def scenario_hot_without_flag_after_handover():
    """After a handover to the slot 1 the server works without --tdlib-restart-hot-handover from the slot 1, and its
    cold restarts keep the slot."""
    with HotServer('hot_without_flag', update_count=5) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        server.wait_retired_closed(1)
    assert server.pointer() == '1'
    # the new instance reset the option of the retirement copied from the old one and used all main sessions
    options = saved_options(os.path.join(server.bot_dir(), '1', 'td.binlog'))
    reset_options = {'xinvoke_without_updates', 'xsingle_main_session'}
    assert not options & reset_options, options & reset_options
    move_other_slot(server, True)
    line_count = len(server.log_lines())
    cold = testlib.Server(server.binary, server.work, ['--tdlib-restart-cooldown-seconds=1'])
    with cold:
        assert cold.api('getMe')[0]['ok']
        result, _ = cold.api('getUpdates')
        assert result['ok'] and len(result['result']) == 5, result
        assert int(cold.stats('?restart=%d' % BOT_ID)['tdlib_restart_requested']) == 1
        wait_for(lambda: any(COLD in line for line in server.log_lines()[line_count:]), 30, 'cold restart')
        assert cold.api('getMe')[0]['ok']
    new_lines = server.log_lines()[line_count:]
    assert not [line for line in new_lines if line.startswith(('[ 0]', '[ 1]')) or L3 in line], new_lines[-5:]
    assert server.pointer() == '1' and cold.proc.returncode == 0


def scenario_hot_bad_pointer():
    """A pointer file with a wrong content isn't taken for the slot 0, which can contain an old database: requests fail
    with a retry, and the bot works after the file is fixed."""
    error = 'Failed to read the database slot of bot %d: wrong content' % BOT_ID
    with HotServer('hot_bad_pointer', expected_errors=[error]) as server:
        pointer = os.path.join(server.bot_dir(), 'db')
        with open(pointer, 'w') as f:
            f.write('2')
        result, _ = server.api('getMe')
        assert not result['ok'] and result['error_code'] == 429, result
        # the log is written asynchronously, so the line can appear after the answer
        wait_for(lambda: server.count(error) >= 1, 5, 'the error line')
        assert server.count(error) == 1, server.lines('database slot')
        with open(pointer, 'w') as f:
            f.write('0')
        assert server.api('getMe')[0]['ok']


def scenario_hot_restart_all():
    """All bots are handed over on request; the next bot starts while the old instance of the previous one is still
    finishing its active request."""
    hooks = HOOKS + ',retired_lifetime_seconds=8'
    with HotServer('hot_restart_all', hooks=hooks, second_bot=True) as server:
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']
        threads = [call_in_thread(server.api, 'sendMessage', token=token, http_timeout=300, chat_id=123456789,
                                  text='test')[0] for token in [TOKEN, TOKEN2]]
        time.sleep(1)
        assert server.request_restart('all') == 2
        server.wait_handovers(2)
        starts = server.lines(L0)
        assert len(starts) == 2 and server.count(L5) == 0, (starts, server.lines(L5))
        server.wait_retired_closed(2, 30)
        for thread in threads:
            thread.join(30)
        time.sleep(3)
        assert server.restart_count() == 2
        values = server.metrics()
        for bot_id in [BOT_ID, BOT2_ID]:
            assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total', bot=bot_id) == 1
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']


def scenario_hot_successor_failure():
    """A new instance, which fails to start, is created once more and restores the webhook by itself; if it fails again,
    the bot is removed after the old instance is closed and works again on the next request."""
    hook = Hook()
    try:
        with HotServer('hot_successor_failure', hooks=HOOKS + ',fail_successor_init=1') as server:
            assert server.api('setWebhook', url=hook.url)[0]['ok']
            server.request_restart()
            server.wait_handovers(1)
            wait_for(lambda: server.count(RECREATED) >= 1, 30, 'recreated instance')
            wait_for(lambda: server.stats().get('webhook') == hook.url, 30, 'restored webhook')
            assert server.api('getWebhookInfo')[0]['result']['url'] == hook.url
            server.wait_retired_closed(1)
            assert server.count(RECREATED) == 1
            # the handover is counted when the instance created once more is authorized
            values = server.metrics()
            assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 1
            assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 0 and failed_reasons(values) == {}
            assert server.count(SUCCESSOR_FAILED) == 0
    finally:
        hook.close()

    hooks = KEY_TIMEOUT_HOOK + ',successor_connect_timeout_seconds=3,fail_successor_init=2'
    with HotServer('hot_successor_failure_twice', hooks=hooks) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        # the handover isn't counted as a restart, because the new instance is never authorized
        wait_for(lambda: server.count(L4) >= 1, 30, 'the switch')
        wait_for(lambda: server.count('Close the new TDLib instance because of a test hook') >= 2, 30, 'failures')
        wait_for(lambda: failed_reasons(server.metrics()) == {'successor_failed': 1}, 10, 'the counted failure')
        # the old instance answers requests until the timeout
        assert server.api('getMe')[0]['ok'] and server.count(ROUTE) == 0
        values = server.metrics()
        assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 0
        assert metric_sum(values, 'tgbotapi_tdlib_restarts_total') == 0
        assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 1
        assert server_failed_reasons(values) == {'successor_failed': 1}, server_failed_reasons(values)
        assert metric_sum(values, 'tgbotapi_tdlib_retired_instances') == 1 and retired_age(values) < 3, values
        assert server.count(SUCCESSOR_FAILED) == 1, server.lines('Failed to restart')
        time.sleep(1)
        assert server.count(RECREATED) == 1
        wait_for(lambda: server.count(L5) >= 1, 30, 'the old instance closed after the timeout')
        assert route_seconds(server.lines(ROUTE)[0]) > 2.9, server.lines(ROUTE)
        wait_for(lambda: server.api('getMe')[0]['ok'], 30, 'getMe after the failures')
        # the bot was removed with its metrics and works with a new entry; the server keeps the failure
        values = server.metrics()
        check_no_retired(values)
        assert metric_sum(values, 'tgbotapi_tdlib_restarts_total') == 0 and server.restart_count() == 0
        assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 1 and failed_reasons(values) == {}
        assert server_failed_reasons(values) == {'successor_failed': 1}, server_failed_reasons(values)


def scenario_hot_close_during_drain():
    """The method close after the switch, while requests still go to the old instance, goes to the new instance, which
    is closed, and then the old one is closed at once, though it is still finishing an active request: the request
    fails, and the bot works again on the next request."""
    hooks = KEY_TIMEOUT_HOOK + ',successor_connect_timeout_seconds=30,retired_lifetime_seconds=60'
    with HotServer('hot_close_during_drain', hooks=hooks) as server:
        assert server.api('getMe')[0]['ok']
        thread, holder = call_in_thread(server.api, 'sendMessage', http_timeout=300, chat_id=123456789, text='test')
        time.sleep(1)
        server.request_restart()
        server.wait_handovers(1)
        result, _ = server.api('close')
        assert result['ok'], result
        close_time = time.time()
        thread.join(15)
        assert 'result' in holder, 'the old instance is still open'
        result = holder['result'][0]
        log('the active request of the old instance was finished %.2f seconds after the close with' %
            (time.time() - close_time), result)
        assert not result['ok'] and 'error_code' in result, result
        assert server.count(CLOSED_OLD) == 1, server.lines(CLOSED_OLD)
        wait_for(lambda: server.api('getMe')[0]['ok'], 30, 'getMe after the close')
        assert time.time() - close_time < 15, 'the old instance was closed by its lifetime limit'
        assert server.count(L5) == 0 and server.count(L6) == 0, (server.lines(L5), server.lines(L6))
        assert server.count(ROUTE) == 0, server.lines(ROUTE)


def scenario_hot_metrics_stats_shutdown():
    """While the old instance finishes its active request, the metrics and the statistics list the bot once; the server
    is stopped in time with two instances of the bot."""
    hooks = HOOKS + ',retired_lifetime_seconds=60'
    with HotServer('hot_metrics_stats_shutdown', hooks=hooks) as server:
        assert server.api('getMe')[0]['ok']
        start_hanging_request(server)
        server.request_restart()
        server.wait_handovers(1)
        values = server.metrics()  # checked by testlib.check_metrics_page
        assert metric_sum(values, 'tgbotapi_bots', state='authorized') == 1
        assert metric_sum(values, 'tgbotapi_bot_tdlib_restart_in_progress') == 0
        assert metric_sum(values, 'tgbotapi_bot_instance_uptime_seconds') < 5
        assert metric_sum(values, 'tgbotapi_tdlib_retired_instances') == 1 and 0 <= retired_age(values) < 5, values
        _, _, text = server.stat_request('')
        assert text.count('\nid\t') == 1, text
        bot_uptime = float(text.split('\nid\t', 1)[1].split('\nuptime\t', 1)[1].split('\n', 1)[0])
        assert bot_uptime < 5, text
        assert server.count(L5) == 0
        start_time = time.time()
        assert server.stop() == 0
        log('the server was stopped in %.2f seconds' % (time.time() - start_time))
        assert time.time() - start_time < 15


def scenario_hot_malloc_trim():
    """Free memory is returned to the OS after the old instance is closed, not at the switch."""
    # the lifetime is longer than the delay of malloc_trim, so a call scheduled at the switch would be seen
    hooks = HOOKS + ',retired_lifetime_seconds=12'
    with HotServer('hot_malloc_trim', ['--malloc-trim'], hooks=hooks) as server:
        assert server.api('getMe')[0]['ok']
        start_hanging_request(server)
        server.request_restart()
        server.wait_handovers(1)
        wait_for(lambda: server.count('Released free memory') >= 1, 40, 'malloc_trim')
        time.sleep(1)
        assert server.count('Released free memory') == 1
        released = line_time(server.lines('Released free memory')[0])
        closed = line_time(server.lines(L5)[0])
        assert released > closed + 9, (released, closed)


def scenario_hot_one_session():
    """A bot, for which the Telegram server allows 1 main session (session_count 1 or no session_count), is handed over
    too, at once without the key step: TDLib uses temporary keys only if session_count > 1, so both instances use the
    permanent key of the bot. Every update is received exactly once and in order over 2 handovers, no instance changes
    its number of main sessions, and the database keeps no option of the handover."""
    for session_count in (None, 1):
        expected = ': session_count is %d' % (session_count or 0)
        # the production timeout of the key step, so that a key step would take 10 seconds and log L2
        hooks = 'successor_connect_timeout_seconds=1'
        server = HotServer('hot_one_session_%s' % session_count, update_count=20, hooks=hooks,
                           session_count=session_count)
        with server:
            result, _ = server.api('getUpdates', limit=5)  # the updates aren't confirmed
            first = result['result'][0]['update_id']
            received = []
            for i in range(2):
                server.request_restart()
                server.wait_handovers(i + 1)
                server.wait_retired_closed(i + 1)
                received += get_updates_once(server, first + len(received), 10 * (i + 1) - len(received))
            assert received == list(range(first, first + 20)), received
            skips = server.lines(L8)
            assert len(skips) == 2 and all(line.endswith(expected) for line in skips), skips
            assert server.count(L1) == 0 and server.count(L2) == 0, (server.lines(L1), server.lines(L2))
            for start, skip in zip(server.lines(L0), skips):
                assert line_time(skip) - line_time(start) < 1, (start, skip)
            assert server.count(L3) == 2 and server.count(ROUTE) == 2, server.lines(L3)
            assert server.count('Change session_count') == 0, server.lines('Change session_count')
            assert server.pointer() == '0' and server.failed_restart_count() == 0
            values = server.metrics()
            assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 2
            assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 0
            assert key_steps(values) == {'skipped': 2}, key_steps(values)
            log('the key step was skipped in %s seconds' % ', '.join(
                '%.3f' % (line_time(skip) - line_time(start)) for start, skip in zip(server.lines(L0), skips)))
        options = saved_options(os.path.join(server.bot_dir(), 'td.binlog'))
        hot_options = {'xinvoke_without_updates', 'xsingle_main_session', 'xkeep_temp_auth_keys',
                       'xprepare_successor_key'}
        assert not options & hot_options, options & hot_options


def scenario_hot_unknown_session_count():
    """If session_count isn't received in the 5 seconds of the first step of a restart (test hook lose_session_count),
    the bot is handed over without the key step."""
    hooks = HOOKS + ',lose_session_count=1'
    with HotServer('hot_unknown_session_count', update_count=5, hooks=hooks) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_preparing()
        server.wait_handovers(1)
        server.wait_retired_closed(1)
        skips = server.lines(L8)
        assert len(skips) == 1 and skips[0].endswith(': session_count is unknown'), skips
        assert server.count(L1) == 0 and server.count(L2) == 0, (server.lines(L1), server.lines(L2))
        waited = line_time(skips[0]) - line_time(server.lines(L0)[0])
        log('session_count was unknown after %.2f seconds' % waited)
        assert 4.9 < waited < 6, waited
        assert server.pointer() == '1' and server.failed_restart_count() == 0
        assert key_steps(server.metrics()) == {'skipped': 1}
        result, _ = server.api('getUpdates')
        assert result['ok'] and len(result['result']) == 5, result


def scenario_hot_option_failure():
    """If an option of hot handovers wasn't set at the start of the instance (test hook fail_hot_option), the restart
    is cancelled instead of a usual one: the bot keeps working, and an automatic restart isn't retried at once."""
    reason = 'options of hot handovers weren\'t set at the start of the TDLib instance'
    args = ['--tdlib-restart-interval-seconds=2', '--tdlib-restart-cooldown-seconds=0']
    with HotServer('hot_option_failure', args, update_count=3, hooks=HOOKS + ',fail_hot_option=1') as server:
        assert server.api('getMe')[0]['ok']
        wait_for(lambda: server.count(OPTION_ERROR) >= 1, 10, 'the failed option')
        assert 'Option name is too long' in server.lines(OPTION_ERROR)[0], server.lines(OPTION_ERROR)
        wait_for(lambda: server.failed_restart_count() >= 1, 30, 'cancelled restart')
        assert server.count('Cancel graceful restart of TDLib instance: ' + reason) == 1, server.lines('Cancel')
        failure = 'Failed to restart TDLib instance of bot %d: %s (reason hot_options)' % (BOT_ID, reason)
        assert server.count(failure) == 1, server.lines('Failed to restart')
        assert 'because of uptime' in server.lines(L0)[0], server.lines(L0)
        # the restart was cancelled in its first step: requests weren't paused, and the bot works as before
        assert server.count('Start graceful restart of TDLib instance after') == 0
        assert server.count(L8) == 0 and server.count(L3) == 0 and server.pointer() is None
        result, _ = server.api('getUpdates')
        assert result['ok'] and len(result['result']) == 3, result
        # the next automatic restart waits for 5 minutes
        time.sleep(8)
        assert server.count(L0) == 1 and server.failed_restart_count() == 1, server.lines(L0)
        # a requested restart isn't delayed and is cancelled again
        server.request_restart()
        wait_for(lambda: server.failed_restart_count() >= 2, 30, 'the second cancelled restart')
        assert server.restart_count() == 0 and server.count(COLD) == 0
        assert server.api('getMe')[0]['ok']
        values = server.check_request_metrics()
        assert metric_sum(values, 'tgbotapi_tdlib_failed_restarts_total') == 2
        assert failed_reasons(values) == {'hot_options': 2} and key_steps(values) == {}, values
        assert server_failed_reasons(values) == {'hot_options': 2}, server_failed_reasons(values)


def scenario_hot_cold_without_flag():
    """Without --tdlib-restart-hot-handover every restart is a usual one, whatever session_count is."""
    for session_count in (None, 1, 4):
        with HotServer('hot_cold_without_flag_%s' % session_count, update_count=3, session_count=session_count,
                       hot=False) as server:
            assert server.api('getMe')[0]['ok']
            server.request_restart()
            wait_for(lambda: server.restart_count() >= 1, 30, 'restart')
            assert server.count(COLD) == 1, server.lines(COLD)
            for text in (L1, L2, L3, L7, L8, OPTION_ERROR):
                assert server.count(text) == 0, server.lines(text)
            assert server.pointer() is None
            result, _ = server.api('getUpdates')
            assert result['ok'] and len(result['result']) == 3, result


def bot_events(server, text):
    """Returns (time, bot identifier) of the log lines with text."""
    return [(line_time(line), int(re.search(r' bot (\d+)', line).group(1))) for line in server.lines(text)]


def old_instance_lives(server):
    """Returns (bot identifier, switch time, close time) of every old instance; an old instance, which isn't closed
    yet, has the close time infinity."""
    closes = bot_events(server, L5)
    result = []
    for switch_time, bot_id in bot_events(server, L4):
        close_times = [t for t, bot in closes if bot == bot_id and t > switch_time]
        result.append((bot_id, switch_time, min(close_times, default=float('inf'))))
    return result


def scenario_hot_policy():
    """The restart policies hand bots over. Memory of an old instance is released only when it is closed, so the memory
    limit of the server doesn't restart bots while an old instance is alive, but the memory limit of a bot does
    (RESTARTS.md, "Hot handover", step 5 of the phases). Here every old instance lives for 6 seconds, until requests
    are routed to the new one, which is longer than the period of 5 seconds of the memory checks."""
    hooks = 'successor_connect_timeout_seconds=6'
    common = ['--tdlib-restart-min-uptime-seconds=0', '--tdlib-restart-cooldown-seconds=0']
    with HotServer('hot_policy_memory_limit', ['--tdlib-restart-memory-limit-mib=1'] + common, hooks=hooks,
                   session_count=None, second_bot=True) as server:
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']
        server.wait_handovers(3, 90)
        starts = server.lines(L0)
        assert all('because of memory limit' in line for line in starts), starts
        lives = old_instance_lives(server)
        log('old instances (bot, switch, close):', [(bot, '%.3f' % (s % 1000), 'alive' if c == float('inf') else
                                                     '%.3f' % (c % 1000)) for bot, s, c in lives])
        # every restart starts after the old instance of the previous one was closed
        for (_, switch_time, close_time), start in zip(lives, starts[1:]):
            assert switch_time + 5.9 < close_time < line_time(start), (switch_time, close_time, start)
        assert server.failed_restart_count() == 0

    def load(server, token, methods):
        while not stop:
            for method in methods:
                result, _ = server.api(method, token=token)
                if not result.get('ok'):
                    errors.append((token == TOKEN2, method, result))

    with HotServer('hot_policy_bot_memory_limit', ['--memory-sampling-interval-kib=4',
                                                   '--tdlib-restart-bot-memory-limit-mib=1'] + common,
                   hooks=hooks, session_count=None, second_bot=True) as server:
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']
        # 100 messages of each bot to itself, which can't be sent offline, keep about 1 MB in its TDLib instance, so
        # that both bots exceed the limit; an idle offline bot uses less than 1 MiB, unless it is the first one, whose
        # TDLib instance created the SSL context of the process (scenario hot_first_use_memory)
        for token, bot_id in testlib.BOTS:
            for i in range(100):
                call_in_thread(server.api, 'sendMessage', token=token, http_timeout=300, chat_id=bot_id,
                               text='%d %s' % (i, 'x' * 4000))
        stop = False
        errors = []
        threads = [threading.Thread(target=load, args=(server, token, ['getMe', 'getWebhookInfo']), daemon=True)
                   for token in (TOKEN, TOKEN2, TOKEN, TOKEN2)]
        for thread in threads:
            thread.start()

        def overlaps():
            # restarts, which were started while an old instance of another bot was alive
            return [(start_time, bot_id) for start_time, bot_id in bot_events(server, L0)
                    if any(bot != bot_id and switch_time < start_time < close_time
                           for bot, switch_time, close_time in old_instance_lives(server))]
        wait_for(lambda: overlaps(), 90, 'a restart of a bot while an old instance of another bot is alive')
        stop = True
        for thread in threads:
            thread.join(30)
        log('restarts while an old instance of another bot was alive (time, bot):',
            [('%.3f' % (t % 1000), bot) for t, bot in overlaps()])
        assert not errors, errors[:5]
        starts = server.lines(L0)
        assert all('because of bot memory limit' in line for line in starts), starts
        assert server.failed_restart_count() == 0


def scenario_hot_handover_metrics():
    """The metrics of hot handovers: the number of old instances and the age of the old instance of a bot while it is
    alive, and the results of the key step disabled by the test hook successor_key_timeout_seconds=0 and prepared,
    which offline only the test hook successor_key_ready emulates."""
    hooks = ('successor_key_timeout_seconds=0,successor_connect_timeout_seconds=1,retired_lifetime_seconds=4,' +
             NO_CONTINUATION_HOOK)
    with HotServer('hot_handover_metrics', hooks=hooks, second_bot=True) as server:
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']
        check_no_retired(server.metrics())
        start_hanging_request(server)  # keeps the old instance until its lifetime limit
        server.request_restart()
        server.wait_handovers(1)
        values = server.metrics()
        assert metric_sum(values, 'tgbotapi_tdlib_retired_instances') == 1, values
        first_age = retired_age(values)
        assert 0 <= first_age < 2 and retired_age(values, BOT2_ID) is None, values
        assert metric_sum(server.metrics('?bot=%d' % BOT_ID), 'tgbotapi_bot_retired_instance_age_seconds') > 0
        time.sleep(1)
        second_age = retired_age(server.metrics())
        log('the age of the old instance grew from %.3f to %.3f seconds' % (first_age, second_age))
        assert first_age + 0.9 < second_age < 4.5, (first_age, second_age)
        values = server.metrics()
        check_no_missing_messages(values)  # in the overlap
        server.wait_retired_closed(1)
        values = server.metrics()
        check_no_retired(values)
        # all transitions of the phase of the detector of missing messages were passed; offline no message is received
        check_no_missing_messages(values)
        assert key_steps(values) == {'disabled': 1} and key_steps(values, BOT2_ID) == {}, values
        assert failed_reasons(values) == {} and metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 1
        assert server.count(L2) == 1 and server.lines(L2)[0].endswith(': disabled'), server.lines(L2)

    with HotServer('hot_handover_metrics_prepared',
                   hooks=HOOKS + ',successor_key_ready=1,' + NO_CONTINUATION_HOOK) as server:
        assert server.api('getMe')[0]['ok']
        server.request_restart()
        server.wait_handovers(1)
        assert server.count(L1) == 1 and server.count(L2) == 0, (server.lines(L1), server.lines(L2))
        assert key_steps(server.metrics()) == {'prepared': 1}


def scenario_hot_first_use_memory():
    """The first use of td::StackAllocator in a thread allocates 1 MiB for the lifetime of the thread. The server does it
    in every scheduler thread at its start, outside of bots (ClientManager::warm_up_threads), so in the audit mode the
    part client of a bot doesn't grow by 1 MiB at its first hot handover, whose database copy runs in the thread of
    webhook certificates, and the first bot started doesn't carry megabytes more in the part tdlib than an identical
    second one, because of the threads of TDLib it used first. The parts are compared before the TDLib instance of the
    first bot creates the SSL context of the process, which adds about 0.8 MiB to the bot 5 seconds after its start
    offline (METRICS.md, "Memory accounting"); the uptime of the instance from the same page tells whether the memory was
    read in time, and a server, which was too slow for that, is started again."""
    hooks = HOOKS + ',retired_lifetime_seconds=30'
    late = []
    for attempt in range(3):
        with HotServer('hot_first_use_memory_%d' % attempt, ['--memory-sampling-interval-kib=4'], hooks=hooks,
                       second_bot=True, env={'TELEGRAM_BOT_API_MEMORY_AUDIT': '1'}) as server:
            def exact(values, bot_id, part):
                return metric_sum(values, 'tgbotapi_bot_memory_exact_bytes', bot=bot_id, part=part)

            assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']
            time.sleep(1)
            values = server.metrics()
            uptime = metric_sum(values, 'tgbotapi_bot_instance_uptime_seconds', bot=BOT_ID)
            if uptime >= 4.5:
                log('the memory was read %.2f seconds after the start of the first bot, too late' % uptime)
                late.append(uptime)
                continue
            tdlib = (exact(values, BOT_ID, 'tdlib'), exact(values, BOT2_ID, 'tdlib'))
            client_before = exact(values, BOT_ID, 'client')
            start_hanging_request(server)  # keeps the old instance, so its memory is still counted after the switch
            server.request_restart()
            server.wait_handovers(1)
            client_after = exact(server.metrics(), BOT_ID, 'client')
            log('exact memory %.2f seconds after the start of the first bot: part tdlib of the first bot %.0f KiB, of '
                'the second bot %.0f KiB; part client of the first bot %.0f KiB before and %.0f KiB after the first '
                'handover' % (uptime, tdlib[0] / 1024, tdlib[1] / 1024, client_before / 1024, client_after / 1024))
            # without the warm-up: 2897-2908 and 456-459 KiB, client 8 and 1043-1044 KiB (VERIFICATION.md,
            # "Hot handovers")
            assert tdlib[0] - tdlib[1] < 1 << 20, tdlib
            assert client_after - client_before < 256 << 10, (client_before, client_after)
            return
    raise AssertionError('the memory was read too late, at the uptime of the first bot %s seconds' % late)


def scenario_hot_test_dc():
    """A bot of the test DC is handed over with its database td_test.binlog."""
    # @GroupAnonymousBot of the test DC, which is known to TDLib without network access
    bot_id = 552888
    token = '%d:AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw' % bot_id
    server = HotServer('hot_test_dc')
    test_dir = server.bot_dir(token + ':T')
    os.makedirs(test_dir)
    subprocess.run([os.path.join(restart_test.BUILD_DIR, 'restart-test-fake-auth'),
                    os.path.join(test_dir, 'td_test.binlog'), str(bot_id), '4'], check=True, capture_output=True)
    with server:
        assert server.api('test/getMe', token=token)[0]['ok']
        assert server.request_restart(bot_id) == 1
        server.wait_handovers(1)
        server.wait_retired_closed(1)
        assert server.api('test/getMe', token=token)[0]['ok']
        assert server.count('Hand over bot %d_test to a new TDLib instance' % bot_id) == 1, server.lines(L3)
        assert server.pointer(token + ':T') == '1'
        assert os.path.isfile(os.path.join(test_dir, '1', 'td_test.binlog'))


SCENARIOS = ['hot_key_timeout', 'hot_key_cancel', 'hot_inflight', 'hot_routing', 'hot_delayed_uploads',
             'hot_polling_pending', 'hot_long_poll', 'hot_webhook', 'hot_cut_failures', 'hot_kill',
             'hot_without_flag_after_handover', 'hot_bad_pointer', 'hot_restart_all', 'hot_successor_failure',
             'hot_close_during_drain', 'hot_metrics_stats_shutdown', 'hot_malloc_trim', 'hot_one_session',
             'hot_unknown_session_count', 'hot_option_failure', 'hot_cold_without_flag', 'hot_policy',
             'hot_handover_metrics', 'hot_first_use_memory', 'hot_test_dc', 'hot_retired_close',
             'hot_continuation_option']


def main():
    if len(sys.argv) < 2 or any(name not in SCENARIOS for name in sys.argv[2:]):
        print(__doc__ + '\nScenarios: ' + ' '.join(SCENARIOS))
        sys.exit(2)
    restart_test.BUILD_DIR = os.path.abspath(sys.argv[1])
    restart_test.WORK_ROOT = tempfile.mkdtemp(prefix='telegram-bot-api-hot-handover-test-')
    failed = []
    try:
        for name in sys.argv[2:] or SCENARIOS:
            log('run scenario', name)
            try:
                globals()['scenario_' + name]()
                log('scenario', name, 'PASSED')
            except Exception as e:
                traceback.print_exc()
                log('scenario', name, 'FAILED:', repr(e))
                failed.append(name)
    finally:
        shutil.rmtree(restart_test.WORK_ROOT, ignore_errors=True)
    print('\nALL SCENARIOS PASSED' if not failed else '\nFAILED SCENARIOS: ' + ' '.join(failed))
    sys.exit(0 if not failed else 1)


if __name__ == '__main__':
    main()

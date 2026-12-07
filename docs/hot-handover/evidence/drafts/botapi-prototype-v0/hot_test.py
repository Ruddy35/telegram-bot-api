#!/usr/bin/env python3
"""Offline scenarios of the hot handover prototype (Bot API side only; the TDLib request is a placeholder).

Usage: python3 hot_test.py <dir with telegram-bot-api, restart-test-fake-auth, restart-test-fake-updates> [scenario]...
Reuses the harness of test/restart/restart_test.py of the repository (read only).
"""
import os
import shutil
import sys
import tempfile
import threading
import time
import traceback

sys.dont_write_bytecode = True
REPO_TEST = '/home/user/telegram-bot-api/test'
sys.path.insert(0, os.path.join(REPO_TEST, 'restart'))
sys.path.insert(0, REPO_TEST)
import restart_test as rt  # noqa: E402
import testlib  # noqa: E402
from restart_test import Hook, Load, TestServer, call_in_thread, log, start_hanging_request  # noqa: E402
from testlib import BOT2_ID, BOT_ID, TOKEN, TOKEN2, metric_sum, wait_for  # noqa: E402

HOT = '--tdlib-restart-hot-handover'


def db_pointer(server, token=TOKEN):
    path = os.path.join(server.work, token, 'db')
    return open(path).read() if os.path.exists(path) else None


def handover_lines(server):
    return [line for line in server.log_lines() if 'Handed over bot' in line]


def scenario_hot_inflight():
    """A request, which can't finish, doesn't prevent a hot handover: requests aren't delayed, the restart succeeds,
    the old instance answers its request when it is closed after the drain timeout; the database alternates."""
    with TestServer('hot_inflight', [HOT, '--tdlib-restart-drain-timeout-seconds=4',
                                     '--tdlib-restart-cooldown-seconds=1'], 20) as server:
        assert server.api('getMe')[0]['ok']
        thread, holder = call_in_thread(server.api, 'sendMessage', http_timeout=300, chat_id=123456789, text='test')
        time.sleep(1)
        load = Load(server, ['getMe'], threads=4)
        start = time.time()
        assert server.request_restart() == 1
        wait_for(lambda: server.restart_count() >= 1, 10, 'handover')
        handover_time = time.time() - start
        log('handover finished in %.2f seconds (including the 1-second tick)' % handover_time)
        assert server.failed_restart_count() == 0
        assert db_pointer(server) == '1', db_pointer(server)
        assert os.path.exists(os.path.join(server.work, TOKEN, '1', 'td.binlog'))
        # the old instance keeps the request until the drain timeout, then it is closed
        thread.join(15)
        assert not thread.is_alive(), 'the request of the old instance hangs'
        result, latency = holder['result']
        log('in-flight request of the old instance: %s after %.2f seconds' % (result, latency))
        assert any('Close TDLib instance after handover with 1 active' in line for line in server.log_lines())
        result, _ = server.api('getUpdates', limit=100)
        assert result['ok'] and len(result['result']) == 20, result
        time.sleep(1.5)
        # the second handover returns the database to the main directory
        assert server.request_restart() == 1
        wait_for(lambda: server.restart_count() >= 2, 10, 'second handover')
        assert db_pointer(server) == '0', db_pointer(server)
        time.sleep(1)
        load.finish()
        log('max latency of requests during handovers: %.3f' % max(load.latencies))
        assert max(load.latencies) < 1.0, max(load.latencies)
        values = server.check_request_metrics()
        assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total') == 2


def scenario_hot_pointer():
    """After a handover the server starts the bot from the copy, even if the old database is removed."""
    work = os.path.join(rt.WORK_ROOT, 'hot_pointer')
    with TestServer('hot_pointer', [HOT, '--tdlib-restart-cooldown-seconds=1'], 5) as server:
        assert server.api('getMe')[0]['ok']
        assert server.request_restart() == 1
        wait_for(lambda: server.restart_count() >= 1, 10, 'handover')
        wait_for(lambda: any('Close TDLib instance after handover' in line for line in server.log_lines()), 10,
                 'old instance closed')
        assert db_pointer(server) == '1'
    os.remove(os.path.join(work, TOKEN, 'td.binlog'))  # the database of the old instance isn't needed
    server = testlib.Server(os.path.join(rt.BUILD_DIR, 'telegram-bot-api'), work, [HOT])
    with server:
        result, latency = server.api('getMe', http_timeout=10)
        log('getMe after the server restart: %s in %.2f seconds' % (result.get('ok'), latency))
        assert result['ok'], result
        result, _ = server.api('getUpdates', limit=100)
        assert result['ok'] and len(result['result']) == 5, result


def scenario_hot_polling_pending():
    """Unconfirmed updates and getUpdates requests delayed by a hot handover: every update exactly once, in order."""
    with TestServer('hot_polling_pending', [HOT, '--tdlib-restart-cooldown-seconds=1'], 50) as server:
        result, _ = server.api('getUpdates', limit=10)
        first = result['result'][0]['update_id']
        start_hanging_request(server)
        received = []
        stop = threading.Event()

        def poll():
            offset = first
            while not stop.is_set():
                result, _ = server.api('getUpdates', offset=offset, limit=2, timeout=1)
                assert result['ok'], result
                received.extend(u['update_id'] for u in result['result'])
                if result['result']:
                    offset = result['result'][-1]['update_id'] + 1
                time.sleep(0.2)

        thread = threading.Thread(target=poll, daemon=True)
        thread.start()
        time.sleep(0.5)
        for i in range(2):
            server.request_restart()
            wait_for(lambda: server.restart_count() >= i + 1, 30, 'handover %d' % (i + 1))
            time.sleep(1.2)
        wait_for(lambda: len(received) >= 50, 60, 'all updates')
        stop.set()
        thread.join(10)
        assert received == list(range(first, first + 50)), received
        assert server.failed_restart_count() == 0


def scenario_hot_long_poll():
    """An active long polling request is answered at once; the next one is served by the new instance."""
    with TestServer('hot_long_poll', [HOT, '--tdlib-restart-cooldown-seconds=1'], 3) as server:
        result, _ = server.api('getUpdates')
        offset = result['result'][-1]['update_id'] + 1
        start_hanging_request(server)
        thread, holder = call_in_thread(server.api, 'getUpdates', offset=offset, timeout=50)
        time.sleep(1)
        server.request_restart()
        wait_for(lambda: server.restart_count() >= 1, 10, 'handover')
        thread.join(60)
        result, latency = holder['result']
        log('long polling request was answered in %.2f seconds' % latency)
        assert result['ok'] and latency < 3, (result, latency)
        result, latency = server.api('getUpdates', offset=offset, timeout=1)
        assert result['ok'] and result['result'] == [], result


def scenario_hot_webhook():
    """Hot handovers while webhook updates are delivered, the handler calls API methods, and a request hangs."""
    update_count = 200
    hook = Hook(delay=0.3)
    try:
        with TestServer('hot_webhook', [HOT, '--tdlib-restart-drain-timeout-seconds=3',
                                        '--tdlib-restart-cooldown-seconds=1'], update_count) as server:
            hook.server = server
            result, _ = server.api('setWebhook', url=hook.url, max_connections=10, secret_token='secret',
                                   allowed_updates=['message'])
            assert result['ok'], result
            info = server.api('getWebhookInfo')[0]['result']
            wait_for(lambda: sum(hook.received.values()) >= 20, 30, 'first updates')
            start_hanging_request(server)
            load = Load(server, ['getMe', 'getWebhookInfo'])
            for i in range(3):
                assert server.request_restart() == 1
                wait_for(lambda: server.restart_count() >= i + 1, 30, 'handover %d' % (i + 1))
                new_info = server.api('getWebhookInfo')[0]['result']
                for key in ['url', 'max_connections', 'allowed_updates']:
                    assert new_info.get(key) == info.get(key), (key, info, new_info)
                time.sleep(4.5)  # the old instance is closed after the drain timeout
            wait_for(lambda: len(hook.received) >= update_count, 120, 'all updates')
            time.sleep(2)
            load.finish()
            assert not hook.api_errors, hook.api_errors[:5]
            assert hook.secret_tokens == {'secret'}, hook.secret_tokens
            assert server.failed_restart_count() == 0
            duplicates = {k: v for k, v in hook.received.items() if v != 1}
            assert not duplicates, duplicates
            ids = sorted(hook.received)
            assert ids == list(range(ids[0], ids[0] + update_count)), 'lost updates'
            log('max latency of requests: %.3f' % max(load.latencies))
            assert max(load.latencies) < 1.5, max(load.latencies)
    finally:
        hook.close()


def scenario_hot_copy_failure():
    """The database can't be copied: the handover is cancelled and the old instance continues to receive updates."""
    with TestServer('hot_copy_failure', [HOT, '--tdlib-restart-cooldown-seconds=1'], 3) as server:
        assert server.api('getMe')[0]['ok']
        with open(os.path.join(server.work, TOKEN, '1'), 'w') as f:
            f.write('not a directory')
        start_hanging_request(server)
        server.request_restart()
        wait_for(lambda: server.failed_restart_count() >= 1, 10, 'failed handover')
        assert server.restart_count() == 0
        assert 'failed to copy the database' in '\n'.join(server.log_lines())
        result, _ = server.api('getUpdates')
        assert result['ok'] and len(result['result']) == 3, result
        assert db_pointer(server) is None


def scenario_hot_shutdown():
    """The server is stopped while the old instance finishes its request after a handover: it exits in time."""
    with TestServer('hot_shutdown', [HOT, '--tdlib-restart-drain-timeout-seconds=60',
                                     '--tdlib-restart-cooldown-seconds=1'], 3) as server:
        assert server.api('getMe')[0]['ok']
        thread, holder = call_in_thread(server.api, 'sendMessage', http_timeout=300, chat_id=123456789, text='test')
        time.sleep(1)
        server.request_restart()
        wait_for(lambda: server.restart_count() >= 1, 10, 'handover')
        start_time = time.time()
        assert server.stop() == 0
        log('the server was stopped in %.2f seconds' % (time.time() - start_time))
        assert time.time() - start_time < 15
        thread.join(15)
        assert not thread.is_alive(), 'the request of the old instance hangs'


def scenario_hot_close():
    """close after a handover, while the old instance finishes its request: both instances are closed, no crash, and
    the bot can be used again."""
    with TestServer('hot_close', [HOT, '--tdlib-restart-drain-timeout-seconds=5',
                                  '--tdlib-restart-cooldown-seconds=1'], 3) as server:
        assert server.api('getMe')[0]['ok']
        start_hanging_request(server)
        server.request_restart()
        wait_for(lambda: server.restart_count() >= 1, 10, 'handover')
        result, _ = server.api('close')
        assert result['ok'], result
        server.stats()  # the bot without a current instance must not break the statistics
        server.metrics()
        time.sleep(6)
        wait_for(lambda: server.api('getMe')[0]['ok'], 30, 'getMe after close')
        assert int(server.stats()['bot_count']) == 1


def scenario_hot_restart_all():
    """All bots are handed over one by one; the next handover waits until the old instance of the previous is closed."""
    with TestServer('hot_restart_all', [HOT, '--tdlib-restart-drain-timeout-seconds=3',
                                        '--tdlib-restart-cooldown-seconds=1'], second_bot=True) as server:
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']
        start_hanging_request(server)
        assert server.request_restart('all') == 2
        wait_for(lambda: server.restart_count() >= 2, 60, 'handovers')
        lines = handover_lines(server)
        assert len(lines) == 2, lines
        values = server.metrics()
        for bot_id in [BOT_ID, BOT2_ID]:
            assert metric_sum(values, 'tgbotapi_bot_tdlib_restarts_total', bot=bot_id) == 1
        assert server.api('getMe')[0]['ok'] and server.api('getMe', token=TOKEN2)[0]['ok']


def scenario_hot_kill():
    """The server is killed while the old instance finishes its request after a handover; after the start the bot uses
    the copy of the database and pending updates are kept."""
    work = os.path.join(rt.WORK_ROOT, 'hot_kill')
    server = TestServer('hot_kill', [HOT, '--tdlib-restart-drain-timeout-seconds=60', '--tdlib-restart-cooldown-seconds=1'],
                        5)
    with server:
        assert server.api('getMe')[0]['ok']
        start_hanging_request(server)
        server.request_restart()
        wait_for(lambda: server.restart_count() >= 1, 10, 'handover')
        assert db_pointer(server) == '1'
        server.proc.kill()
        server.proc.wait()
        server.proc.returncode = 0  # the exit code of the killed server isn't checked
    os.remove(os.path.join(work, TOKEN, 'td.binlog'))  # the database of the old instance must not be needed
    with testlib.Server(os.path.join(rt.BUILD_DIR, 'telegram-bot-api'), work, [HOT]) as server:
        result, _ = server.api('getMe', http_timeout=10)
        assert result['ok'], result
        result, _ = server.api('getUpdates', limit=100)
        assert result['ok'] and len(result['result']) == 5, result


SCENARIOS = ['hot_inflight', 'hot_kill', 'hot_pointer', 'hot_polling_pending', 'hot_long_poll', 'hot_webhook', 'hot_copy_failure',
             'hot_shutdown', 'hot_close', 'hot_restart_all']


def main():
    rt.BUILD_DIR = os.path.abspath(sys.argv[1])
    rt.WORK_ROOT = tempfile.mkdtemp(prefix='hot-handover-test-', dir=os.path.dirname(os.path.abspath(__file__)))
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
        if not os.environ.get('KEEP'):
            shutil.rmtree(rt.WORK_ROOT, ignore_errors=True)
        else:
            log('kept', rt.WORK_ROOT)
    print('\nALL SCENARIOS PASSED' if not failed else '\nFAILED SCENARIOS: ' + ' '.join(failed))
    sys.exit(0 if not failed else 1)


if __name__ == '__main__':
    main()

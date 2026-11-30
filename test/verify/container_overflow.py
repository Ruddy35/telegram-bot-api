#!/usr/bin/env python3
#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""Experiments with overflowing slots of td::Container, which are described in VERIFICATION.md. They are meant for
servers, which were built with a modified Container.h or with test-only code, so they aren't run by test/run_all.sh.

Usage:
  python3 test/verify/container_overflow.py <build dir> <server> restart <request count> [<name>=<value>]...
      requests a restart, sends <request count> sequential getFile requests, each of which is one TDLib request
      answered at once, and requests a restart again; the optional pairs are added to the environment of the server
  python3 test/verify/container_overflow.py <build dir> <server> webhook <update count>
      sends <update count> pending updates to a webhook with max_connections=1, which closes the connection after
      every answer, so every update is sent through a new connection

<build dir> must contain restart-test-fake-auth and restart-test-fake-updates; <server> is the tested binary.
"""
import collections
import json
import os
import shutil
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import testlib  # noqa: E402


def restart_counts(server):
    stats = server.stats()
    return int(stats.get('tdlib_restart_count', 0)), int(stats.get('tdlib_failed_restart_count', 0))


def restart(server, what):
    before = restart_counts(server)
    start = time.time()
    assert int(server.stats('?restart=%d' % testlib.BOT_ID)['tdlib_restart_requested']) == 1
    testlib.wait_for(lambda: restart_counts(server) != before, 30, 'the result of the restart')
    done = restart_counts(server)[0] > before[0]
    print('%s: %s in %.1f seconds' % (what, 'done' if done else 'CANCELLED', time.time() - start), flush=True)
    return done


def run_restart(build_dir, binary, work, request_count, env):
    testlib.prepare_work_dir(build_dir, work, testlib.BOTS[:1])
    args = ['--tdlib-restart-drain-timeout-seconds=3', '--tdlib-restart-cooldown-seconds=1']
    with testlib.Server(binary, work, args, env=env) as server:
        assert server.api('getMe')[0]['ok']
        first = restart(server, 'restart after the start')
        time.sleep(1.5)  # the cooldown
        assert server.api('getMe')[0]['ok']
        for _ in range(request_count):
            result, _ = server.api('getFile', file_id='AgADBAADbad')
            assert result.get('error_code') == 400, result
        second = restart(server, 'restart after %d TDLib requests' % request_count)
        with open(os.path.join(work, 'log.txt'), errors='replace') as f:
            for line in f:
                if 'graceful restart' in line:
                    print('log:', line.rstrip().split('\t')[-1])
    return first and second


def run_webhook(build_dir, binary, work, update_count):
    testlib.prepare_work_dir(build_dir, work, testlib.BOTS[:1], update_count=update_count)
    received = collections.Counter()
    connections = [0]
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def setup(self):
            super().setup()
            with lock:
                connections[0] += 1

        def do_POST(self):
            update = json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))
            with lock:
                received[update['update_id']] += 1
            self.send_response(200)
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            self.close_connection = True

        def log_message(self, *args):
            pass

    hook = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=hook.serve_forever, daemon=True).start()
    try:
        with testlib.Server(binary, work) as server:
            url = 'http://127.0.0.1:%d/hook' % hook.server_address[1]
            assert server.api('setWebhook', url=url, max_connections=1)[0]['ok']
            start = time.time()
            last_count, last_change = -1, time.time()
            while len(received) < update_count and time.time() - last_change < 15:
                time.sleep(0.5)
                if len(received) != last_count:
                    last_count, last_change = len(received), time.time()
            info = server.api('getWebhookInfo')[0]['result']
            print('in %.1f seconds %d of %d updates were delivered through %d connections, %d of them more than once; '
                  'pending_update_count = %d, last_error_message = %r' % (
                      last_change - start, len(received), update_count, connections[0],
                      sum(1 for count in received.values() if count > 1), info['pending_update_count'],
                      info.get('last_error_message')), flush=True)
            assert server.api('deleteWebhook')[0]['ok']
            time.sleep(1)
            print('tgbotapi_webhook_connections after deleteWebhook: %d' % testlib.metric_sum(
                server.metrics(), 'tgbotapi_webhook_connections'))
    finally:
        hook.shutdown()
    return len(received) == update_count


def main():
    if len(sys.argv) < 5 or sys.argv[3] not in ('restart', 'webhook'):
        sys.exit(__doc__)
    build_dir, binary, mode, count = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), sys.argv[3], \
        int(sys.argv[4])
    work = tempfile.mkdtemp(prefix='container-overflow-')
    try:
        if mode == 'restart':
            env = dict(arg.split('=', 1) for arg in sys.argv[5:])
            ok = run_restart(build_dir, binary, work, count, env)
        else:
            ok = run_webhook(build_dir, binary, work, count)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print('RESULT: %s' % ('OK' if ok else 'FAILED'))
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()

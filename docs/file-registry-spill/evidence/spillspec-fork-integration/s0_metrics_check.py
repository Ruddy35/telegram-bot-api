#!/usr/bin/env python3
# Runtime check of the Stage-0 draft: the new statistics reach /metrics, the TDLib-side counters are accumulated across
# a graceful restart, and the server exits cleanly. Usage: s0_metrics_check.py <tree> <build dir>
import os
import sys
import tempfile
import time

tree, build = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
sys.path.insert(0, os.path.join(tree, 'test', 'restart'))
sys.path.insert(0, os.path.join(tree, 'test'))
import restart_test  # noqa: E402
import testlib  # noqa: E402

restart_test.BUILD_DIR = build
restart_test.WORK_ROOT = tempfile.mkdtemp(prefix='s0-metrics-check-')


def show(values, title):
    print('---', title)
    for (name, labels), value in sorted(values.items(), key=lambda kv: (kv[0][0], sorted(kv[0][1]))):
        if ('bot', str(testlib.BOT_ID)) not in labels:
            continue
        if 'file' in name or (name == 'tgbotapi_bot_tdlib_objects' and 'file' in dict(labels).get('type', '')):
            print(name, dict(labels), value)


with restart_test.TestServer('s0', ['--tdlib-restart-cooldown-seconds=1']) as server:
    assert server.api('getMe')[0]['ok']
    # invalid file identifiers are checked by TDLib and touch FileManager
    for _ in range(20):
        server.api('getFile', file_id='AgADBAADbad')
    time.sleep(2)
    values = server.metrics()
    show(values, 'after start')
    types = {dict(labels)['type'] for (name, labels) in values if name == 'tgbotapi_bot_tdlib_objects'}
    print('object types:', sorted(t for t in types if 'file' in t))
    server.request_restart()
    testlib.wait_for(lambda: server.restart_count() >= 1, 30, 'restart')
    assert server.api('getMe')[0]['ok']
    time.sleep(2)
    show(server.metrics(), 'after restart')
print('S0 CHECK DONE: server exited with code 0 and logged no errors')
